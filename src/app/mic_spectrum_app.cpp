#include "mic_spectrum_app.h"

#include <math.h>
#include <stdio.h>

#include "app_manager.h"
#include "esp_log.h"
#include "font/font_manager.h"
#include "lvgl.h"
#include "pdm_mic.h"
#include "ui/gesture/gesture_router.h"

static const char *TAG = "麦克风测试";
static constexpr uint8_t kBandCount = 16;
static constexpr size_t kSampleCount = 256;
static constexpr int kMaxBarHeight = 180;

static lv_obj_t *g_root = nullptr;
static lv_obj_t *g_bars[kBandCount] = {};
static lv_obj_t *g_level_label = nullptr;
static lv_obj_t *g_status_label = nullptr;
static lv_timer_t *g_timer = nullptr;
static int32_t g_peak_hold = 0;

static void mic_tick()
{
    UiGestureAction action = UiGestureAction::None;
    if (gesture_router_take_action(&action) && action == UiGestureAction::PullDownFromTop) {
        (void)app_manager_request_foreground(AppId::Music, AppTransitionMode::Exclusive);
        return;
    }

    int16_t samples[kSampleCount] = {};
    size_t count = 0U;
    const esp_err_t ret = pdm_mic_read(samples, kSampleCount, &count, 30U);
    if (ret != ESP_OK || count == 0U) return;

    uint64_t energy = 0U;
    int32_t peak = 0;
    const size_t samples_per_band = count / kBandCount;
    for (uint8_t band = 0; band < kBandCount; ++band) {
        int32_t band_peak = 0;
        const size_t begin = band * samples_per_band;
        const size_t end = band == kBandCount - 1U ? count : begin + samples_per_band;
        for (size_t i = begin; i < end; ++i) {
            const int32_t value = samples[i];
            const int32_t magnitude = value < 0 ? -value : value;
            energy += static_cast<uint64_t>(value * value);
            if (magnitude > band_peak) band_peak = magnitude;
            if (magnitude > peak) peak = magnitude;
        }
        const int32_t height = 4 + (band_peak * (kMaxBarHeight - 4)) / 12000;
        lv_obj_set_height(g_bars[band], LV_MIN(height, kMaxBarHeight));
    }

    if (peak > g_peak_hold) g_peak_hold = peak;
    const uint32_t rms = static_cast<uint32_t>(sqrtf(static_cast<float>(energy / count)));
    char text[96] = {};
    snprintf(text, sizeof(text), "实时电平  %lu\n峰值保持  %ld",
        static_cast<unsigned long>(rms), static_cast<long>(g_peak_hold));
    lv_label_set_text(g_level_label, text);
    lv_label_set_text(g_status_label, rms > 80U ? "已检测到声音，请继续说话测试" : "请对麦克风说话");
}

