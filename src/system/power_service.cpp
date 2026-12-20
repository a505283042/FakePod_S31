#include "power_service.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "lvgl.h"
#include "font/font_manager.h"
#include "app/app_manager.h"

#include "axp2101.h"
#include "audio_service.h"
#include "persistent_state.h"
#include "device_settings.h"
#include "screen_lock_simple.h"
#include "sleep_service.h"
#include "usb_storage_service.h"

static const char *TAG = "电源";

// ESP32-S31 硬件：K2 直接接 AXP2101 PWRKEY，主控无独立 GPIO。
// 短按/长按事件由 AXP2101 中断上报，system_loop 每轮轮询寄存器（内部限频 50ms）。
// 关机时序由 PMU 自行完成，固件在长按事件时尽快静音收尾并显式保存 NVS。
static constexpr TickType_t POWER_KEY_POLL_INTERVAL = pdMS_TO_TICKS(50);

// AXP2101 的 PWRKEY 长按中断在按住约 1 秒时上报。上电时用户可能仍按着开机键，
// 因此在 READY 后的短时间内忽略事件，避免把“开机长按”误判为关机保存请求。
static constexpr TickType_t POWER_KEY_BOOT_GUARD_TICKS = pdMS_TO_TICKS(2000);

static bool g_ready = false;
static TickType_t g_next_poll_tick = 0;
static TickType_t g_armed_tick = 0;

// Physical power short press now switches the shared media-key mode.
// Execute settings change and small feedback overlay in LVGL context.
static void power_toggle_aux_mode_async(void *)
{
    if (usb_storage_service_blocks_normal_runtime()) return;
    DeviceSettingsSnapshot settings = {};
    if (!device_settings_get_snapshot(&settings)) return;
    const DeviceAuxKeyMode next = settings.aux_key_mode == DeviceAuxKeyMode::Volume
        ? DeviceAuxKeyMode::Track : DeviceAuxKeyMode::Volume;
    const esp_err_t ret = device_settings_set_aux_key_mode(next);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "辅助键模式切换失败: %s", esp_err_to_name(ret));
        return;
    }
    const char *message = next == DeviceAuxKeyMode::Volume ? "音量模式" : "切歌模式";
    ESP_LOGI(TAG, "电源键短按: %s", message);
    // Do not force an AOD/off screen to light up for a mode change.
    if (screen_lock_simple_get_power() != ScreenPowerNormal ||
        app_manager_foreground() == AppId::Video) return;
    lv_obj_t *label = lv_label_create(lv_screen_active());
    if (label == nullptr) return;
    lv_label_set_text(label, message);
    lv_obj_set_style_text_font(label, font_manager_get_ui_font(), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_color(label, lv_color_hex(0x202733), 0);
    lv_obj_set_style_bg_opa(label, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(label, 14, 0);
    lv_obj_set_style_pad_all(label, 10, 0);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 18);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_delete_delayed(label, 1200);
}

static void power_handle_short_press()
{
    if (usb_storage_service_blocks_normal_runtime()) return;
    (void)lv_async_call(power_toggle_aux_mode_async, nullptr);
}

static void power_handle_long_press()
{
    PersistentStateStatus status = {};
    (void)persistent_state_get_status(&status);
    ESP_LOGI(TAG, "电源键长按：dirty=0x%08lX，开始音频静音收尾 + 显式NVS保存",
        static_cast<unsigned long>(status.dirty_bits));

    // PMU 后续会自行断电。确认关机意图后立即异步提交 Stop，
    // 让 AudioTask 与 NVS flush 并行执行淡出 -> DAC soft mute -> 零PCM -> 耳放掉电。
    // 这里不 wait，优先把时间留给 Flash 保存。
    if (!audio_service_stop(false)) {
        ESP_LOGW(TAG, "关机音频安全收尾提交失败；继续优先保存NVS");
    } else {
        ESP_LOGI(TAG, "关机音频安全收尾已提交：AudioTask后台执行pop-free Stop");
    }

    const TickType_t flush_begin = xTaskGetTickCount();
    const esp_err_t ret = persistent_state_flush();
    const uint32_t flush_ms = static_cast<uint32_t>(
        (xTaskGetTickCount() - flush_begin) * portTICK_PERIOD_MS
    );

    if (ret == ESP_OK) {
        PersistentStateStatus after = {};
        (void)persistent_state_get_status(&after);
        ESP_LOGI(TAG, "关机NVS保存完成：耗时=%lums remaining_dirty=0x%08lX；等待PMU断电",
            static_cast<unsigned long>(flush_ms),
            static_cast<unsigned long>(after.dirty_bits));
    } else {
        ESP_LOGE(TAG, "关机NVS保存失败：耗时=%lums %s；仍等待PMU断电",
            static_cast<unsigned long>(flush_ms),
            esp_err_to_name(ret));
    }
}

esp_err_t power_service_init()
{
    if (g_ready) {
        return ESP_OK;
    }

    const esp_err_t ret = axp2101_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "AXP2101 初始化失败：%s；电源键事件不可用", esp_err_to_name(ret));
        return ret;
    }

    const TickType_t now = xTaskGetTickCount();
    g_next_poll_tick = now + POWER_KEY_POLL_INTERVAL;
    g_armed_tick = now + POWER_KEY_BOOT_GUARD_TICKS;
    g_ready = true;

    ESP_LOGI(TAG,
        "电源键就绪：AXP2101 短按/长按事件，长按触发NVS保存，上电%dms内忽略事件",
        static_cast<int>(POWER_KEY_BOOT_GUARD_TICKS * portTICK_PERIOD_MS));
    return ESP_OK;
}

void power_service_update()
{
    if (!g_ready) {
        return;
    }

    const TickType_t now = xTaskGetTickCount();
    if (static_cast<int32_t>(now - g_next_poll_tick) < 0) {
        return;
    }
    g_next_poll_tick = now + POWER_KEY_POLL_INTERVAL;

    const axp2101_pwrkey_event_t event = axp2101_take_pwrkey_event();
    if (event == AXP2101_PWRKEY_NONE) {
        return;
    }

    if (static_cast<int32_t>(now - g_armed_tick) < 0) {
        ESP_LOGI(TAG, "上电保护窗口内忽略电源键事件（可能是开机长按尾巴）");
        return;
    }

    screen_lock_simple_notify_user_activity();
    sleep_service_notify_user_activity();

    if (event == AXP2101_PWRKEY_SHORT) {
        power_handle_short_press();
    } else if (event == AXP2101_PWRKEY_LONG) {
        power_handle_long_press();
    }
}
