#include "sleep_service.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"

#include "axp2101.h"
#include "persistent_state.h"
#include "audio_service.h"
#include "wifi_service.h"
#include "ble_remote_service.h"
#include "usb_storage_service.h"
#include "display.h"

static const char *TAG = "sleep_svc";

static bool     g_ready = false;
static uint32_t g_last_activity_tick = 0;   // 最近一次用户活动的 tick
static bool     g_entering = false;         // 防止重入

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

// 关机前收尾：停音频 → 关 Wi-Fi → 关 BLE → 关屏 → 保存现场。
// 全部为尽力而为：任一步超时都继续往下走到 PMIC 断电，避免设备被卡在半关机状态。
static void shutdown_before_power_off(void)
{
    // 1) 音频：等待 pop-free 安全停止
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

    // 4) 显示：让 CO5300 面板进入休眠（SLPIN），避免断电前亮屏电流冲击。
    //    尽量拿 LVGL 锁避免与刷新任务抢 SPI；拿不到也直接下发（马上要断电）。
    if (lvgl_port_lock(300)) {
        display_set_output_enabled(false);
        lvgl_port_unlock();
    } else {
        display_set_output_enabled(false);
    }

    // 5) 保存现场（音量 / 循环模式 / 选曲），开机冷启动时由 persistent_state 恢复
    (void)persistent_state_flush();
}

static void enter_power_off(void)
{
    if (g_entering) return;
    g_entering = true;

    ESP_LOGW(TAG, "触发睡眠关机：保存现场后通过 AXP2101 关断电源，按电源键重新开机");

    shutdown_before_power_off();

    // 给 NVS 落盘与面板 SLEEPIN 留出时间，再断电，避免写 flash 途中掉电
    vTaskDelay(pdMS_TO_TICKS(300));

    const esp_err_t ret = axp2101_power_off();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "软件关机命令失败(%s)：PMU 未断电，稍后重试", esp_err_to_name(ret));
    } else {
        ESP_LOGE(TAG, "软件关机命令已下发，但系统仍在运行：PMU 未执行断电");
    }

    // 正常不应返回；返回说明 PMU 未断电，重置状态避免立刻再次触发
    g_entering = false;
    g_last_activity_tick = now_ms();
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
        enter_power_off();
    }
}
