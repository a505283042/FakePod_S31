#include "lyrics_view.h"

#include <stdio.h>
#include <string.h>

#include "audio_service.h"
#include "board_pins.h"
#include "esp_log.h"
#include "app_diag_config.h"
#include "esp_timer.h"
#include "font/font_manager.h"
#include "gesture/gesture_router.h"
#include "input/touch_input.h"
#include "lyrics_service.h"
#include "system/bt_audio_avrc.h"
#include "nas_library_source.h"
#include "lyrics_text_layout.h"
#include "media_catalog_v2.h"
#include "player_control.h"
#include "player_state.h"
#include "system/screen_lock_simple.h"
#include "system/bt_audio_avrc.h"
#include "screens/cassette_view.h"
#include "ui_common.h"

namespace {

static const char *TAG = "歌词界面";

#if APP_DIAG_BOOT_VERBOSE
#define UI_PAGE_BOOT_LOGI(...) ESP_LOGI(TAG, __VA_ARGS__)
#else
#define UI_PAGE_BOOT_LOGI(...) APP_DIAG_DISCARDED_LOGI(TAG, __VA_ARGS__)
#endif

#if APP_DIAG_UI_INTERACTION
#define UI_PAGE_INTERACTION_LOGI(...) ESP_LOGI(TAG, __VA_ARGS__)
#else
#define UI_PAGE_INTERACTION_LOGI(...) APP_DIAG_DISCARDED_LOGI(TAG, __VA_ARGS__)
#endif

static constexpr int32_t LYRICS_LINE_X = 22;
static constexpr int32_t LYRICS_LINE_W = 416;
static constexpr int32_t LYRICS_CENTER_Y = 232;
static constexpr int32_t LYRICS_FAR_H = 30;
static constexpr int32_t LYRICS_NEAR_H = 32;
static constexpr int32_t LYRICS_CURRENT_SINGLE_H = 34;
static constexpr int32_t LYRICS_SENTENCE_GAP = 14;
static constexpr int32_t LYRICS_FAR_GAP = 12;
static constexpr int32_t LYRICS_CURRENT_LINE_SPACE = 2;
static constexpr uint32_t LYRICS_POLL_MS = 40U;
static constexpr uint32_t LYRICS_MOTION_MS = 33U;
static constexpr uint32_t LYRICS_TRANSITION_MS = 300U;
// P1.5R.1.2：歌词平滑动画属于装饰层，触摸期间及松手后短窗口直接让路。
static constexpr uint32_t LYRICS_INTERACTION_YIELD_MS = 120U;
static constexpr uint32_t LYRICS_ACCENT_RGB = 0x74B5E3U;
// 歌词配色分层：当前句最亮；已唱过的句子比即将到来的句子更暗，
// 形成“过去浅 → 未来中 → 当前强”的阅读层级。
static constexpr uint32_t LYRICS_COLOR_CURRENT_UNSUNG = 0xDCE5EFU;
// 当前句已唱部分用高饱和亮青蓝，和未唱的近白拉开明显色差。
static constexpr uint32_t LYRICS_COLOR_CURRENT_SUNG = 0x59C3FAU;
static constexpr uint32_t LYRICS_COLOR_NEAR_PREV = 0x79828FU;
static constexpr uint32_t LYRICS_COLOR_FAR_PREV = 0x51596AU;
static constexpr uint32_t LYRICS_COLOR_NEAR_NEXT = 0x9BA6B4U;
static constexpr uint32_t LYRICS_COLOR_FAR_NEXT = 0x6B7480U;
// 同一句里的翻译与罗马音各用一色；未唱偏暗、已唱明显提亮，唱到哪一目了然。
static constexpr uint32_t LYRICS_COLOR_TRANSLATION = 0x7E8C9CU;
static constexpr uint32_t LYRICS_COLOR_TRANSLATION_SUNG = 0xCEE3F2U;
static constexpr uint32_t LYRICS_COLOR_ROMANIZATION = 0x8A7A5CU;
static constexpr uint32_t LYRICS_COLOR_ROMANIZATION_SUNG = 0xE4C88AU;

// P1.4.3：歌词页只增加底部局部控制 Overlay，不做 460x460 全屏 alpha。
// P1.5.3.2R.12：5 秒自动隐藏；默认只接受点击。控制行改为
// “模式 / 上一曲 / 播放 / 下一曲 / 音量”，音量仍必须先点击图标才开启纵向调节。
static constexpr uint32_t LYRICS_OVERLAY_TIMEOUT_MS = 5000U;
static constexpr int32_t LYRICS_OVERLAY_Y = 318;
static constexpr int32_t LYRICS_OVERLAY_H = 142;
static constexpr int32_t LYRICS_PROGRESS_SCALE = 10000;
static constexpr int32_t LYRICS_VOLUME_FULL_SCALE_PX = 220;
// 与封面主页共用同一安全点击区策略：边缘只留给页面级手势。
static constexpr int16_t LYRICS_OVERLAY_TAP_SAFE_LEFT_PX = 36;
static constexpr int16_t LYRICS_OVERLAY_TAP_SAFE_TOP_PX = 60;
static constexpr int16_t LYRICS_OVERLAY_TAP_SAFE_RIGHT_PX = 423;
static constexpr int16_t LYRICS_OVERLAY_TAP_SAFE_BOTTOM_PX = 404;
static constexpr int16_t LYRICS_OVERLAY_TAP_MAX_MOVE_PX = 12;

struct LyricsLayout
{
    int32_t y[LYRICS_VIEW_WINDOW_LINES] = {};
    int32_t h[LYRICS_VIEW_WINDOW_LINES] = {};
    int32_t primary_h = LYRICS_CURRENT_SINGLE_H;
    uint8_t aux_slots = 0;
};

static lv_obj_t *g_root = nullptr;
static lv_obj_t *g_title = nullptr;
static lv_obj_t *g_artist = nullptr;
static lv_obj_t *g_status = nullptr;
static lv_obj_t *g_lines[LYRICS_VIEW_WINDOW_LINES] = {};
static lv_obj_t *g_time = nullptr;
static lv_obj_t *g_language_button = nullptr;
static lv_obj_t *g_language_label = nullptr;
static lv_obj_t *g_language_menu = nullptr;
static lv_obj_t *g_manual_prev = nullptr;
static lv_obj_t *g_manual_next = nullptr;
static uint32_t g_manual_page = 0;
static uint32_t g_manual_pages = 0;
static bool g_manual_controls_attempted = false;
static lv_obj_t *g_aux_lines[2] = {};
static LyricsMarquee g_primary_marquee;
static LyricsMarquee g_aux_marquees[2];
static uint16_t g_language_modes = 0;
static LyricsDisplayMode g_language_effective = LyricsDisplayMode::Original;
static constexpr int32_t kAuxLineHeight = 30;
static lv_timer_t *g_poll_timer = nullptr;
static lv_timer_t *g_motion_timer = nullptr;

static lv_obj_t *g_control_overlay = nullptr;
static lv_obj_t *g_overlay_progress = nullptr;
static lv_obj_t *g_overlay_current_time = nullptr;
static lv_obj_t *g_overlay_total_time = nullptr;
static lv_obj_t *g_overlay_volume = nullptr;
static lv_obj_t *g_overlay_volume_button = nullptr;
static lv_obj_t *g_overlay_mode_button = nullptr;
static lv_obj_t *g_overlay_play_symbol = nullptr;
static lv_timer_t *g_overlay_timer = nullptr;
static bool g_overlay_visible = false;

static bool g_overlay_progress_dragging = false;
static bool g_overlay_seek_pending = false;
static uint64_t g_overlay_progress_total_ms = 0U;
static uint64_t g_overlay_progress_preview_ms = 0U;
static uint32_t g_overlay_progress_track = UINT32_MAX;
static uint32_t g_overlay_progress_playback_revision = 0U;
static uint32_t g_overlay_seek_base_revision = 0U;
static uint32_t g_overlay_seek_started_tick = 0U;

static bool g_overlay_volume_dragging = false;
static bool g_overlay_volume_adjust_armed = false;
static uint8_t g_overlay_volume_start = 0U;
static uint8_t g_overlay_volume_preview = 0U;
static uint32_t g_overlay_volume_sequence = 0U;

static bool g_visible = false;
static uint32_t g_requested_track = UINT32_MAX;
static uint32_t g_last_document_revision = 0U;
static uint32_t g_last_current_line = UINT32_MAX;
static uint32_t g_last_time_second = UINT32_MAX;
static uint32_t g_last_title_track = UINT32_MAX;
static uint32_t g_last_playback_revision = 0U;
static uint32_t g_last_seek_revision = 0U;
static LyricsLayout g_rest_layout = {};
static bool g_have_layout = false;

static bool g_motion_active = false;
static int64_t g_motion_start_us = 0;
static int32_t g_motion_from_y[LYRICS_VIEW_WINDOW_LINES] = {};
static int32_t g_motion_to_y[LYRICS_VIEW_WINDOW_LINES] = {};

static uint32_t g_clock_track = UINT32_MAX;
static uint32_t g_clock_playback_revision = 0U;
static uint32_t g_clock_seek_revision = 0U;
static AudioPlaybackState g_clock_state = AudioPlaybackState::Starting;
static uint64_t g_clock_observed_position_ms = UINT64_MAX;
static uint64_t g_clock_anchor_position_ms = 0U;
static int64_t g_clock_anchor_us = 0;

static void lyrics_view_cancel_motion(bool snap_to_rest);
static void lyrics_view_timer_cb(lv_timer_t *timer);
static void lyrics_view_label_set_text_if_changed(lv_obj_t *label, const char *text);
static void lyrics_view_language_menu_close();

static lv_obj_t *lyrics_view_create_label(
    lv_obj_t *parent,
    const char *text,
    lv_color_t color,
    int32_t width,
    int32_t height)
{
    lv_obj_t *label = lv_label_create(parent);
    if (!label) return nullptr;
    ui_common_lock_object(label);
    lv_label_set_text(label, text != nullptr ? text : "");
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_size(label, width, height);
    lv_obj_set_style_text_font(label, font_manager_get_ui_font(), 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(label, 0, 0);
    return label;
}

static bool lyrics_view_click_suppressed()
{
    return gesture_router_should_suppress_click();
}

static void lyrics_view_control_capture_cb(lv_event_t *event)
{
    if (event == nullptr) {
        return;
    }
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        gesture_router_set_control_capture(true);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        gesture_router_set_control_capture(false);
    }
}

static lv_obj_t *lyrics_view_create_symbol_button(
    lv_obj_t *parent,
    int32_t size,
    const char *symbol)
{
    lv_obj_t *button = lv_button_create(parent);
    ui_common_lock_object(button);
    lv_obj_set_size(button, size, size);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(button, 38, 0);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_add_event_cb(button, lyrics_view_control_capture_cb, LV_EVENT_ALL, nullptr);

    lv_obj_t *label = lv_label_create(button);
    ui_common_lock_object(label);
    lv_label_set_text(label, symbol != nullptr ? symbol : "");
    lv_obj_set_style_text_font(label, lv_font_default(), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(label);
    return button;
}

static void lyrics_view_mode_icon_draw_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_DRAW_MAIN) {
        return;
    }

