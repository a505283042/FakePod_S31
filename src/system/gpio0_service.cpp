#include "gpio0_service.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "lvgl.h"

#include "board_pins.h"
#include "screen_lock_simple.h"
#include "sleep_service.h"
#include "bt_audio_avrc.h"
#include "player/player_control.h"
#include "app/app_manager.h"
#include "app/video_app.h"
#include "device_settings.h"
#include "usb_storage_service.h"

namespace {
static const char *TAG = "辅助键";
static constexpr TickType_t KEY_DEBOUNCE_TICKS = pdMS_TO_TICKS(40);
static constexpr uint32_t LONG_PRESS_MS = 400;

struct AuxKey {
    gpio_num_t pin;
    bool up;
    bool ready = false;
    bool armed = false;
    bool raw = false;
    bool stable = false;
    bool tracking = false;
    bool long_fired = false;
    TickType_t changed = 0;
    TickType_t started = 0;
};

static AuxKey g_keys[] = {
    {static_cast<gpio_num_t>(FAKEPOD_AUX_UP_KEY), true},
    {static_cast<gpio_num_t>(FAKEPOD_AUX_KEY), false},
};

static bool pressed(const AuxKey &key)
{
    return gpio_get_level(key.pin) == 0;
}

static void track_async(void *ctx)
{
    if (usb_storage_service_blocks_normal_runtime()) return;
    const auto *key = static_cast<const AuxKey *>(ctx);
    const AppId foreground = app_manager_foreground();
    if (!bt_audio_avrc_is_sink_mode() &&
        foreground != AppId::Music && foreground != AppId::Ebook) return;
    if (key->up) (void)player_control_previous();
    else (void)player_control_next();
}

static void short_press(AuxKey &key)
{
    DeviceSettingsSnapshot settings = {};
    const bool track = device_settings_get_snapshot(&settings) &&
        settings.aux_key_mode == DeviceAuxKeyMode::Track;
    ESP_LOGI(TAG, "GPIO%d short: %s %s", static_cast<int>(key.pin),
        track ? "track" : "volume", key.up ? "up/previous" : "down/next");
    if (!track) {
        if (key.up) (void)player_control_volume_up(1U);
        else (void)player_control_volume_down(1U);
        return;
    }
    const AppId foreground = app_manager_foreground();
    if (bt_audio_avrc_is_sink_mode() || foreground == AppId::Music || foreground == AppId::Ebook) {
        (void)lv_async_call(track_async, &key);
    } else if (foreground == AppId::Video && video_app_remote_control_active()) {
        (void)video_app_remote_submit(key.up ? VideoRemoteCommand::Previous : VideoRemoteCommand::Next);
    }
}

static void long_press(AuxKey &key)
{
    if (key.up) return; // GPIO60 long press intentionally unassigned.
    const ScreenLockState lock = screen_lock_simple_get_lock();
    const ScreenPowerState power = screen_lock_simple_get_power();
    if (lock == ScreenLockLocked || power != ScreenPowerNormal) {
        ESP_LOGI(TAG, "GPIO61 long: wake + unlock");
        (void)screen_lock_simple_wake_and_unlock();
        screen_action_menu_close(false);
    } else if (screen_action_menu_is_open()) {
        screen_action_menu_close(false);
    } else if (app_manager_foreground() == AppId::Music) {
        screen_action_menu_open();
    }
}

static esp_err_t init_key(AuxKey &key)
{
    if (key.ready) return ESP_OK;
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << key.pin;
    cfg.mode = GPIO_MODE_INPUT;
    cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    const esp_err_t ret = gpio_config(&cfg);
    if (ret != ESP_OK) return ret;
    key.raw = key.stable = pressed(key);
    key.changed = xTaskGetTickCount();
    key.armed = !key.stable; // no accidental action from a held strapping key at boot
    key.tracking = false;
    key.long_fired = false;
    key.ready = true;
    ESP_LOGI(TAG, "GPIO%d ready, armed=%d", static_cast<int>(key.pin), key.armed);
    return ESP_OK;
}

static void update_key(AuxKey &key, TickType_t now)
{
    if (!key.ready) return;
    const bool raw = pressed(key);
    if (raw != key.raw) {
        key.raw = raw;
        key.changed = now;
        return;
    }
    if (raw != key.stable) {
        if (now - key.changed < KEY_DEBOUNCE_TICKS) return;
        key.stable = raw;
        if (raw) {
            if (!key.armed) return;
            key.started = now;
            key.tracking = true;
            key.long_fired = false;
            screen_lock_simple_notify_user_activity();
            sleep_service_notify_user_activity();
        } else {
            if (!key.armed) key.armed = true;
            else if (key.tracking && !key.long_fired &&
                (now - key.started) * portTICK_PERIOD_MS < LONG_PRESS_MS) short_press(key);
            key.tracking = false;
            key.long_fired = false;
        }
        return;
    }
    if (raw && key.armed && key.tracking && !key.long_fired &&
        (now - key.started) * portTICK_PERIOD_MS >= LONG_PRESS_MS) {
        key.long_fired = true;
        long_press(key);
    }
}
} // namespace

esp_err_t gpio0_service_init()
{
    esp_err_t first = ESP_OK;
    for (auto &key : g_keys) {
        const esp_err_t ret = init_key(key);
        if (first == ESP_OK && ret != ESP_OK) first = ret;
    }
    return first;
}

void gpio0_service_update()
{
    const TickType_t now = xTaskGetTickCount();
    for (auto &key : g_keys) update_key(key, now);
}

void gpio0_service_suspend()
{
    // While MSC owns storage, discard held gestures. Require release before
    // a subsequent playback action; no pre-handoff key event can leak through.
    for (auto &key : g_keys) {
        if (!key.ready) continue;
        key.raw = key.stable = pressed(key);
        key.changed = xTaskGetTickCount();
        key.armed = !key.raw;
        key.tracking = false;
        key.long_fired = false;
    }
}
