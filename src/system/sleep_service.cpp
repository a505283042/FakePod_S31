#include "sleep_service.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_sleep.h"
#include "esp_system.h"

#include "axp2101.h"
#include "board_pins.h"
#include "clock_service.h"
#include "i2c_bus.h"
#include "pcf85063.h"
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

// ============================================================
// 低功耗睡眠关机（已设置定时开机时使用）
// 本板 PCF85063 的 INT 没有接到主控，闹钟唤醒只能依赖 SoC 内部 RTC 定时器。
// 该定时器来自 RC 慢时钟，长时间睡眠会累积温漂，所以分段入睡：
// 每段最多 LOW_POWER_SLEEP_CHUNK_S 秒，醒来用 PCF85063 的 Alarm 寄存器
// 还原目标时间并核对剩余秒数，未到点继续睡；到点（AF 置位或已过目标时间）
// 才让开机流程继续。
// 注意：本 SoC 深睡唤醒的复位原因不匹配 IDF 的 RTC 段重载判据，
// .rtc.data 会被 bootloader 重新加载，因此这里不保存任何 RTC 内存状态，
// 目标时间完全来自 PCF85063（PMIC 保持供电，RTC 不会掉时）。
// ============================================================
static constexpr int64_t  LOW_POWER_SLEEP_CHUNK_S = 300;        // 单段最长睡眠
static constexpr uint64_t LOW_POWER_WAKE_MARGIN_US = 300000ULL; // 定时器提前醒来的保护余量

// 本次开机是否由低功耗睡眠的定时器唤醒且已到闹钟时间（clock_service 消费一次）
static bool g_timer_wake_evidence = false;

// 运行时档位（不存 NVS）：关机 / 复位后 RAM 丢失，定时自动失效（一次性）。
static uint8_t  g_sleep_timer_minutes = 0U;

static uint32_t now_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

// 读取 PCF85063 当前时间并换算为本地时间秒计数；RTC 无效时返回 false。
static bool read_rtc_epoch(int64_t *out_epoch)
{
    if (out_epoch == nullptr) return false;
    Pcf85063DateTime now = {};
    bool valid = false;
    if (pcf85063_get_datetime(&now, &valid) != ESP_OK || !valid) return false;
    *out_epoch = clock_service_seconds_from_datetime(now);
    return true;
}

// 深睡期间把面板供电 VCI_EN 拉低并保持，避免整晚维持面板点亮电流。
// 本 SoC 支持单个 IO 的深睡保持（SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP=1），
// gpio_hold_en 在 deep sleep 期间即生效，无需额外的全局 hold 开关。
static void panel_power_hold_off(void)
{
    const gpio_num_t vci = static_cast<gpio_num_t>(FAKEPOD_LCD_VCI_EN);
    gpio_set_level(vci, 0);
    const esp_err_t ret = gpio_hold_en(vci);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "VCI_EN保持低电平失败：%s；深睡期间面板可能仍供电",
            esp_err_to_name(ret));
    }
}

// 定时唤醒后解除面板供电保持，否则 display_init 无法重新拉高 VCI_EN。
static void panel_power_hold_release(void)
{
    const esp_err_t ret = gpio_hold_dis(static_cast<gpio_num_t>(FAKEPOD_LCD_VCI_EN));
    if (ret != ESP_OK) ESP_LOGW(TAG, "解除VCI_EN保持失败：%s", esp_err_to_name(ret));
}

// 进入 deep sleep。返回 false 表示定时唤醒使能失败，调用方需回退到 PMU 断电。
static bool start_low_power_sleep(int64_t sleep_seconds)
{
    if (sleep_seconds < 1) sleep_seconds = 1;
    const uint64_t wake_us =
        static_cast<uint64_t>(sleep_seconds) * 1000000ULL + LOW_POWER_WAKE_MARGIN_US;
    const esp_err_t ret = esp_sleep_enable_timer_wakeup(wake_us);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "RTC定时唤醒使能失败：%s", esp_err_to_name(ret));
        return false;
    }
    panel_power_hold_off();
    ESP_LOGW(TAG, "低功耗睡眠：%lld秒后由RTC定时器唤醒，PMIC保持供电",
        static_cast<long long>(sleep_seconds));
    esp_deep_sleep_start();   // 正常情况下不返回
    return true;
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