    lv_layer_t *layer = lv_event_get_layer(event);
    lv_obj_t *obj = lv_event_get_current_target_obj(event);
    if (layer == nullptr || obj == nullptr) {
        return;
    }

    lv_area_t coords = {};
    lv_obj_get_coords(obj, &coords);
    const int32_t cx = (coords.x1 + coords.x2) / 2;
    const int32_t cy = (coords.y1 + coords.y2) / 2;

    lv_draw_line_dsc_t line = {};
    lv_draw_line_dsc_init(&line);
    // 蓝牙接收时循环模式由手机决定，AVRCP 无法同步读取/设置，图标置灰不可点。
    line.color = lv_color_hex(bt_audio_avrc_is_sink_mode() ? 0x5B6270 : 0xF5F7FA);
    line.width = 3;
    line.opa = bt_audio_avrc_is_sink_mode() ? LV_OPA_60 : LV_OPA_COVER;
    line.round_start = 1U;
    line.round_end = 1U;

    auto draw = [&](int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
        line.p1.x = x0; line.p1.y = y0;
        line.p2.x = x1; line.p2.y = y1;
        lv_draw_line(layer, &line);
    };
    auto arrow_right = [&](int32_t x, int32_t y) {
        draw(x - 6, y - 5, x, y);
        draw(x - 6, y + 5, x, y);
    };
    auto arrow_left = [&](int32_t x, int32_t y) {
        draw(x + 6, y - 5, x, y);
        draw(x + 6, y + 5, x, y);
    };

    switch (player_control_get_loop_mode()) {
        case PlayerLoopMode::Sequential:
            draw(cx - 15, cy, cx + 13, cy);
            arrow_right(cx + 13, cy);
            break;
        case PlayerLoopMode::ListRepeat:
        case PlayerLoopMode::SingleRepeat:
            draw(cx - 13, cy - 9, cx + 11, cy - 9);
            arrow_right(cx + 11, cy - 9);
            draw(cx + 14, cy - 5, cx + 14, cy + 6);
            draw(cx + 13, cy + 9, cx - 11, cy + 9);
            arrow_left(cx - 11, cy + 9);
            draw(cx - 14, cy + 5, cx - 14, cy - 6);
            if (player_control_get_loop_mode() == PlayerLoopMode::SingleRepeat) {
                draw(cx, cy - 3, cx, cy + 4);
                draw(cx - 2, cy - 1, cx, cy - 3);
            }
            break;
        case PlayerLoopMode::Shuffle:
            draw(cx - 15, cy - 9, cx - 7, cy - 9);
            draw(cx - 7, cy - 9, cx + 6, cy + 9);
            draw(cx + 6, cy + 9, cx + 14, cy + 9);
            arrow_right(cx + 14, cy + 9);
            draw(cx - 15, cy + 9, cx - 7, cy + 9);
            draw(cx - 7, cy + 9, cx + 6, cy - 9);
            draw(cx + 6, cy - 9, cx + 14, cy - 9);
            arrow_right(cx + 14, cy - 9);
            break;
    }
}

static void lyrics_view_volume_icon_draw_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_DRAW_MAIN) {
        return;
    }

    lv_layer_t *layer = lv_event_get_layer(event);
    lv_obj_t *obj = lv_event_get_current_target_obj(event);
    if (layer == nullptr || obj == nullptr) {
        return;
    }

    lv_area_t coords = {};
    lv_obj_get_coords(obj, &coords);
    const int32_t cx = (coords.x1 + coords.x2) / 2;
    const int32_t cy = (coords.y1 + coords.y2) / 2;

    lv_draw_line_dsc_t line = {};
    lv_draw_line_dsc_init(&line);
    line.color = lv_color_hex(g_overlay_volume_adjust_armed ? LYRICS_ACCENT_RGB : 0xF5F7FA);
    line.width = 3;
    line.opa = LV_OPA_COVER;
    line.round_start = 1U;
    line.round_end = 1U;

    auto draw = [&](int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
        line.p1.x = x0; line.p1.y = y0;
        line.p2.x = x1; line.p2.y = y1;
        lv_draw_line(layer, &line);
    };

    // 58px 触摸圆内使用和主页同量级的大号扬声器，歌词页不再使用小字体 glyph。
    draw(cx - 15, cy - 6, cx - 8, cy - 6);
    draw(cx - 15, cy + 6, cx - 8, cy + 6);
    draw(cx - 15, cy - 6, cx - 15, cy + 6);
    draw(cx - 8, cy - 6, cx + 1, cy - 14);
    draw(cx - 8, cy + 6, cx + 1, cy + 14);
    draw(cx + 1, cy - 14, cx + 1, cy + 14);
    draw(cx + 7, cy - 7, cx + 11, cy - 3);
    draw(cx + 11, cy - 3, cx + 11, cy + 3);
    draw(cx + 11, cy + 3, cx + 7, cy + 7);
    draw(cx + 13, cy - 12, cx + 18, cy - 6);
    draw(cx + 18, cy - 6, cx + 18, cy + 6);
    draw(cx + 18, cy + 6, cx + 13, cy + 12);
}

static lv_obj_t *lyrics_view_create_draw_button(
    lv_obj_t *parent,
    int32_t size,
    lv_event_cb_t draw_cb)
{
    lv_obj_t *button = lv_button_create(parent);
    ui_common_lock_object(button);
    lv_obj_set_size(button, size, size);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(button, 38, 0);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_add_event_cb(button, lyrics_view_control_capture_cb, LV_EVENT_ALL, nullptr);
    if (draw_cb != nullptr) {
        lv_obj_add_event_cb(button, draw_cb, LV_EVENT_DRAW_MAIN, nullptr);
    }
    return button;
}

static void lyrics_view_overlay_arm_timeout()
{
    if (!g_overlay_visible || g_overlay_timer == nullptr) {
        return;
    }
    lv_timer_set_period(g_overlay_timer, LYRICS_OVERLAY_TIMEOUT_MS);
    lv_timer_reset(g_overlay_timer);
    lv_timer_resume(g_overlay_timer);
}

static void lyrics_view_overlay_cancel_progress()
{
    g_overlay_progress_dragging = false;
    g_overlay_seek_pending = false;
    g_overlay_progress_total_ms = 0U;
    g_overlay_progress_preview_ms = 0U;
    g_overlay_progress_track = UINT32_MAX;
    g_overlay_progress_playback_revision = 0U;
    g_overlay_seek_base_revision = 0U;
    g_overlay_seek_started_tick = 0U;
}

static void lyrics_view_set_volume_adjust_armed(bool armed)
{
    g_overlay_volume_adjust_armed = armed && g_overlay_visible;
    gesture_router_set_vertical_adjust_enabled(g_overlay_volume_adjust_armed);
    if (!g_overlay_volume_adjust_armed) {
        g_overlay_volume_dragging = false;
    }
    if (g_overlay_volume_button != nullptr) {
        lv_obj_set_style_bg_opa(
            g_overlay_volume_button,
            g_overlay_volume_adjust_armed ? 150 : 38,
            0);
        lv_obj_invalidate(g_overlay_volume_button);
    }
}

