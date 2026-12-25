#include "sleep_service.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"

#include "axp2101.h"
#include "clock_service.h"
#include "device_settings.h"
#include "persistent_state.h"
#include "audio_service.h"
#include "wifi_service.h"
#include "ble_remote_service.h"
#include "usb_storage_service.h"
#include "display.h"
#include "screen_lock_simple.h"
#include "font/font_manager.h"
#include "ui_common.h"

static const char *TAG = "sleep_svc";

static bool     g_ready = false;
static uint32_t g_last_activity_tick = 0;   // 最近一次用户活动的 tick
static bool     g_entering = false;         // 防止重入
static lv_obj_t *g_shutdown_ui = nullptr;
static constexpr uint32_t SHUTDOWN_ANIMATION_MIN_MS = 1500U;
// PMU 接受断电命令后通常几十毫秒内切断系统电源；只有超过该窗口仍存活才判定为失败。
// 该窗口内必须保持 RTC Alarm 武装，否则定时开机永远不会唤醒设备。
static constexpr uint32_t POWER_OFF_CONFIRM_MS = 3000U;

// 运行时档位（不存 NVS）：关机 / 复位后 RAM 丢失，定时自动失效（一次性）。
static uint8_t  g_sleep_timer_minutes = 0U;

static uint32_t now_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static bool sleep_timer_minutes_valid(uint8_t minutes)
{
    switch (minutes) {
        case 0U:
        case 30U:
        case 60U:
        case 90U:
        case 120U:
            return true;
        default:
            return false;
    }
}

uint8_t sleep_service_get_timer_minutes(void)
{
    return g_sleep_timer_minutes;
}

bool sleep_service_set_timer_minutes(uint8_t minutes)
{
    if (!sleep_timer_minutes_valid(minutes)) return false;
    g_sleep_timer_minutes = minutes;
    g_last_activity_tick = now_ms();  // 切换档位后重置计时，避免刚启用就触发
    return true;
}

esp_err_t sleep_service_init(void)
{
    g_last_activity_tick = now_ms();
    g_ready = true;
    g_entering = false;
    // 档位是运行时状态，冷启动后天然为 0（一次有效），无需清理。
    ESP_LOGI(TAG, "睡眠关机服务就绪：档位=关闭（运行时状态）");
    return ESP_OK;
}

void sleep_service_notify_user_activity(void)
{
    g_last_activity_tick = now_ms();
}

void sleep_service_reset_timer(void)
{
    g_last_activity_tick = now_ms();
}