// 已设置定时开机时的关机：PMIC 保持供电，SoC 进入 deep sleep，
// 由内部 RTC 定时器在闹钟时刻唤醒。返回 false 表示没能入睡，调用方需回退到 PMU 断电。
static bool enter_low_power_alarm_sleep(const Pcf85063DateTime &target)
{
    const int64_t target_epoch = clock_service_seconds_from_datetime(target);
    int64_t sleep_seconds = LOW_POWER_SLEEP_CHUNK_S;
    int64_t now_epoch = 0;
    if (read_rtc_epoch(&now_epoch)) {
        const int64_t remaining = target_epoch - now_epoch;
        if (remaining < sleep_seconds) sleep_seconds = remaining;
    }
    if (sleep_seconds < 1) sleep_seconds = 1;

    ESP_LOGW(TAG, "低功耗睡眠关机：PMU不断电，RTC定时器唤醒目标 %04u-%02u-%02u %02u:%02u:%02u",
        target.year, target.month, target.day, target.hour, target.minute, target.second);
    return start_low_power_sleep(sleep_seconds);   // 成功时不会返回
}

esp_err_t sleep_service_power_off_now(void)
{
    if (g_entering) return ESP_ERR_INVALID_STATE;
    g_entering = true;

    const uint32_t shutdown_begin_ms = now_ms();
    ESP_LOGW(TAG, "开始软件关机：保存现场后按是否设置定时开机选择低功耗睡眠或PMU断电");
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

    // 有定时开机：本板没有 RTC INT 到主控，改用 SoC 内部 RTC 定时器唤醒，
    // 因此 PMIC 必须保持供电（deep sleep），不能再走断电流程。
    Pcf85063DateTime next_wake = {};
    const bool has_alarm = clock_service_get_next_wake(&next_wake) == ESP_OK;

    if (lvgl_port_lock(300)) {
        display_set_output_enabled(false);
        lvgl_port_unlock();
    } else {
        display_set_output_enabled(false);
    }

    // 给 NVS 落盘与面板 SLEEPIN 留出时间，再断电/入睡，避免写 flash 途中掉电。
    vTaskDelay(pdMS_TO_TICKS(300));

    if (has_alarm && enter_low_power_alarm_sleep(next_wake)) {
        return ESP_OK;   // deep sleep 不返回；仅失败时继续走 PMU 断电
    }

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

bool sleep_service_handle_deep_sleep_resume(void)
{
    // 只有 deep sleep 唤醒才可能来自低功耗睡眠；PMIC 断电后按键开机是 ESP_RST_POWERON。
    // 注意：esp_sleep_get_wakeup_causes() 在本芯片上返回 UNDEFINED（复位原因不是
    // RESET_REASON_CORE_DEEP_SLEEP），因此这里用 esp_reset_reason() 判定。
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) return false;

    // 提前醒来：只初始化 I2C0 与 RTC 读时间，不进入完整开机流程。
    if (i2c_bus_init() != ESP_OK || pcf85063_init() != ESP_OK) {
        ESP_LOGE(TAG, "深睡唤醒后RTC不可用：按普通开机继续");
        panel_power_hold_release();
        return false;
    }

    Pcf85063AlarmStatus alarm = {};
    if (pcf85063_get_alarm_status(&alarm) != ESP_OK || !alarm.enabled) {
        // 没有武装的 Alarm：不需要校对时间，按普通开机继续。
        panel_power_hold_release();
        return false;
    }

    // 唤醒目标来自 Alarm 寄存器（本板没有 RTC INT，Alarm 是唯一的持久目标信息）。
    Pcf85063DateTime target = {};
    int64_t target_epoch = 0;
    if (clock_service_get_armed_alarm_target(&target, &target_epoch) != ESP_OK) {
        panel_power_hold_release();
        return false;
    }
    int64_t now_epoch = 0;
    if (!read_rtc_epoch(&now_epoch)) {
        panel_power_hold_release();
        return false;
    }

    // 已到点：AF 置位或当前时间已过目标（后者保证 AF 异常时不会把设备困在睡眠里）。
    if (alarm.flagged || now_epoch >= target_epoch) {
        g_timer_wake_evidence = true;
        panel_power_hold_release();
        ESP_LOGI(TAG, "低功耗睡眠唤醒：已到闹钟时间（AF=%u，剩余=%lld秒），继续开机",
            alarm.flagged ? 1U : 0U, static_cast<long long>(target_epoch - now_epoch));
        return false;
    }

    // 还没到点：内部 RTC 定时器提前醒了，按剩余时间继续睡。
    const int64_t remaining = target_epoch - now_epoch;
    const int64_t chunk = remaining < LOW_POWER_SLEEP_CHUNK_S ? remaining : LOW_POWER_SLEEP_CHUNK_S;
    ESP_LOGI(TAG, "低功耗睡眠分段唤醒：距离目标%lld秒，继续睡%lld秒",
        static_cast<long long>(remaining), static_cast<long long>(chunk));
    if (!start_low_power_sleep(chunk)) {
        panel_power_hold_release();
        return false;
    }
    return false;   // 不返回
}

bool sleep_service_take_timer_wake_evidence(void)
{
    const bool evidence = g_timer_wake_evidence;
    g_timer_wake_evidence = false;
    return evidence;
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