static void lyrics_view_overlay_show()
{
    if (g_control_overlay == nullptr) {
        return;
    }
    if (!g_overlay_visible) {
        // 控制栏是半透明叠层：打开时只收束进行中的缓动，歌词仍继续更新。
        lyrics_view_cancel_motion(true);
        g_overlay_visible = true;
        lyrics_view_set_volume_adjust_armed(false);
        lv_obj_remove_flag(g_control_overlay, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_control_overlay);
        // 控制栏自带时间与操作，左下角切换和右下角时间暂时让位。
        if (g_language_button != nullptr) {
            lv_obj_add_flag(g_language_button, LV_OBJ_FLAG_HIDDEN);
        }
        if (g_time != nullptr) {
            lv_obj_add_flag(g_time, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (g_overlay_mode_button != nullptr) {
        lv_obj_invalidate(g_overlay_mode_button);
    }
    lyrics_view_overlay_arm_timeout();
}

static void lyrics_view_overlay_hide()
{
    if (g_control_overlay == nullptr || !g_overlay_visible) {
        return;
    }
    lyrics_view_set_volume_adjust_armed(false);
    g_overlay_visible = false;
    lyrics_view_overlay_cancel_progress();
    if (g_overlay_timer != nullptr) {
        lv_timer_pause(g_overlay_timer);
    }
    lv_obj_add_flag(g_control_overlay, LV_OBJ_FLAG_HIDDEN);
    // 控制栏收起后恢复左下角切换与右下角时间。
    if (g_language_button != nullptr) {
        lv_obj_remove_flag(g_language_button, LV_OBJ_FLAG_HIDDEN);
    }
    if (g_time != nullptr) {
        lv_obj_remove_flag(g_time, LV_OBJ_FLAG_HIDDEN);
    }
}

static void lyrics_view_overlay_timeout_cb(lv_timer_t *timer)
{
    (void)timer;
    if (g_overlay_progress_dragging || g_overlay_seek_pending || g_overlay_volume_dragging) {
        lyrics_view_overlay_arm_timeout();
        return;
    }
    lyrics_view_overlay_hide();
}

static void lyrics_view_root_tap_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_CLICKED ||
        lyrics_view_click_suppressed() ||
        !gesture_router_press_was_tap(LYRICS_OVERLAY_TAP_MAX_MOVE_PX)) {
        return;
    }
    if (g_language_menu) {
        lyrics_view_language_menu_close();
        return;
    }
    if (g_overlay_visible) {
        lyrics_view_overlay_hide();
        return;
    }
    if (!gesture_router_press_started_in_rect(
            LYRICS_OVERLAY_TAP_SAFE_LEFT_PX,
            LYRICS_OVERLAY_TAP_SAFE_TOP_PX,
            LYRICS_OVERLAY_TAP_SAFE_RIGHT_PX,
            LYRICS_OVERLAY_TAP_SAFE_BOTTOM_PX)) {
        return;
    }
    lyrics_view_overlay_show();
}

static const char *lyrics_view_language_name(LyricsDisplayMode mode)
{
    switch (mode) {
    case LyricsDisplayMode::Original: return "原文";
    case LyricsDisplayMode::Translation: return "翻译";
    case LyricsDisplayMode::Romanization: return "罗马音";
    case LyricsDisplayMode::OriginalTranslation: return "原文＋翻译";
    case LyricsDisplayMode::OriginalRomanization: return "原文＋罗马音";
    case LyricsDisplayMode::All: return "全部";
    case LyricsDisplayMode::Alternate1: return "副轨 1";
    case LyricsDisplayMode::Alternate2: return "副轨 2";
    default: return "原文";
    }
}

// 只有原文一种内容时没有任何可切换项，按钮只做灰色说明，不弹类型列表。
static bool lyrics_view_modes_switchable(uint16_t modes)
{
    return (modes & ~lyrics_mode_bit(LyricsDisplayMode::Original)) != 0U;
}

static void lyrics_view_language_menu_close()
{
    if (!g_language_menu) return;
    lv_obj_t *menu = g_language_menu;
    g_language_menu = nullptr;
    lv_obj_add_flag(menu,LV_OBJ_FLAG_HIDDEN);
    // May be called from a child click callback; delete outside event dispatch.
    lv_obj_delete_async(menu);
}

static void lyrics_view_language_select_cb(lv_event_t *event)
{
    if (!event || lv_event_get_code(event) != LV_EVENT_CLICKED ||
        lyrics_view_click_suppressed() || !g_language_menu) return;
    const auto mode = static_cast<LyricsDisplayMode>(
        reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    if (!(g_language_modes & lyrics_mode_bit(mode))) return;
    lyrics_view_language_menu_close();
    if (lyrics_service_set_display_mode(mode)) lyrics_view_timer_cb(nullptr);
}

static void lyrics_view_language_button_cb(lv_event_t *event)
{
    if (!event || lv_event_get_code(event) != LV_EVENT_CLICKED ||
        lyrics_view_click_suppressed() || !lyrics_view_modes_switchable(g_language_modes) ||
        bt_audio_avrc_is_sink_mode()) return;
    if (g_language_menu) { lyrics_view_language_menu_close(); return; }
    lyrics_view_overlay_hide();
    lyrics_view_timer_cb(nullptr);
    if (!lyrics_view_modes_switchable(g_language_modes)) return;
    // A compact drop-down; unavailable semantic modes are visible but disabled.
    g_language_menu = lv_obj_create(g_root);
    if (!g_language_menu) return;
    ui_common_lock_object(g_language_menu);
    lv_obj_set_style_bg_color(g_language_menu,lv_color_hex(0x10151C),0);
    lv_obj_set_style_bg_opa(g_language_menu,LV_OPA_COVER,0);
    lv_obj_set_style_radius(g_language_menu,12,0);
    lv_obj_set_style_border_width(g_language_menu,1,0);
    lv_obj_set_style_border_color(g_language_menu,lv_color_hex(0x354350),0);
    lv_obj_set_style_pad_all(g_language_menu,0,0);
    lv_obj_clear_flag(g_language_menu,LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_language_menu,LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_language_menu,lyrics_view_control_capture_cb,LV_EVENT_ALL,nullptr);

    // 弹窗从屏幕顶部一直铺到左下角切换按钮上方：边框高度固定，行高随类型数量自适应，
    // 类型较少时每行间距自然更宽松。
    static constexpr int32_t kMenuTop = 10;
    static constexpr int32_t kMenuBottom = 396;   // 切换按钮顶部 404 之上留 8px
    // 与左下角切换按钮左边缘对齐且同宽，整体像一条从按钮往上撑到顶部的竖列。
    static constexpr int32_t kMenuLeft = 18;
    static constexpr int32_t kMenuWidth = 176;
    const int32_t menu_height = kMenuBottom - kMenuTop;

    int32_t row_count = 0;
    for (uint8_t value = 0; value < static_cast<uint8_t>(LyricsDisplayMode::Count); ++value) {
        const auto mode = static_cast<LyricsDisplayMode>(value);
        if (value >= static_cast<uint8_t>(LyricsDisplayMode::Alternate1) &&
            (g_language_modes & lyrics_mode_bit(mode)) == 0U) continue;
        ++row_count;
    }
    int32_t row_height = row_count > 0 ? menu_height / row_count : menu_height;
    if (row_height > 64) row_height = 64;
    if (row_height < 34) row_height = 34;
    const int32_t first_row_y =
        (menu_height - row_height * row_count) / 2 + 3;

    int32_t row = 0;
    for (uint8_t value = 0; value < static_cast<uint8_t>(LyricsDisplayMode::Count); ++value) {
        const auto mode = static_cast<LyricsDisplayMode>(value);
        const bool available = (g_language_modes & lyrics_mode_bit(mode)) != 0U;
        if (value >= static_cast<uint8_t>(LyricsDisplayMode::Alternate1) && !available) continue;
        lv_obj_t *button = lv_button_create(g_language_menu);
        if (!button) { lyrics_view_language_menu_close(); return; }
        ui_common_lock_object(button);
        lv_obj_set_pos(button,7,first_row_y+row*row_height);
        lv_obj_set_size(button,kMenuWidth-14,row_height-6);
        lv_obj_set_style_radius(button,7,0);
        lv_obj_set_style_border_width(button,0,0);
        lv_obj_set_style_shadow_width(button,0,0);
        lv_obj_set_style_bg_color(button,lv_color_hex(mode == g_language_effective ? 0x29465A : 0x10151C),0);
        lv_obj_set_style_bg_opa(button,LV_OPA_COVER,0);
        lv_obj_t *label = lv_label_create(button);
        if (!label) { lyrics_view_language_menu_close(); return; }
        ui_common_lock_object(label);
        lv_obj_set_style_text_font(label,font_manager_get_ui_font(),0);
        lv_obj_set_style_text_color(label,lv_color_hex(available ? 0xE8EDF2 : 0x505864),0);
        lv_label_set_text(label,lyrics_view_language_name(mode));
        lv_obj_center(label);
        lv_obj_add_event_cb(button,lyrics_view_control_capture_cb,LV_EVENT_ALL,nullptr);
        if (available)
            lv_obj_add_event_cb(button,lyrics_view_language_select_cb,LV_EVENT_CLICKED,
                               reinterpret_cast<void *>(static_cast<uintptr_t>(value)));
        else lv_obj_add_state(button,LV_STATE_DISABLED);
        ++row;
    }
    // 弹窗边框固定撑到屏幕顶部，行高已在上面按类型数量算好。
    lv_obj_set_size(g_language_menu,kMenuWidth,menu_height);
    lv_obj_align(g_language_menu,LV_ALIGN_TOP_LEFT,kMenuLeft,kMenuTop);
    lv_obj_move_foreground(g_language_menu);
    screen_lock_simple_raise();
}

static void lyrics_view_manual_page_cb(lv_event_t *event)
{
    if (!g_manual_pages || lyrics_view_click_suppressed()) return;
    if (lv_event_get_current_target_obj(event)==g_manual_prev) {
        if (g_manual_page) --g_manual_page;
    } else if (g_manual_page+1U<g_manual_pages) ++g_manual_page;
    lyrics_view_timer_cb(nullptr);
}

static lv_obj_t *lyrics_view_create_manual_button(const char *symbol,int32_t x)
{
    if (!g_root) return nullptr;
    auto *button=lv_button_create(g_root);
    if (!button) return nullptr;
    ui_common_lock_object(button);
    lv_obj_set_size(button,36,36);
    lv_obj_align(button,LV_ALIGN_TOP_MID,x,81);
    lv_obj_set_style_radius(button,LV_RADIUS_CIRCLE,0);
    lv_obj_set_style_bg_color(button,lv_color_hex(0x202C38),0);
    lv_obj_set_style_shadow_width(button,0,0);
    lv_obj_set_style_pad_all(button,0,0);
    auto *label=lv_label_create(button);
    if (!label) { lv_obj_delete(button); return nullptr; }
    ui_common_lock_object(label);
    lv_label_set_text(label,symbol);
    lv_obj_set_style_text_font(label,lv_font_default(),0);
    lv_obj_center(label);
    lv_obj_add_event_cb(button,lyrics_view_control_capture_cb,LV_EVENT_ALL,nullptr);
    lv_obj_add_event_cb(button,lyrics_view_manual_page_cb,LV_EVENT_CLICKED,nullptr);
    return button;
}

static void lyrics_view_language_sync(const LyricsWindowSnapshot *window)
{
    const bool manual=window && window->state==LyricsLoadState::Ready && window->unsynced;
    g_manual_pages=manual ? static_cast<uint32_t>((window->line_count+LYRICS_VIEW_WINDOW_LINES-1U)/
        LYRICS_VIEW_WINDOW_LINES) : 0U;
    if (manual) {
        g_manual_page=window->current_line_index;
        if (!g_manual_controls_attempted) {
            g_manual_controls_attempted=true;
            if (!g_manual_prev) g_manual_prev=lyrics_view_create_manual_button(LV_SYMBOL_LEFT,-145);
            if (!g_manual_next) g_manual_next=lyrics_view_create_manual_button(LV_SYMBOL_RIGHT,145);
        }
    } else g_manual_controls_attempted=false;
    lv_obj_t *manual_buttons[]={g_manual_prev,g_manual_next};
    for (auto *button : manual_buttons) {
        if (!button) continue;
        if (manual) {
            if (lv_obj_has_flag(button,LV_OBJ_FLAG_HIDDEN)) lv_obj_remove_flag(button,LV_OBJ_FLAG_HIDDEN);
            const bool disabled=button==g_manual_prev ? g_manual_page==0U : g_manual_page+1U>=g_manual_pages;
            if (disabled && !lv_obj_has_state(button,LV_STATE_DISABLED)) lv_obj_add_state(button,LV_STATE_DISABLED);
            else if (!disabled && lv_obj_has_state(button,LV_STATE_DISABLED)) lv_obj_remove_state(button,LV_STATE_DISABLED);
        } else if (!lv_obj_has_flag(button,LV_OBJ_FLAG_HIDDEN)) lv_obj_add_flag(button,LV_OBJ_FLAG_HIDDEN);
    }
    const uint16_t available = window && window->state == LyricsLoadState::Ready && !manual
        ? window->available_modes : 0U;
    const auto mode = available ? window->effective_mode : LyricsDisplayMode::Original;
    if (available != g_language_modes || mode != g_language_effective) {
        lyrics_view_language_menu_close();
        g_language_modes = available;
        g_language_effective = mode;
    }
    if (!g_language_button || !g_language_label) return;
    // 只有原文时没有可切换内容：按钮直接写明“仅原文”，保持灰态且不弹列表。
    const bool switchable = lyrics_view_modes_switchable(available);
    char page_text[48]={};
    if (manual) snprintf(page_text,sizeof(page_text),"未同步 %lu/%lu",
        static_cast<unsigned long>(g_manual_page+1U),static_cast<unsigned long>(g_manual_pages));
    const char *text = manual ? page_text
        : (switchable ? lyrics_view_language_name(mode) : "仅原文");
    lyrics_view_label_set_text_if_changed(g_language_label,text);
    const bool disabled = lv_obj_has_state(g_language_button,LV_STATE_DISABLED);
    if (switchable && disabled) {
        lv_obj_remove_state(g_language_button,LV_STATE_DISABLED);
        lv_obj_set_style_text_color(g_language_label,lv_color_hex(0xD5DFE8),0);
    } else if (!switchable && !disabled) {
        // 无可切换项时保持灰色常驻，点击不再展开类型列表。
        lv_obj_add_state(g_language_button,LV_STATE_DISABLED);
        lv_obj_set_style_text_color(g_language_label,lv_color_hex(0x646D78),0);
    }
}

static uint32_t lyrics_view_current_track()
{
    const size_t selected = player_state_get_index();
    return selected <= UINT32_MAX ? static_cast<uint32_t>(selected) : UINT32_MAX;
}

static uint64_t lyrics_view_total_ms(const AudioStateSnapshot &snapshot)
{
    if (snapshot.sample_rate_hz == 0U || snapshot.total_frames == 0U) {
        return 0U;
    }
    return (snapshot.total_frames * 1000ULL) / snapshot.sample_rate_hz;
}

static void lyrics_view_format_time(uint64_t ms, char *buffer, size_t buffer_size)
{
    if (buffer == nullptr || buffer_size == 0U) {
        return;
    }
    const uint64_t seconds_total = ms / 1000ULL;
    const uint64_t minutes = seconds_total / 60ULL;
    const uint64_t seconds = seconds_total % 60ULL;
    snprintf(buffer, buffer_size, "%llu:%02llu",
        static_cast<unsigned long long>(minutes),
        static_cast<unsigned long long>(seconds));
}

static int32_t lyrics_view_progress_value_from_ms(uint64_t position_ms, uint64_t total_ms)
{
    if (total_ms == 0U) {
        return 0;
    }
    if (position_ms >= total_ms) {
        return LYRICS_PROGRESS_SCALE;
    }
    return static_cast<int32_t>(
        (position_ms * static_cast<uint64_t>(LYRICS_PROGRESS_SCALE)) / total_ms);
}

static uint64_t lyrics_view_progress_ms_from_value(int32_t value, uint64_t total_ms)
{
    if (total_ms == 0U || value <= 0) {
        return 0U;
    }
    if (value >= LYRICS_PROGRESS_SCALE) {
        return total_ms > 0U ? total_ms - 1U : 0U;
    }
    return (total_ms * static_cast<uint64_t>(value)) /
        static_cast<uint64_t>(LYRICS_PROGRESS_SCALE);
}

static bool lyrics_view_snapshot_can_scrub(const AudioStateSnapshot &snapshot)
{
    if (!snapshot.ready || !snapshot.seek_supported || snapshot.track_index == UINT32_MAX ||
        snapshot.track_index != player_state_get_index() || snapshot.sample_rate_hz == 0U ||
        snapshot.total_frames == 0U) {
        return false;
    }
    return snapshot.state == AudioPlaybackState::Playing ||
        snapshot.state == AudioPlaybackState::Paused ||
        snapshot.state == AudioPlaybackState::Seeking;
}

static void lyrics_view_overlay_progress_set_enabled(bool enabled)
{
    if (g_overlay_progress == nullptr) {
        return;
    }
    if (enabled) {
        lv_obj_remove_state(g_overlay_progress, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(g_overlay_progress, LV_STATE_DISABLED);
    }
}

static void lyrics_view_overlay_update_time(uint64_t position_ms, uint64_t total_ms)
{
    char current[24] = {};
    char total[24] = {};
    lyrics_view_format_time(position_ms, current, sizeof(current));
    lyrics_view_format_time(total_ms, total, sizeof(total));
    if (g_overlay_current_time != nullptr) {
        lv_label_set_text(g_overlay_current_time, current);
    }
    if (g_overlay_total_time != nullptr) {
        lv_label_set_text(g_overlay_total_time, total);
    }
}

static void lyrics_view_overlay_progress_sync(
    const AudioStateSnapshot &snapshot,
    uint64_t estimated_position_ms)
{
    if (g_overlay_progress == nullptr) {
        return;
    }
    const uint64_t total_ms = lyrics_view_total_ms(snapshot);
    const bool same_track = snapshot.track_index != UINT32_MAX &&
        snapshot.track_index == player_state_get_index();

    if (g_overlay_progress_dragging &&
        (!same_track || snapshot.track_index != g_overlay_progress_track ||
         snapshot.playback_revision != g_overlay_progress_playback_revision)) {
        lyrics_view_overlay_cancel_progress();
    }
    if (g_overlay_seek_pending) {
        const bool stale = !same_track || snapshot.track_index != g_overlay_progress_track ||
            snapshot.playback_revision != g_overlay_progress_playback_revision;
        const bool committed = snapshot.seek_revision != g_overlay_seek_base_revision;
        const bool failed = snapshot.state == AudioPlaybackState::Error;
        const bool expired = snapshot.state != AudioPlaybackState::Seeking &&
            lv_tick_elaps(g_overlay_seek_started_tick) > 10000U;
        if (stale || committed || failed || expired) {
            g_overlay_seek_pending = false;
        }
    }

    lyrics_view_overlay_progress_set_enabled(lyrics_view_snapshot_can_scrub(snapshot));
    if (g_overlay_progress_dragging || g_overlay_seek_pending) {
        lyrics_view_overlay_update_time(
            g_overlay_progress_preview_ms, g_overlay_progress_total_ms);
        return;
    }
    if (!same_track || total_ms == 0U) {
        lv_slider_set_value(g_overlay_progress, 0, LV_ANIM_OFF);
        lyrics_view_overlay_update_time(0U, total_ms);
        return;
    }
    lv_slider_set_value(
        g_overlay_progress,
        lyrics_view_progress_value_from_ms(estimated_position_ms, total_ms),
        LV_ANIM_OFF);
    lyrics_view_overlay_update_time(estimated_position_ms, total_ms);
}

// 蓝牙接收时控制栏也要显示手机进度：AVRCP 不支持拖动，进度条保持禁用，
// 只跟随播放位置。按整秒去重，避免每个 tick 重绘半透明控制层。
static void lyrics_view_overlay_time_set_if_changed(lv_obj_t *label, uint64_t ms)
{
    if (label == nullptr) {
        return;
    }
    char text[24] = {};
    lyrics_view_format_time(ms, text, sizeof(text));
    const char *current = lv_label_get_text(label);
    if (current == nullptr || strcmp(current, text) != 0) {
        lv_label_set_text(label, text);
    }
}

static void lyrics_view_overlay_progress_sync_phone(const BtAudioAvrcSnapshot &phone)
{
    if (g_overlay_progress == nullptr) {
        return;
    }
    lyrics_view_overlay_progress_set_enabled(false);
    static uint32_t last_phone_second = UINT32_MAX;
    const uint32_t phone_second = static_cast<uint32_t>(phone.position_ms / 1000U);
    if (phone_second == last_phone_second) {
        return;
    }
    last_phone_second = phone_second;
    lv_slider_set_value(g_overlay_progress,
        lyrics_view_progress_value_from_ms(phone.position_ms, phone.duration_ms),
        LV_ANIM_OFF);
    lyrics_view_overlay_time_set_if_changed(g_overlay_current_time, phone.position_ms);
    lyrics_view_overlay_time_set_if_changed(g_overlay_total_time, phone.duration_ms);
}

static void lyrics_view_overlay_progress_cb(lv_event_t *event)
{
    if (event == nullptr || g_overlay_progress == nullptr) {
        return;
    }
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        lyrics_view_overlay_show();
        AudioStateSnapshot snapshot = {};
        if (!audio_service_get_snapshot(&snapshot) || !lyrics_view_snapshot_can_scrub(snapshot)) {
            return;
        }
        const uint64_t total_ms = lyrics_view_total_ms(snapshot);
        if (total_ms == 0U) {
            return;
        }
        g_overlay_progress_dragging = true;
        g_overlay_seek_pending = false;
        g_overlay_progress_total_ms = total_ms;
        g_overlay_progress_track = snapshot.track_index;
        g_overlay_progress_playback_revision = snapshot.playback_revision;
        g_overlay_seek_base_revision = snapshot.seek_revision;
        g_overlay_progress_preview_ms = lyrics_view_progress_ms_from_value(
            lv_slider_get_value(g_overlay_progress), total_ms);
        lyrics_view_overlay_update_time(
            g_overlay_progress_preview_ms, g_overlay_progress_total_ms);
        return;
    }
    if (code == LV_EVENT_VALUE_CHANGED && g_overlay_progress_dragging) {
        g_overlay_progress_preview_ms = lyrics_view_progress_ms_from_value(
            lv_slider_get_value(g_overlay_progress), g_overlay_progress_total_ms);
        lyrics_view_overlay_update_time(
            g_overlay_progress_preview_ms, g_overlay_progress_total_ms);
        lyrics_view_overlay_arm_timeout();
        return;
    }
    if ((code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) &&
        gesture_router_vertical_adjust_is_engaged()) {
        if (g_overlay_progress_dragging) {
            lyrics_view_overlay_cancel_progress();
        }
        lyrics_view_overlay_arm_timeout();
        return;
    }
    if (code == LV_EVENT_PRESS_LOST && g_overlay_progress_dragging) {
        lyrics_view_overlay_cancel_progress();
        lyrics_view_overlay_arm_timeout();
        return;
    }
    if (code != LV_EVENT_RELEASED || !g_overlay_progress_dragging) {
        return;
    }

    AudioStateSnapshot snapshot = {};
    const bool ok = audio_service_get_snapshot(&snapshot) &&
        lyrics_view_snapshot_can_scrub(snapshot) &&
        snapshot.track_index == g_overlay_progress_track &&
        snapshot.playback_revision == g_overlay_progress_playback_revision;
    if (!ok) {
        lyrics_view_overlay_cancel_progress();
        lyrics_view_overlay_arm_timeout();
        return;
    }

    g_overlay_progress_preview_ms = lyrics_view_progress_ms_from_value(
        lv_slider_get_value(g_overlay_progress), g_overlay_progress_total_ms);
    g_overlay_progress_dragging = false;
    g_overlay_seek_base_revision = snapshot.seek_revision;
    g_overlay_seek_started_tick = lv_tick_get();
    if (player_control_seek_ms(g_overlay_progress_preview_ms)) {
        g_overlay_seek_pending = true;
    } else {
        lyrics_view_overlay_cancel_progress();
    }
    lyrics_view_overlay_arm_timeout();
}

static void lyrics_view_overlay_prev_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_CLICKED ||
        lyrics_view_click_suppressed()) {
        return;
    }
    lyrics_view_overlay_show();
    if (!player_control_previous()) {
        ESP_LOGW(TAG, "歌词Overlay：上一曲请求未能入队");
    }
}