static void shutdown_ui_show(void)
{
    // AOD/熄屏状态下也要让用户看到明确的关机反馈。
    screen_lock_simple_set_power(ScreenPowerNormal);
    if (!lvgl_port_lock(300)) {
        ESP_LOGW(TAG, "关机动画获取LVGL锁超时；继续执行安全断电");
        return;
    }

    g_shutdown_ui = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(g_shutdown_ui);
    lv_obj_set_size(g_shutdown_ui, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(g_shutdown_ui, 0, 0);
    lv_obj_set_style_bg_color(g_shutdown_ui, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(g_shutdown_ui, LV_OPA_COVER, 0);
    lv_obj_add_flag(g_shutdown_ui, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(g_shutdown_ui, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *spinner = lv_spinner_create(g_shutdown_ui);
    lv_obj_set_size(spinner, 120, 120);
    lv_obj_align(spinner, LV_ALIGN_CENTER, 0, -30);
    lv_spinner_set_anim_params(spinner, 900U, 60U);
    lv_obj_set_style_arc_color(spinner, lv_color_hex(0x202838), 0);
    lv_obj_set_style_arc_color(spinner, lv_color_hex(0xA8B8D8), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(spinner, 5, 0);
    lv_obj_set_style_arc_width(spinner, 5, LV_PART_INDICATOR);

    lv_obj_t *label = lv_label_create(g_shutdown_ui);
    lv_label_set_text(label, "正在关机");
    lv_obj_set_style_text_font(label, font_manager_get_ui_font(), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xDDE3EF), 0);
    lv_obj_align(label, LV_ALIGN_CENTER, 0, 75);
    lv_obj_move_foreground(g_shutdown_ui);
    lvgl_port_unlock();
}

static void shutdown_ui_hide(void)
{
    if (lvgl_port_lock(300)) {
        if (g_shutdown_ui != nullptr) {
            lv_obj_delete(g_shutdown_ui);
            g_shutdown_ui = nullptr;
        }
        display_set_output_enabled(true);
        lvgl_port_unlock();
    } else {
        display_set_output_enabled(true);
    }
    screen_lock_simple_set_power(ScreenPowerNormal);
}

// 关机前收尾：停音频 → 关 Wi-Fi → 关 BLE → 保存现场。
// 全部为尽力而为：任一步超时都继续往下走到 PMIC 断电，避免设备被卡在半关机状态。
static void shutdown_before_power_off(void)
{
    // 1) 音频：等待 pop-free 安全停止；关机动画由独立 LVGL 任务持续刷新。
    audio_service_stop(true);

    // 2) Wi-Fi：异步停，轮询到释放射频或超时
    wifi_service_stop();
    const uint32_t wifi_deadline = now_ms() + 3000U;
    while (wifi_service_owns_radio() && (now_ms() < wifi_deadline)) {
        wifi_service_update();
        vTaskDelay(pdMS_TO_TICKS(80));
    }

    // 3) BLE：先请求关闭，再泵 update() 等到栈真正下电或超时
    ble_remote_service_set_mode(DeviceBluetoothMode::Off);
    const uint32_t ble_deadline = now_ms() + 3000U;
    BleRemoteSnapshot ble;
    while (now_ms() < ble_deadline) {
        ble_remote_service_update();
        if (ble_remote_service_get_snapshot(&ble) && !ble.stack_initialized) break;
        vTaskDelay(pdMS_TO_TICKS(80));
    }

    // 4) 保存现场（音量 / 循环模式 / 选曲），开机冷启动时由 persistent_state 恢复
    (void)persistent_state_flush();
}

static void shutdown_restore_after_abort()
{
    // 定时开机武装或 PMIC 断电失败时，无线服务恢复到用户保存的状态。
    DeviceSettingsSnapshot settings = {};
    if (!device_settings_get_snapshot(&settings)) return;
    if (settings.wifi_enabled && wifi_service_has_credentials()) {
        const esp_err_t ret = wifi_service_connect_saved();
        if (ret != ESP_OK) ESP_LOGW(TAG, "关机中止后恢复Wi-Fi失败：%s", esp_err_to_name(ret));
    } else {
        ble_remote_service_set_mode(settings.ble_enabled
            ? settings.bluetooth_mode : DeviceBluetoothMode::Off);
    }
}

static esp_err_t shutdown_abort(esp_err_t reason, const char *detail)
{
    clock_service_abort_power_off();
    g_entering = false;
    g_last_activity_tick = now_ms();
    shutdown_ui_hide();
    shutdown_restore_after_abort();
    ui_common_show_notice("已取消关机", detail);
    return reason;
}

esp_err_t sleep_service_power_off_now(void)
{
    if (g_entering) return ESP_ERR_INVALID_STATE;
    g_entering = true;

    const uint32_t shutdown_begin_ms = now_ms();
    ESP_LOGW(TAG, "开始软件关机：保存现场后通过 AXP2101 关断电源，按电源键重新开机");
    shutdown_ui_show();
    shutdown_before_power_off();

    // 即使无线服务已经关闭，也保留一段完整、可感知的关机动画。
    const uint32_t elapsed_ms = now_ms() - shutdown_begin_ms;
    if (elapsed_ms < SHUTDOWN_ANIMATION_MIN_MS) {
        vTaskDelay(pdMS_TO_TICKS(SHUTDOWN_ANIMATION_MIN_MS - elapsed_ms));
    }

    // 动画结束后让 CO5300 进入 SLPIN，避免断电前亮屏电流冲击。
    // RTC Alarm 尽量在最后阶段武装；若启用定时开机但写入失败，必须保留整机供电。
    const esp_err_t alarm_ret = clock_service_prepare_power_off();
    if (alarm_ret != ESP_OK) {
        ESP_LOGE(TAG, "定时开机准备失败，中止关机：%s", esp_err_to_name(alarm_ret));
        return shutdown_abort(alarm_ret, "定时开机设置失败，请检查RTC");
    }

    if (lvgl_port_lock(300)) {
        display_set_output_enabled(false);
        lvgl_port_unlock();
    } else {
        display_set_output_enabled(false);
    }

    // 给 NVS 落盘与面板 SLEEPIN 留出时间，再断电，避免写 flash 途中掉电。
    vTaskDelay(pdMS_TO_TICKS(300));
    const esp_err_t ret = axp2101_power_off();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "软件关机命令失败(%s)：恢复界面，可再次长按关机", esp_err_to_name(ret));
        return shutdown_abort(ret, "电源关断命令发送失败，请重试");
    }

    // 命令已被 PMU 接受：RTC Alarm 必须保持武装，绝不能在这里撤销。
    // 早期实现把“命令下发后系统仍存活几百毫秒”误判为失败并清除 AIE，
    // 结果闹钟到点只置 AF、INT 不被拉低，AXP2101 永远不会被唤醒。
    // 这里只给 PMU 一小段完成窗口；超过窗口仍存活才按真正的失败处理。
    const uint32_t power_drop_deadline = now_ms() + POWER_OFF_CONFIRM_MS;
    while (now_ms() < power_drop_deadline) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    ESP_LOGE(TAG, "PMU断电命令已下发，%u毫秒内未断电：撤销定时开机并恢复界面",
        static_cast<unsigned>(POWER_OFF_CONFIRM_MS));
    return shutdown_abort(ESP_ERR_INVALID_STATE, "电源未能断开，请重试");
}

void sleep_service_update(void)
{
    if (!g_ready || g_entering) return;

    const uint8_t minutes = g_sleep_timer_minutes;
    if (minutes == 0U) return;  // 关闭（运行时状态，关机/复位后自动为 0）

    // TF 卡被电脑挂载时不睡眠，避免打断文件读写
    if (usb_storage_service_is_active() && usb_storage_service_blocks_normal_runtime()) {
        return;
    }

    const uint32_t idle_ms = now_ms() - g_last_activity_tick;
    const uint32_t threshold_ms = (uint32_t)minutes * 60U * 1000U;
    if (idle_ms >= threshold_ms) {
        (void)sleep_service_power_off_now();
    }
}