static esp_err_t mic_create()
{
    if (g_root != nullptr) return ESP_OK;
    g_root = lv_obj_create(lv_screen_active());
    if (g_root == nullptr) return ESP_ERR_NO_MEM;
    lv_obj_set_size(g_root, 460, 460);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_set_style_radius(g_root, 0, 0);
    lv_obj_set_style_border_width(g_root, 0, 0);
    lv_obj_set_style_pad_all(g_root, 0, 0);
    lv_obj_set_style_bg_color(g_root, lv_color_hex(0x080D16), 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);

    const lv_font_t *font = font_manager_get_ui_font();
    lv_obj_t *title = lv_label_create(g_root);
    lv_obj_set_style_text_font(title, font, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xE4EBFA), 0);
    lv_label_set_text(title, "麦克风测试");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 34);

    g_level_label = lv_label_create(g_root);
    lv_obj_set_style_text_font(g_level_label, font, 0);
    lv_obj_set_style_text_align(g_level_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(g_level_label, lv_color_hex(0x9EB9E8), 0);
    lv_label_set_text(g_level_label, "实时电平  0\n峰值保持  0");
    lv_obj_align(g_level_label, LV_ALIGN_TOP_MID, 0, 84);

    lv_obj_t *baseline = lv_obj_create(g_root);
    lv_obj_remove_style_all(baseline);
    lv_obj_set_size(baseline, 326, 2);
    lv_obj_set_style_bg_color(baseline, lv_color_hex(0x263B5C), 0);
    lv_obj_set_style_bg_opa(baseline, LV_OPA_COVER, 0);
    lv_obj_align(baseline, LV_ALIGN_CENTER, 0, 96);

    for (uint8_t i = 0; i < kBandCount; ++i) {
        g_bars[i] = lv_obj_create(g_root);
        lv_obj_remove_style_all(g_bars[i]);
        lv_obj_set_width(g_bars[i], 14);
        lv_obj_set_height(g_bars[i], 4);
        lv_obj_set_style_radius(g_bars[i], 5, 0);
        lv_obj_set_style_bg_color(g_bars[i], lv_color_hex(0x65A9FF), 0);
        lv_obj_set_style_bg_opa(g_bars[i], LV_OPA_COVER, 0);
        lv_obj_align(g_bars[i], LV_ALIGN_BOTTOM_MID, (static_cast<int>(i) - 7) * 20 - 10, -134);
    }

    g_status_label = lv_label_create(g_root);
    lv_obj_set_style_text_font(g_status_label, font, 0);
    lv_obj_set_style_text_color(g_status_label, lv_color_hex(0x8A98AF), 0);
    lv_label_set_text(g_status_label, "请对麦克风说话");
    lv_obj_align(g_status_label, LV_ALIGN_BOTTOM_MID, 0, -64);

    lv_obj_t *hint = lv_label_create(g_root);
    lv_obj_set_style_text_font(hint, font, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x526078), 0);
    lv_label_set_text(hint, "下拉返回");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -28);

    g_timer = lv_timer_create([](lv_timer_t *) { mic_tick(); }, 40U, nullptr);
    if (g_timer == nullptr) {
        lv_obj_delete(g_root);
        g_root = nullptr;
        return ESP_ERR_NO_MEM;
    }
    lv_timer_pause(g_timer);
    return ESP_OK;
}

static esp_err_t mic_enter()
{
    if (g_root == nullptr || g_timer == nullptr) return ESP_ERR_INVALID_STATE;
    const esp_err_t ret = pdm_mic_start();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "无法启动PDM麦克风：%s", esp_err_to_name(ret));
        return ret;
    }
    g_peak_hold = 0;
    lv_label_set_text(g_level_label, "实时电平  0\n峰值保持  0");
    lv_label_set_text(g_status_label, "请对麦克风说话");
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_root);
    gesture_router_reset();
    lv_timer_resume(g_timer);
    return ESP_OK;
}

static esp_err_t mic_leave(AppRunState)
{
    if (g_timer != nullptr) lv_timer_pause(g_timer);
    const esp_err_t ret = pdm_mic_stop();
    if (g_root != nullptr) lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    return ret;
}

static void mic_destroy()
{
    (void)pdm_mic_stop();
    if (g_timer != nullptr) {
        lv_timer_delete(g_timer);
        g_timer = nullptr;
    }
    if (g_root != nullptr) {
        lv_obj_delete(g_root);
        g_root = nullptr;
    }
    for (auto &bar : g_bars) bar = nullptr;
    g_level_label = nullptr;
    g_status_label = nullptr;
}

esp_err_t mic_spectrum_app_register()
{
    AppDescriptor descriptor = {};
    descriptor.id = AppId::MicSpectrum;
    descriptor.name = "麦克风测试";
    descriptor.supports_background = false;
    descriptor.lifecycle.create = mic_create;
    descriptor.lifecycle.enter = mic_enter;
    descriptor.lifecycle.leave = mic_leave;
    descriptor.lifecycle.destroy = mic_destroy;
    return app_manager_register(descriptor);
}