static void lyrics_view_overlay_play_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_CLICKED ||
        lyrics_view_click_suppressed()) {
        return;
    }
    lyrics_view_overlay_show();
    if (!player_control_toggle_play_pause()) {
        ESP_LOGW(TAG, "歌词Overlay：播放/暂停请求未能入队");
    }
}

static void lyrics_view_overlay_next_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_CLICKED ||
        lyrics_view_click_suppressed()) {
        return;
    }
    lyrics_view_overlay_show();
    if (!player_control_next()) {
        ESP_LOGW(TAG, "歌词Overlay：下一曲请求未能入队");
    }
}

static void lyrics_view_overlay_mode_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_CLICKED ||
        !g_overlay_visible || lyrics_view_click_suppressed()) {
        return;
    }
    // 蓝牙接收：循环/随机由手机侧控制，AVRCP 无法读写，禁止在设备上切换。
    if (bt_audio_avrc_is_sink_mode()) {
        return;
    }

    const PlayerLoopMode previous_mode = player_control_get_loop_mode();
    const PlayerLoopMode mode = player_control_cycle_loop_mode();
    if (mode != previous_mode) {
        cassette_view_on_playback_mode_changed();
    }
    if (g_overlay_mode_button != nullptr) {
        lv_obj_invalidate(g_overlay_mode_button);
    }
    lyrics_view_overlay_arm_timeout();
    UI_PAGE_INTERACTION_LOGI("歌词Overlay播放模式：%s",
        player_transport_loop_mode_name(mode));
}

static void lyrics_view_overlay_volume_mode_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_CLICKED ||
        !g_overlay_visible || lyrics_view_click_suppressed()) {
        return;
    }

    const bool armed = !g_overlay_volume_adjust_armed;
    lyrics_view_set_volume_adjust_armed(armed);
    lyrics_view_overlay_arm_timeout();
    UI_PAGE_INTERACTION_LOGI("歌词Overlay音量手势：%s",
        armed ? "已进入纵向调节" : "已退出纵向调节");
}

static uint8_t lyrics_view_volume_preview_from_delta(uint8_t start_percent, int16_t delta_y)
{
    const int32_t delta_percent =
        (-static_cast<int32_t>(delta_y) * 100) / LYRICS_VOLUME_FULL_SCALE_PX;
    int32_t value = static_cast<int32_t>(start_percent) + delta_percent;
    if (value < 0) {
        value = 0;
    } else if (value > 100) {
        value = 100;
    }
    return static_cast<uint8_t>(value);
}

static bool lyrics_view_overlay_volume_gesture_update()
{
    if (!g_overlay_visible || !g_overlay_volume_adjust_armed) {
        return false;
    }
    UiVerticalAdjustSnapshot drag = {};
    if (!gesture_router_get_vertical_adjust(&drag)) {
        return false;
    }

    AudioStateSnapshot snapshot = {};
    if (!audio_service_get_snapshot(&snapshot)) {
        if (drag.released) {
            gesture_router_ack_vertical_adjust_release(drag.sequence);
        }
        return true;
    }

    if (!g_overlay_volume_dragging || g_overlay_volume_sequence != drag.sequence) {
        g_overlay_volume_dragging = true;
        g_overlay_volume_sequence = drag.sequence;
        g_overlay_volume_start = snapshot.volume_percent;
        g_overlay_volume_preview = snapshot.volume_percent;
        if (g_overlay_progress_dragging) {
            lyrics_view_overlay_cancel_progress();
        }
    }

    const uint8_t preview = lyrics_view_volume_preview_from_delta(
        g_overlay_volume_start, drag.delta_y);
    if (preview != g_overlay_volume_preview) {
        g_overlay_volume_preview = preview;
        if (g_overlay_volume != nullptr) {
            lv_label_set_text_fmt(g_overlay_volume, "%u%%", static_cast<unsigned>(preview));
        }
    }
    lyrics_view_overlay_arm_timeout();

    if (!drag.released) {
        return true;
    }

    g_overlay_volume_dragging = false;
    gesture_router_ack_vertical_adjust_release(drag.sequence);
    if (g_overlay_volume_preview != g_overlay_volume_start &&
        !player_control_set_volume(g_overlay_volume_preview)) {
        ESP_LOGW(TAG, "歌词Overlay：音量请求未能入队");
    }
    ESP_LOGI(TAG,
        "歌词Overlay纵向音量提交：start=%u%% delta_y=%dpx -> %u%%",
        static_cast<unsigned>(g_overlay_volume_start),
        static_cast<int>(drag.delta_y),
        static_cast<unsigned>(g_overlay_volume_preview));
    return true;
}

static LyricsLayout lyrics_view_build_layout(const LyricsWindowSnapshot &window)
{
    LyricsLayout layout = {};
    layout.h[0] = LYRICS_FAR_H;
    layout.h[1] = LYRICS_NEAR_H;
    layout.primary_h = LYRICS_CURRENT_SINGLE_H;
    layout.aux_slots = window.effective_mode == LyricsDisplayMode::All ? 2U :
        (window.effective_mode == LyricsDisplayMode::OriginalTranslation ||
         window.effective_mode == LyricsDisplayMode::OriginalRomanization) ? 1U : 0U;
    layout.h[2] = layout.primary_h + layout.aux_slots * kAuxLineHeight;
    layout.h[3] = LYRICS_NEAR_H;
    layout.h[4] = LYRICS_FAR_H;

    layout.y[2] = LYRICS_CENTER_Y - layout.h[2] / 2;
    layout.y[1] = layout.y[2] - LYRICS_SENTENCE_GAP - layout.h[1];
    layout.y[0] = layout.y[1] - LYRICS_FAR_GAP - layout.h[0];
    layout.y[3] = layout.y[2] + layout.h[2] + LYRICS_SENTENCE_GAP;
    layout.y[4] = layout.y[3] + layout.h[3] + LYRICS_FAR_GAP;
    return layout;
}

static void lyrics_view_apply_line_role(size_t slot, const LyricsLayout &layout, bool is_current)
{
    if (slot >= LYRICS_VIEW_WINDOW_LINES || g_lines[slot] == nullptr) {
        return;
    }
    lv_obj_t *line = g_lines[slot];
    // Combined view uses the outer two slots as vertical headroom.
    if (layout.aux_slots && (slot == 0U || slot == 4U))
        lv_obj_add_flag(line,LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(line,LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(line, LYRICS_LINE_W, slot == 2U ? layout.primary_h : layout.h[slot]);
    lv_obj_set_style_text_line_space(line, is_current ? LYRICS_CURRENT_LINE_SPACE : 0, 0);

    if (is_current) {
        lv_label_set_long_mode(line, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_color(line, lv_color_hex(LYRICS_COLOR_CURRENT_SUNG), 0);
        lv_obj_set_style_text_opa(line, LV_OPA_COVER, 0);
    } else {
        lv_label_set_long_mode(line, slot == 2U ? LV_LABEL_LONG_CLIP : LV_LABEL_LONG_DOT);
        // 槽位固定：0/1 是已唱过的两句，3/4 是即将到来的两句；2 是空档期的当前句。
        uint32_t color = LYRICS_COLOR_NEAR_NEXT;
        switch (slot) {
            case 0U: color = LYRICS_COLOR_FAR_PREV; break;
            case 1U: color = LYRICS_COLOR_NEAR_PREV; break;
            case 2U: color = LYRICS_COLOR_CURRENT_UNSUNG; break;
            case 3U: color = LYRICS_COLOR_NEAR_NEXT; break;
            default: color = LYRICS_COLOR_FAR_NEXT; break;
        }
        lv_obj_set_style_text_color(line, lv_color_hex(color), 0);
        lv_obj_set_style_text_opa(line, LV_OPA_COVER, 0);
    }
}

static void lyrics_view_set_positions(const int32_t y[LYRICS_VIEW_WINDOW_LINES])
{
    for (size_t i = 0U; i < LYRICS_VIEW_WINDOW_LINES; ++i) {
        if (g_lines[i] != nullptr) {
            lv_obj_set_pos(g_lines[i], LYRICS_LINE_X, y[i]);
        }
    }
    for (size_t i = 0U; i < 2U; ++i) {
        if (g_aux_lines[i])
            lv_obj_set_pos(g_aux_lines[i],LYRICS_LINE_X,
                y[2] + g_rest_layout.primary_h + static_cast<int32_t>(i)*kAuxLineHeight);
    }
}

static void lyrics_view_cancel_motion(bool snap_to_rest)
{
    if (snap_to_rest && g_have_layout) {
        lyrics_view_set_positions(g_rest_layout.y);
    }
    g_motion_active = false;
    if (g_motion_timer != nullptr) {
        lv_timer_pause(g_motion_timer);
    }
}

static void lyrics_view_clear_lines()
{
    lyrics_view_cancel_motion(false);
    g_have_layout = false;
    lyrics_marquee_clear(g_primary_marquee);
    for (size_t i = 0; i < 2; ++i) {
        lyrics_marquee_clear(g_aux_marquees[i]);
        if (g_aux_lines[i]) lv_obj_add_flag(g_aux_lines[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (size_t i = 0U; i < LYRICS_VIEW_WINDOW_LINES; ++i) {
        if (g_lines[i] != nullptr) {
            lv_label_set_text(g_lines[i], "");
            lv_label_set_long_mode(g_lines[i], i == 2U ? LV_LABEL_LONG_CLIP : LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_color(g_lines[i], lv_color_hex(0x6F7782), 0);
            lv_obj_set_style_text_opa(g_lines[i], LV_OPA_COVER, 0);
            lv_obj_set_style_text_line_space(g_lines[i], 0, 0);
        }
    }
}

static void lyrics_view_refresh_header(uint32_t track_index)
{
    if (track_index == g_last_title_track || g_title == nullptr || g_artist == nullptr) {
        return;
    }
    g_last_title_track = track_index;

    MediaTrackViewV2 view = {};
    if (!player_state_is_ready() || player_state_get_index() != track_index ||
        !player_state_get_track_view(&view)) {
        lv_label_set_text(g_title, "歌词");
        lv_label_set_text(g_artist, "");
        return;
    }
    lv_label_set_text(g_title, view.title != nullptr && view.title[0] != '\0' ? view.title : "歌词");
    lv_label_set_text(g_artist, view.artist != nullptr ? view.artist : "");
}

// 副轨槽位语义随模式变化：罗马音单独显示时第一行副轨是罗马音而不是翻译。
static void lyrics_view_apply_aux_colors(LyricsDisplayMode mode)
{
    const bool first_is_roman = mode == LyricsDisplayMode::OriginalRomanization ||
        mode == LyricsDisplayMode::Romanization;
    lyrics_marquee_set_colors(g_aux_marquees[0],
        first_is_roman ? LYRICS_COLOR_ROMANIZATION : LYRICS_COLOR_TRANSLATION,
        first_is_roman ? LYRICS_COLOR_ROMANIZATION_SUNG : LYRICS_COLOR_TRANSLATION_SUNG);
    lyrics_marquee_set_colors(g_aux_marquees[1],
        LYRICS_COLOR_ROMANIZATION, LYRICS_COLOR_ROMANIZATION_SUNG);
}

static void lyrics_view_apply_ready_window(const LyricsWindowSnapshot &window, bool animate_forward,
                                           const LyricsWindowExtras *extras = nullptr)
{
    if (g_status != nullptr) {
        lv_obj_add_flag(g_status, LV_OBJ_FLAG_HIDDEN);
    }

    const LyricsLayout old_layout = g_rest_layout;
    const bool had_old_layout = g_have_layout;
    const LyricsLayout new_layout = lyrics_view_build_layout(window);

    lyrics_view_cancel_motion(false);
    for (size_t i = 0U; i < LYRICS_VIEW_WINDOW_LINES; ++i) {
        if (g_lines[i] == nullptr) {
            continue;
        }
        const LyricsWindowLine &line = window.lines[i];
        if (i != 2U) lyrics_view_label_set_text_if_changed(g_lines[i], line.valid ? line.text : "");
        lyrics_view_apply_line_role(i, new_layout, line.current);
        if (window.unsynced) lv_obj_set_style_text_color(g_lines[i],lv_color_hex(0xD5DFE8),0);
    }

    for (size_t i = 0U; i < 2U; ++i) {
        if (!g_aux_lines[i]) continue;
        if (extras && i < extras->count && i < new_layout.aux_slots) {
            lv_obj_remove_flag(g_aux_lines[i],LV_OBJ_FLAG_HIDDEN);
        } else {
            lyrics_marquee_clear(g_aux_marquees[i]);
            lv_obj_add_flag(g_aux_lines[i],LV_OBJ_FLAG_HIDDEN);
        }
    }
    lyrics_view_apply_aux_colors(window.effective_mode);
    g_rest_layout = new_layout;
    g_have_layout = true;

    if (!animate_forward || !had_old_layout ||
        ui_touch_input_recent_activity(LYRICS_INTERACTION_YIELD_MS)) {
        // 用户正在操作时不启动 300ms 装饰动画，直接落到正确歌词位置。
        lyrics_view_set_positions(new_layout.y);
        return;
    }

    // 新窗口比旧窗口前进一行：new[-2..+2] 对应 old[-1..+3]。
    // 因此从旧窗口中“同一句歌词原来的位置”起步，再在 300ms 内滑到新位置。
    g_motion_from_y[0] = old_layout.y[1];
    g_motion_from_y[1] = old_layout.y[2];
    g_motion_from_y[2] = old_layout.y[3];
    g_motion_from_y[3] = old_layout.y[4];
    const int32_t bottom_step = old_layout.y[4] - old_layout.y[3];
    g_motion_from_y[4] = old_layout.y[4] + (bottom_step > 0 ? bottom_step : 44);
    for (size_t i = 0U; i < LYRICS_VIEW_WINDOW_LINES; ++i) {
        g_motion_to_y[i] = new_layout.y[i];
    }

    lyrics_view_set_positions(g_motion_from_y);
    g_motion_active = true;
    g_motion_start_us = esp_timer_get_time();
    if (g_motion_timer != nullptr) {
        lv_timer_reset(g_motion_timer);
        lv_timer_resume(g_motion_timer);
    }
}

static void lyrics_view_apply_window_state(
    const LyricsWindowSnapshot &window,
    bool animate_forward,
    const LyricsWindowExtras *extras)
{
    if (g_status == nullptr) {
        return;
    }

    if (window.state == LyricsLoadState::Ready) {
        lyrics_view_apply_ready_window(window, animate_forward, extras);
        return;
    }

    lyrics_view_clear_lines();
    switch (window.state) {
        case LyricsLoadState::Loading:
            lv_label_set_text(g_status, "正在加载歌词…");
            break;
        case LyricsLoadState::NoLyrics:
            lv_label_set_text(g_status, "暂无同步歌词");
            break;
        case LyricsLoadState::Unsupported:
            lv_label_set_text(g_status, "歌词编码暂不支持\n支持 UTF-8 / UTF-16(BOM) / GBK");
            break;
        case LyricsLoadState::Failed:
            lv_label_set_text(g_status, "歌词读取失败");
            break;
        default:
            lv_label_set_text(g_status, "暂无歌词");
            break;
    }
    lv_obj_remove_flag(g_status, LV_OBJ_FLAG_HIDDEN);
}

static bool g_requested_is_nas = false;
static uint32_t g_requested_generation = 0U;

// 蓝牙接收时手机用「车载歌词」把当前歌词行写进 AVRCP title。
// 歌词页此时不读本地 LRC，只把 title 作为单行歌词居中显示。
// 画面只在文字真正变化时更新：手机周期性重报 metadata 会让 revision 反复 +1，
// 但内容不变时不应重绘，否则整页看起来一直在闪。
static bool g_phone_lyrics_applied = false;
static char g_phone_lyric_text[LYRICS_VIEW_TEXT_BYTES] = {};
static char g_phone_artist_text[96] = {};
static char g_phone_album_text[96] = {};

// 每换一句歌词 AVRCP 都会重新上报 title，metadata_revision 随之变化。
// 标题/歌手文字其实没变，重复 lv_label_set_text 会让整块标签重绘，表现为闪烁。
static void lyrics_view_label_set_text_if_changed(lv_obj_t *label, const char *text)
{
    if (label == nullptr) {
        return;
    }
    const char *safe = text != nullptr ? text : "";
    const char *current = lv_label_get_text(label);
    if (current == nullptr || strcmp(current, safe) != 0) {
        lv_label_set_text(label, safe);
    }
}

static void lyrics_view_apply_phone_snapshot(const BtAudioAvrcSnapshot &phone)
{
    const bool same_title = strcmp(g_phone_lyric_text, phone.title) == 0;
    const bool same_artist = strcmp(g_phone_artist_text, phone.artist) == 0;
    const bool same_album = strcmp(g_phone_album_text, phone.album) == 0;
    if (g_phone_lyrics_applied && same_title && same_artist && same_album) {
        return;
    }
    g_phone_lyrics_applied = true;

    if (!same_artist) {
        snprintf(g_phone_artist_text, sizeof(g_phone_artist_text), "%s", phone.artist);
        lyrics_view_label_set_text_if_changed(
            g_title, phone.artist[0] != '\0' ? phone.artist : "蓝牙接收");
    }
    if (!same_album) {
        snprintf(g_phone_album_text, sizeof(g_phone_album_text), "%s", phone.album);
        lyrics_view_label_set_text_if_changed(
            g_artist, phone.album[0] != '\0' ? phone.album : "手机蓝牙音频");
    }
    if (same_title) {
        return;
    }
    snprintf(g_phone_lyric_text, sizeof(g_phone_lyric_text), "%s", phone.title);

    if (phone.title[0] == '\0') {
        lyrics_view_clear_lines();
        if (g_status != nullptr) {
            lv_label_set_text(g_status, "等待手机歌词");
            lv_obj_remove_flag(g_status, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    LyricsWindowSnapshot window = {};
    window.state = LyricsLoadState::Ready;
    window.track_index = UINT32_MAX;
    snprintf(window.lines[2].text, sizeof(window.lines[2].text), "%s", phone.title);
    window.lines[2].valid = true;
    window.lines[2].current = true;
    lyrics_view_apply_ready_window(window, false);
    lyrics_marquee_static(g_primary_marquee, window.lines[2].text);
}

static void lyrics_view_request_if_needed(uint32_t track_index)
{
    const bool is_nas = player_state_get_source() == PlayerMediaSource::Nas;
    const uint32_t generation = is_nas
        ? nas_library_source_generation() : media_catalog_v2_generation();
    if (!lyrics_service_is_ready() || track_index == UINT32_MAX ||
        (track_index == g_requested_track && is_nas == g_requested_is_nas &&
         generation == g_requested_generation)) return;
    lyrics_view_language_sync(nullptr);
    g_manual_page=0U;
    g_last_document_revision = 0U;
    g_last_current_line = UINT32_MAX;
    g_last_time_second = UINT32_MAX;
    g_last_playback_revision = 0U;
    g_last_seek_revision = 0U;
    g_clock_track = UINT32_MAX;
    g_clock_observed_position_ms = UINT64_MAX;
    lyrics_view_cancel_motion(false);
    if (lyrics_service_request_track(track_index)) {
        g_requested_track = track_index;
        g_requested_is_nas = is_nas;
        g_requested_generation = generation;
    }
}

static void lyrics_view_motion_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    // 屏幕动作菜单位于歌词页上方时，底层缓动保持最后一帧。
    if (screen_action_menu_is_open()) {
        return;
    }
    if (!g_visible || !g_motion_active || !g_have_layout) {
        if (g_motion_timer != nullptr) {
            lv_timer_pause(g_motion_timer);
        }
        return;
    }

    if (ui_touch_input_recent_activity(LYRICS_INTERACTION_YIELD_MS)) {
        // 点击/拖动/切页优先于歌词缓动；当前动画直接收束到目标位置。
        lyrics_view_cancel_motion(true);
        return;
    }

    const int64_t elapsed_us = esp_timer_get_time() - g_motion_start_us;
    uint32_t elapsed_ms = elapsed_us > 0 ? static_cast<uint32_t>(elapsed_us / 1000LL) : 0U;
    if (elapsed_ms >= LYRICS_TRANSITION_MS) {
        lyrics_view_set_positions(g_motion_to_y);
        g_motion_active = false;
        lv_timer_pause(g_motion_timer);
        return;
    }

    // smoothstep: t*t*(3-2*t)，只做整数运算，避免歌词动画引入浮点热路径。
    const int32_t t = static_cast<int32_t>((elapsed_ms * 1024U) / LYRICS_TRANSITION_MS);
    const int64_t t64 = t;
    const int32_t ease = static_cast<int32_t>(
        (t64 * t64 * (3072LL - 2LL * t64)) / (1024LL * 1024LL));
    int32_t y[LYRICS_VIEW_WINDOW_LINES] = {};
    for (size_t i = 0U; i < LYRICS_VIEW_WINDOW_LINES; ++i) {
        const int32_t delta = g_motion_to_y[i] - g_motion_from_y[i];
        y[i] = g_motion_from_y[i] + (delta * ease) / 1024;
    }
    lyrics_view_set_positions(y);
}

static void lyrics_view_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!g_visible || g_root == nullptr) {
        return;
    }
    // 全局屏幕动作菜单显示时，歌词页整层保持最后一帧。
    if (screen_action_menu_is_open()) {
        return;
    }

    // 蓝牙接收：手机不提供 LRC，歌词行来自 AVRCP title（车载歌词）。
    // 这里不读本地歌词服务，避免继续显示上一首本地歌曲的歌词。
    static bool overlay_mode_gray_painted = false;
    if (bt_audio_avrc_is_sink_mode()) {
        lyrics_view_language_sync(nullptr);
        if (!overlay_mode_gray_painted) {
            // 切入蓝牙接收时把循环模式按钮重绘为置灰态。
            overlay_mode_gray_painted = true;
            if (g_overlay_mode_button != nullptr) {
                lv_obj_invalidate(g_overlay_mode_button);
            }
        }
        BtAudioAvrcSnapshot phone = {};
        if (bt_audio_avrc_get_snapshot(&phone)) {
            lyrics_view_apply_phone_snapshot(phone);
            if (g_time != nullptr) {
                char current[24] = {};
                char total[24] = {};
                char line[56] = {};
                lyrics_view_format_time(phone.position_ms, current, sizeof(current));
                lyrics_view_format_time(phone.duration_ms, total, sizeof(total));
                snprintf(line, sizeof(line), "%s / %s", current, total);
                lyrics_view_label_set_text_if_changed(g_time, line);
            }
            if (g_overlay_visible) {
                lyrics_view_overlay_progress_sync_phone(phone);
                if (g_overlay_play_symbol != nullptr) {
                    lv_label_set_text(g_overlay_play_symbol,
                        phone.playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
                }
            }
        }
        return;
    }

    // 离开蓝牙接收后清空手机歌词身份，避免下次进入时复用旧画面。
    overlay_mode_gray_painted = false;
    g_phone_lyrics_applied = false;
    g_phone_lyric_text[0] = '\0';
    g_phone_artist_text[0] = '\0';
    g_phone_album_text[0] = '\0';

    if (!lyrics_service_is_ready()) {
        lyrics_view_language_sync(nullptr);
        if (g_status != nullptr) {
            lyrics_view_clear_lines();
            lv_label_set_text(g_status, "歌词服务不可用");
            lv_obj_remove_flag(g_status, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    const uint32_t track_index = lyrics_view_current_track();
    if (track_index == UINT32_MAX) {
        lyrics_view_language_sync(nullptr);
        return;
    }
    lyrics_view_refresh_header(track_index);
    lyrics_view_request_if_needed(track_index);

    AudioStateSnapshot audio = {};
    const bool audio_ok = audio_service_get_snapshot(&audio);
    const uint64_t position_ms = audio_ok && audio.track_index == track_index
        ? lyrics_view_estimated_position_ms(audio)
        : 0U;

    if (audio_ok && audio.track_index == track_index && g_overlay_visible) {
        if (g_overlay_play_symbol != nullptr) {
            lv_label_set_text(
                g_overlay_play_symbol,
                audio.state == AudioPlaybackState::Playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        }
        if (g_overlay_volume != nullptr && !g_overlay_volume_dragging) {
            lv_label_set_text_fmt(
                g_overlay_volume, "%u%%", static_cast<unsigned>(audio.volume_percent));
        }
        lyrics_view_overlay_progress_sync(audio, position_ms);
        // 控制栏只是半透明叠层：歌词继续跟随播放推进，不再冻结。
    }

    LyricsWindowSnapshot window = {};
    LyricsWindowExtras extras = {};
    if (!lyrics_service_get_window(track_index, position_ms, &window, LYRICS_USE_DISPLAY_MODE, &extras,g_manual_page)) {
        lyrics_view_language_sync(nullptr);
        return;
    }
    lyrics_view_language_sync(&window);

    const bool document_changed = window.revision != g_last_document_revision;
    const bool line_changed = window.current_line_index != g_last_current_line;
    // Subtitle gaps all use UINT32_MAX. A seek between two gaps still changes
    // the surrounding preview rows even though there is no active lyric.
    const bool gap_seek = window.state == LyricsLoadState::Ready &&
        window.current_line_index == UINT32_MAX && audio_ok &&
        audio.track_index == track_index && audio.seek_revision != g_last_seek_revision;
    if (document_changed || line_changed || gap_seek) {
        bool animate_forward = false;
        if (!document_changed && !window.unsynced &&
            g_last_current_line != UINT32_MAX &&
            window.current_line_index == g_last_current_line + 1U &&
            audio_ok && audio.track_index == track_index &&
            audio.state == AudioPlaybackState::Playing &&
            audio.playback_revision == g_last_playback_revision &&
            audio.seek_revision == g_last_seek_revision) {
            animate_forward = true;
        }

        g_last_document_revision = window.revision;
        g_last_current_line = window.current_line_index;
        lyrics_view_apply_window_state(window, animate_forward, &extras);
    }

    if (window.state == LyricsLoadState::Ready) {
        const uint64_t total = audio_ok && audio.track_index == track_index ? lyrics_view_total_ms(audio) : 0U;
        lyrics_marquee_set(g_primary_marquee, window.lines[2], position_ms, total);
        for (size_t i = 0; i < 2; ++i) {
            if (i < extras.count) lyrics_marquee_set(g_aux_marquees[i],extras.lines[i],position_ms,total);
            else lyrics_marquee_clear(g_aux_marquees[i]);
        }
    }

    if (audio_ok && audio.track_index == track_index) {
        g_last_playback_revision = audio.playback_revision;
        g_last_seek_revision = audio.seek_revision;
    }

    if (g_time != nullptr && audio_ok && audio.track_index == track_index) {
        const uint32_t second = static_cast<uint32_t>(position_ms / 1000ULL);
        if (second != g_last_time_second) {
            g_last_time_second = second;
            char current[24] = {};
            char total[24] = {};
            lyrics_view_format_time(position_ms, current, sizeof(current));
            lyrics_view_format_time(lyrics_view_total_ms(audio), total, sizeof(total));
            lv_label_set_text_fmt(g_time, "%s / %s", current, total);
        }
    }
}

} // namespace

// 平滑播放位置：锚点 + 已流逝微秒插值。频谱页与磁带页也要用同一份时钟，
// 因此本函数拥有外部链接（声明在 lyrics_view.h），内部逻辑与页面自身使用完全一致。
uint64_t lyrics_view_estimated_position_ms(const AudioStateSnapshot &audio)
{
    const int64_t now_us = esp_timer_get_time();
    const bool anchor_changed =
        g_clock_track != audio.track_index ||
        g_clock_playback_revision != audio.playback_revision ||
        g_clock_seek_revision != audio.seek_revision ||
        g_clock_state != audio.state ||
        g_clock_observed_position_ms != audio.position_ms;

    if (anchor_changed) {
        g_clock_track = audio.track_index;
        g_clock_playback_revision = audio.playback_revision;
        g_clock_seek_revision = audio.seek_revision;
        g_clock_state = audio.state;
        g_clock_observed_position_ms = audio.position_ms;
        g_clock_anchor_position_ms = audio.position_ms;
        g_clock_anchor_us = now_us;
    }

    uint64_t position = g_clock_anchor_position_ms;
    if (audio.state == AudioPlaybackState::Playing && now_us > g_clock_anchor_us) {
        position += static_cast<uint64_t>((now_us - g_clock_anchor_us) / 1000LL);
    }
    const uint64_t total = lyrics_view_total_ms(audio);
    if (total > 0U && position > total) {
        position = total;
    }
    return position;
}

void lyrics_view_create(lv_obj_t *screen)
{
    if (screen == nullptr || g_root != nullptr) {
        return;
    }

    g_root = lv_obj_create(screen);
    ui_common_lock_object(g_root);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_set_size(g_root, FAKEPOD_LCD_WIDTH, FAKEPOD_LCD_HEIGHT);
    lv_obj_set_style_radius(g_root, 0, 0);
    lv_obj_set_style_bg_color(g_root, lv_color_hex(0x07090D), 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_root, 0, 0);
    lv_obj_set_style_shadow_width(g_root, 0, 0);
    lv_obj_set_style_pad_all(g_root, 0, 0);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_root, lyrics_view_root_tap_cb, LV_EVENT_CLICKED, nullptr);

    g_title = lyrics_view_create_label(g_root, "歌词", lv_color_hex(0xFFFFFF), 390, 34);
    lv_obj_align(g_title, LV_ALIGN_TOP_MID, 0, 20);

    g_artist = lyrics_view_create_label(g_root, "", lv_color_hex(0x8E97A3), 390, 30);
    lv_obj_align(g_artist, LV_ALIGN_TOP_MID, 0, 54);

    for (size_t i = 0U; i < LYRICS_VIEW_WINDOW_LINES; ++i) {
        g_lines[i] = lyrics_view_create_label(g_root, "", lv_color_hex(0x6F7782), LYRICS_LINE_W, LYRICS_NEAR_H);
        lv_obj_set_pos(g_lines[i], LYRICS_LINE_X, 112 + static_cast<int32_t>(i) * 48);
    }

    lyrics_marquee_bind(g_primary_marquee,g_lines[2],LYRICS_COLOR_CURRENT_UNSUNG,LYRICS_COLOR_CURRENT_SUNG);
    for (size_t i = 0U; i < 2U; ++i) {
        g_aux_lines[i] = lyrics_view_create_label(g_root,"",lv_color_hex(LYRICS_COLOR_TRANSLATION),LYRICS_LINE_W,kAuxLineHeight);
        lyrics_marquee_bind(g_aux_marquees[i],g_aux_lines[i],
            LYRICS_COLOR_TRANSLATION,LYRICS_COLOR_TRANSLATION_SUNG);
        if (g_aux_lines[i]) lv_obj_add_flag(g_aux_lines[i],LV_OBJ_FLAG_HIDDEN);
    }
    g_language_button = lv_button_create(g_root);
    if (g_language_button) {
        ui_common_lock_object(g_language_button);
        // 歌词切换移到左下角，并放大视觉与触摸区域，方便单手点按。
        lv_obj_set_size(g_language_button,176,46);
        lv_obj_align(g_language_button,LV_ALIGN_BOTTOM_LEFT,18,-10);
        lv_obj_set_ext_click_area(g_language_button,8);
        lv_obj_set_style_radius(g_language_button,23,0);
        lv_obj_set_style_bg_color(g_language_button,lv_color_hex(0x202C38),0);
        lv_obj_set_style_bg_opa(g_language_button,LV_OPA_COVER,0);
        lv_obj_set_style_shadow_width(g_language_button,0,0);
        lv_obj_set_style_pad_all(g_language_button,0,0);
        // 不可切换时就地显示灰色按钮，不做隐藏也不展开列表。
        lv_obj_set_style_bg_color(g_language_button,lv_color_hex(0x1A2129),LV_STATE_DISABLED);
        g_language_label = lv_label_create(g_language_button);
        lv_obj_add_state(g_language_button,LV_STATE_DISABLED);
        if (g_language_label) {
            ui_common_lock_object(g_language_label);
            lv_obj_set_style_text_font(g_language_label,font_manager_get_ui_font(),0);
            lv_obj_set_style_text_color(g_language_label,lv_color_hex(0x646D78),0);
            lv_label_set_text(g_language_label,"原文");
            lv_obj_center(g_language_label);
            lv_obj_add_event_cb(g_language_button,lyrics_view_control_capture_cb,LV_EVENT_ALL,nullptr);
            lv_obj_add_event_cb(g_language_button,lyrics_view_language_button_cb,LV_EVENT_CLICKED,nullptr);
        } else {
            lv_obj_add_flag(g_language_button,LV_OBJ_FLAG_HIDDEN);
        }
    }

    g_status = lyrics_view_create_label(g_root, "正在加载歌词…", lv_color_hex(0xAEB5BF), 380, 74);
    lv_label_set_long_mode(g_status, LV_LABEL_LONG_WRAP);
    lv_obj_align(g_status, LV_ALIGN_CENTER, 0, 22);

    // 右下角常驻显示“已播放 / 总时长”，与左下角的歌词切换同一行。
    g_time = lyrics_view_create_label(g_root, "0:00 / 0:00", lv_color_hex(0x737C88), 200, 30);
    lv_obj_set_style_text_align(g_time, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(g_time, LV_ALIGN_BOTTOM_RIGHT, -18, -18);

    // P1.4.3：歌词专用底部轻量 Overlay。只覆盖底部，不压暗整页歌词。
    g_control_overlay = lv_obj_create(g_root);
    ui_common_lock_object(g_control_overlay);
    lv_obj_set_pos(g_control_overlay, 0, LYRICS_OVERLAY_Y);
    lv_obj_set_size(g_control_overlay, FAKEPOD_LCD_WIDTH, LYRICS_OVERLAY_H);
    lv_obj_set_style_radius(g_control_overlay, 18, 0);
    lv_obj_set_style_bg_color(g_control_overlay, lv_color_hex(0x080B10), 0);
    lv_obj_set_style_bg_opa(g_control_overlay, 218, 0);
    lv_obj_set_style_border_width(g_control_overlay, 0, 0);
    lv_obj_set_style_shadow_width(g_control_overlay, 0, 0);
    lv_obj_set_style_pad_all(g_control_overlay, 0, 0);
    lv_obj_remove_flag(g_control_overlay, LV_OBJ_FLAG_SCROLLABLE);

    g_overlay_progress = lv_slider_create(g_control_overlay);
    ui_common_lock_object(g_overlay_progress);
    lv_obj_set_size(g_overlay_progress, 330, 8);
    lv_obj_align(g_overlay_progress, LV_ALIGN_TOP_MID, 0, 14);
    lv_slider_set_range(g_overlay_progress, 0, LYRICS_PROGRESS_SCALE);
    lv_slider_set_value(g_overlay_progress, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(g_overlay_progress, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(g_overlay_progress, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(g_overlay_progress, 45, LV_PART_MAIN);
    lv_obj_set_style_radius(g_overlay_progress, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(g_overlay_progress, lv_color_hex(LYRICS_ACCENT_RGB), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(g_overlay_progress, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_width(g_overlay_progress, 16, LV_PART_KNOB);
    lv_obj_set_style_height(g_overlay_progress, 16, LV_PART_KNOB);
    lv_obj_set_style_radius(g_overlay_progress, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_color(g_overlay_progress, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(g_overlay_progress, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_add_event_cb(g_overlay_progress, lyrics_view_control_capture_cb, LV_EVENT_ALL, nullptr);
    lv_obj_add_event_cb(g_overlay_progress, lyrics_view_overlay_progress_cb, LV_EVENT_ALL, nullptr);

    g_overlay_current_time = lyrics_view_create_label(
        g_control_overlay, "0:00", lv_color_hex(0xC8CED7), 100, 24);
    lv_obj_set_style_text_align(g_overlay_current_time, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_pos(g_overlay_current_time, 65, 28);

    // R.12：时间行中间只保留音量百分比；底部统一成五按钮一行：
    // 模式 / 上一曲 / 播放 / 下一曲 / 音量。两侧 58px 大按钮同时扩大视觉和触摸区域。
    g_overlay_volume = lyrics_view_create_label(
        g_control_overlay, "80%", lv_color_hex(LYRICS_ACCENT_RGB), 100, 24);
    lv_obj_set_style_text_align(g_overlay_volume, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_overlay_volume, LV_ALIGN_TOP_MID, 0, 28);

    g_overlay_total_time = lyrics_view_create_label(
        g_control_overlay, "0:00", lv_color_hex(0xC8CED7), 100, 24);
    lv_obj_set_style_text_align(g_overlay_total_time, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(g_overlay_total_time, 295, 28);

    g_overlay_mode_button = lyrics_view_create_draw_button(
        g_control_overlay, 58, lyrics_view_mode_icon_draw_cb);
    lv_obj_align(g_overlay_mode_button, LV_ALIGN_BOTTOM_MID, -164, -9);
    lv_obj_add_event_cb(
        g_overlay_mode_button, lyrics_view_overlay_mode_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *prev = lyrics_view_create_symbol_button(g_control_overlay, 52, LV_SYMBOL_PREV);
    lv_obj_align(prev, LV_ALIGN_BOTTOM_MID, -82, -12);
    lv_obj_add_event_cb(prev, lyrics_view_overlay_prev_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *play = lyrics_view_create_symbol_button(g_control_overlay, 62, LV_SYMBOL_PLAY);
    lv_obj_align(play, LV_ALIGN_BOTTOM_MID, 0, -7);
    lv_obj_set_style_bg_opa(play, 225, 0);
    g_overlay_play_symbol = lv_obj_get_child(play, 0);
    if (g_overlay_play_symbol != nullptr) {
        lv_obj_set_style_text_color(g_overlay_play_symbol, lv_color_hex(0x111111), 0);
    }
    lv_obj_add_event_cb(play, lyrics_view_overlay_play_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *next = lyrics_view_create_symbol_button(g_control_overlay, 52, LV_SYMBOL_NEXT);
    lv_obj_align(next, LV_ALIGN_BOTTOM_MID, 82, -12);
    lv_obj_add_event_cb(next, lyrics_view_overlay_next_cb, LV_EVENT_CLICKED, nullptr);

    g_overlay_volume_button = lyrics_view_create_draw_button(
        g_control_overlay, 58, lyrics_view_volume_icon_draw_cb);
    lv_obj_align(g_overlay_volume_button, LV_ALIGN_BOTTOM_MID, 164, -9);
    lv_obj_add_event_cb(
        g_overlay_volume_button, lyrics_view_overlay_volume_mode_cb, LV_EVENT_CLICKED, nullptr);

    lv_obj_add_flag(g_control_overlay, LV_OBJ_FLAG_HIDDEN);

    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    g_poll_timer = lv_timer_create(lyrics_view_timer_cb, LYRICS_POLL_MS, nullptr);
    if (g_poll_timer != nullptr) {
        // 页面初始隐藏；不要每120ms醒来只做一次 visible 判断。
        lv_timer_pause(g_poll_timer);
    }
    g_motion_timer = lv_timer_create(lyrics_view_motion_timer_cb, LYRICS_MOTION_MS, nullptr);
    if (g_motion_timer != nullptr) {
        lv_timer_pause(g_motion_timer);
    }
    g_overlay_timer = lv_timer_create(
        lyrics_view_overlay_timeout_cb, LYRICS_OVERLAY_TIMEOUT_MS, nullptr);
    if (g_overlay_timer != nullptr) {
        lv_timer_pause(g_overlay_timer);
    }
    UI_PAGE_BOOT_LOGI(
        "歌词页：Overlay五按钮，纯Tap阈值=%dpx",
        static_cast<int>(LYRICS_OVERLAY_TAP_MAX_MOVE_PX));
}

void lyrics_view_open()
{
    if (g_root == nullptr) {
        return;
    }
    g_visible = true;
    if (g_poll_timer != nullptr) {
        lv_timer_reset(g_poll_timer);
        lv_timer_resume(g_poll_timer);
    }
    g_requested_track = UINT32_MAX;
    g_last_title_track = UINT32_MAX;
    g_last_document_revision = 0U;
    g_last_current_line = UINT32_MAX;
    g_last_time_second = UINT32_MAX;
    g_last_playback_revision = 0U;
    g_last_seek_revision = 0U;
    g_clock_track = UINT32_MAX;
    g_clock_observed_position_ms = UINT64_MAX;
    g_overlay_visible = false;
    g_overlay_volume_dragging = false;
    g_overlay_volume_adjust_armed = false;
    lyrics_view_overlay_cancel_progress();
    gesture_router_set_vertical_adjust_enabled(false);
    if (g_overlay_volume_button != nullptr) {
        lv_obj_set_style_bg_opa(g_overlay_volume_button, 38, 0);
        lv_obj_invalidate(g_overlay_volume_button);
    }
    if (g_overlay_mode_button != nullptr) {
        lv_obj_invalidate(g_overlay_mode_button);
    }
    if (g_control_overlay != nullptr) {
        lv_obj_add_flag(g_control_overlay, LV_OBJ_FLAG_HIDDEN);
    }
    if (g_overlay_timer != nullptr) {
        lv_timer_pause(g_overlay_timer);
    }
    lyrics_view_language_sync(nullptr);
    lyrics_view_clear_lines();
    if (g_status != nullptr) {
        lv_label_set_text(g_status, "正在加载歌词…");
        lv_obj_remove_flag(g_status, LV_OBJ_FLAG_HIDDEN);
    }
    if (g_time != nullptr) {
        lv_label_set_text(g_time, "0:00 / 0:00");
    }
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_root);
    screen_lock_simple_raise();
    if (bt_audio_avrc_is_sink_mode()) {
        // 蓝牙接收没有本地 Track：不请求本地 LRC，直接按手机 title 刷新一次。
        g_phone_lyrics_applied = false;
        g_phone_lyric_text[0] = '\0';
        g_phone_artist_text[0] = '\0';
        g_phone_album_text[0] = '\0';
        lyrics_view_timer_cb(nullptr);
        UI_PAGE_INTERACTION_LOGI("打开歌词页：蓝牙接收（车载歌词）");
        return;
    }
    const uint32_t track = lyrics_view_current_track();
    lyrics_view_refresh_header(track);
    lyrics_view_request_if_needed(track);
    UI_PAGE_INTERACTION_LOGI("打开歌词页：track=%lu", static_cast<unsigned long>(track));
}

void lyrics_view_close()
{
    if (g_root == nullptr || !g_visible) {
        return;
    }
    g_visible = false;
    if (g_poll_timer != nullptr) {
        lv_timer_pause(g_poll_timer);
    }
    lyrics_view_language_menu_close();
    lyrics_view_overlay_hide();
    gesture_router_set_vertical_adjust_enabled(false);
    lyrics_view_cancel_motion(false);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    UI_PAGE_INTERACTION_LOGI("关闭歌词页，返回主页");
}

void lyrics_view_suspend_for_app_switch()
{
    if (g_root == nullptr || !g_visible) return;

    // PreserveBackground 只冻结呈现；歌词文档、当前行和请求身份全部保留。
    lyrics_view_language_menu_close();
    g_visible = false;
    if (g_poll_timer != nullptr) lv_timer_pause(g_poll_timer);
    if (g_motion_timer != nullptr) lv_timer_pause(g_motion_timer);
    if (g_overlay_timer != nullptr) lv_timer_pause(g_overlay_timer);
    gesture_router_set_vertical_adjust_enabled(false);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    UI_PAGE_INTERACTION_LOGI("歌词页因APP切换挂起：保留已解析歌词与当前行");
}

void lyrics_view_resume_after_app_switch()
{
    if (g_root == nullptr || g_visible) return;

    g_visible = true;
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_root);
    screen_lock_simple_raise();

    // 先按当前播放位置同步一次；若后台期间切歌，既有 request_if_needed 会只请求新曲。
    lyrics_view_timer_cb(nullptr);
    if (g_poll_timer != nullptr) {
        lv_timer_reset(g_poll_timer);
        lv_timer_resume(g_poll_timer);
    }
    if (g_motion_active && g_motion_timer != nullptr) {
        lv_timer_resume(g_motion_timer);
    }
    if (g_overlay_visible && g_overlay_timer != nullptr) {
        lv_timer_reset(g_overlay_timer);
        lv_timer_resume(g_overlay_timer);
    }
    UI_PAGE_INTERACTION_LOGI("歌词页恢复：复用已解析歌词并同步当前播放位置");
}

bool lyrics_view_is_visible()
{
    return g_visible;
}

bool lyrics_view_overlay_is_visible()
{
    return g_visible && g_overlay_visible;
}

bool lyrics_view_process_overlay_interaction()
{
    if (!g_visible || !g_overlay_visible) {
        return false;
    }
    return lyrics_view_overlay_volume_gesture_update();
}


bool lyrics_view_motion_is_active()
{
    return g_visible && g_motion_active;
}

