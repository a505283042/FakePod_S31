#include "clock_app.h"

#include <stdint.h>
#include <stdio.h>

#include "app_launcher_overlay.h"
#include "app_manager.h"
#include "clock_service.h"
#include "esp_log.h"
#include "font/font_manager.h"
#include "gesture/gesture_router.h"
#include "lvgl.h"
#include "ui_common.h"
#include "wifi_service.h"

namespace {

static const char *TAG = "时钟";
static constexpr int16_t kTapMovePx = 12;
static constexpr uint32_t kBackgroundRgb = 0x080D16;
static constexpr uint32_t kTextRgb = 0xEDF3FF;
static constexpr uint32_t kSecondaryTextRgb = 0x93A8C7;
static constexpr uint32_t kButtonRgb = 0x152238;

static constexpr uint8_t kManualYear = 0U;
static constexpr uint8_t kManualMonth = 1U;
static constexpr uint8_t kManualDay = 2U;
static constexpr uint8_t kManualHour = 3U;
static constexpr uint8_t kManualMinute = 4U;
static constexpr uint8_t kManualSecond = 5U;

enum class ClockPage : uint8_t {
    Home = 0,
    Manual,
    Wake,
    Network,
};

static lv_obj_t *g_root = nullptr;
static lv_obj_t *g_header_back = nullptr;
static lv_obj_t *g_header_title = nullptr;
static lv_obj_t *g_content = nullptr;
static lv_timer_t *g_gesture_timer = nullptr;
static lv_timer_t *g_refresh_timer = nullptr;
static ClockPage g_page = ClockPage::Home;

static lv_obj_t *g_time_label = nullptr;
static lv_obj_t *g_date_label = nullptr;
static lv_obj_t *g_weekday_label = nullptr;
static lv_obj_t *g_wake_preview_label = nullptr;

static lv_obj_t *g_manual_rollers[6] = {};
static lv_obj_t *g_wake_time_rollers[3] = {};
static lv_obj_t *g_wake_mode_buttons[4] = {};
static lv_obj_t *g_weekday_buttons[7] = {};
static ClockWakeSettings g_wake_edit = {};

static lv_obj_t *g_wifi_label = nullptr;
static lv_obj_t *g_ntp_state_label = nullptr;
static lv_obj_t *g_ntp_textarea = nullptr;
static lv_obj_t *g_ntp_keyboard = nullptr;
static ClockNtpState g_ntp_observed_state = ClockNtpState::Idle;
static bool g_ntp_observed_valid = false;

static bool g_options_ready = false;
static char g_year_options[500] = {};
static char g_month_options[32] = {};
static char g_day_options[96] = {};
static char g_hour_options[80] = {};
static char g_minute_options[192] = {};
static char g_second_options[192] = {};
static constexpr char kNtpAcceptedChars[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_:";

static void show_page(ClockPage page);

static void set_visible(lv_obj_t *obj, bool visible)
{
    if (obj == nullptr) return;
    if (visible) lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *make_label(
    lv_obj_t *parent,
    const char *text,
    uint32_t rgb = kTextRgb,
    lv_text_align_t align = LV_TEXT_ALIGN_CENTER)
{
    lv_obj_t *label = lv_label_create(parent);
    if (label == nullptr) return nullptr;
    ui_common_lock_object(label);
    lv_label_set_text(label, text != nullptr ? text : "");
    lv_obj_set_style_text_font(label, font_manager_get_ui_font(), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(rgb), 0);
    lv_obj_set_style_text_align(label, align, 0);
    return label;
}

static bool click_is_valid(lv_event_t *event)
{
    return event != nullptr && lv_event_get_code(event) == LV_EVENT_CLICKED &&
        !gesture_router_should_suppress_click() &&
        gesture_router_press_was_tap(kTapMovePx);
}

static void control_capture_cb(lv_event_t *event)
{
    if (event == nullptr) return;
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        gesture_router_set_control_capture(true);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        gesture_router_set_control_capture(false);
    }
}

static lv_obj_t *make_button(
    lv_obj_t *parent,
    int32_t x,
    int32_t y,
    int32_t width,
    int32_t height,
    const char *text,
    lv_event_cb_t callback,
    void *user_data = nullptr)
{
    lv_obj_t *button = lv_button_create(parent);
    if (button == nullptr) return nullptr;
    ui_common_lock_object(button);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, width, height);
    lv_obj_set_style_radius(button, 12, 0);
    lv_obj_set_style_border_width(button, 1, 0);
    lv_obj_set_style_border_color(button, lv_color_hex(0x2B405F), 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(kButtonRgb), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x16768A), LV_STATE_CHECKED);
    lv_obj_set_style_border_color(button, lv_color_hex(0x57D9E8), LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(button, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, user_data);

    lv_obj_t *label = make_label(button, text);
    if (label == nullptr) {
        lv_obj_delete(button);
        return nullptr;
    }
    lv_obj_center(label);
    return button;
}

static lv_obj_t *make_roller(
    lv_obj_t *parent,
    const char *options,
    uint32_t selected,
    int32_t x,
    int32_t y,
    int32_t width,
    int32_t height)
{
    lv_obj_t *roller = lv_roller_create(parent);
    if (roller == nullptr) return nullptr;
    lv_roller_set_options(roller, options, LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(roller, 3U);
    lv_roller_set_selected(roller, selected, LV_ANIM_OFF);
    lv_obj_set_pos(roller, x, y);
    lv_obj_set_size(roller, width, height);
    lv_obj_set_style_text_font(roller, font_manager_get_ui_font(), 0);
    lv_obj_set_style_text_align(roller, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(roller, lv_color_hex(kTextRgb), 0);
    lv_obj_set_style_bg_color(roller, lv_color_hex(0x0E1726), 0);
    lv_obj_set_style_bg_opa(roller, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(roller, lv_color_hex(0x2B405F), 0);
    lv_obj_set_style_radius(roller, 10, 0);
    lv_obj_set_style_bg_color(roller, lv_color_hex(0x1C3F58), LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(roller, LV_OPA_COVER, LV_PART_SELECTED);
    lv_obj_set_style_border_width(roller, 0, LV_PART_SELECTED);
    lv_obj_add_event_cb(roller, control_capture_cb, LV_EVENT_ALL, nullptr);
    return roller;
}

static void build_number_options(char *out, size_t size, int first, int last)
{
    size_t used = 0U;
    for (int value = first; value <= last; ++value) {
        const int written = snprintf(
            out + used, size - used, value == last ? "%d" : "%d\n", value);
        used += static_cast<size_t>(written);
    }
}

static void ensure_number_options()
{
    if (g_options_ready) return;
    build_number_options(g_year_options, sizeof(g_year_options), 2000, 2099);
    build_number_options(g_month_options, sizeof(g_month_options), 1, 12);
    build_number_options(g_day_options, sizeof(g_day_options), 1, 31);
    build_number_options(g_hour_options, sizeof(g_hour_options), 0, 23);
    build_number_options(g_minute_options, sizeof(g_minute_options), 0, 59);
    build_number_options(g_second_options, sizeof(g_second_options), 0, 59);
    g_options_ready = true;
}

static void clear_page_refs()
{
    g_time_label = nullptr;
    g_date_label = nullptr;
    g_weekday_label = nullptr;
    g_wake_preview_label = nullptr;
    for (auto &roller : g_manual_rollers) roller = nullptr;
    for (auto &roller : g_wake_time_rollers) roller = nullptr;
    for (auto &button : g_wake_mode_buttons) button = nullptr;
    for (auto &button : g_weekday_buttons) button = nullptr;
    g_wifi_label = nullptr;
    g_ntp_state_label = nullptr;
    g_ntp_textarea = nullptr;
    g_ntp_keyboard = nullptr;
    g_ntp_observed_valid = false;
}

static void refresh_home()
{
    if (g_time_label == nullptr) return;

    Pcf85063DateTime now = {};
    bool valid = false;
    const esp_err_t ret = clock_service_get_datetime(&now, &valid);
    char text[96] = {};
    if (ret == ESP_OK && valid) {
        snprintf(text, sizeof(text), "%02u:%02u:%02u", now.hour, now.minute, now.second);
        lv_label_set_text(g_time_label, text);
        snprintf(text, sizeof(text), "%04u-%02u-%02u", now.year, now.month, now.day);
        lv_label_set_text(g_date_label, text);
        lv_label_set_text(g_weekday_label, clock_service_weekday_name(now.weekday));
    } else {
        lv_label_set_text(g_time_label, "--:--:--");
        lv_label_set_text(g_date_label, "RTC 时间无效");
        lv_label_set_text(g_weekday_label, ret == ESP_OK ? "请手动校时" : esp_err_to_name(ret));
    }

    ClockWakeSettings settings = {};
    clock_service_get_wake_settings(&settings);
    if (settings.mode == ClockWakeMode::Disabled) {
        lv_label_set_text(g_wake_preview_label, "下次唤醒：已关闭");
        return;
    }

    Pcf85063DateTime next = {};
    const esp_err_t next_ret = clock_service_get_next_wake(&next);
    if (next_ret == ESP_OK) {
        snprintf(text, sizeof(text), "下次唤醒\n%04u-%02u-%02u %02u:%02u:%02u %s",
            next.year, next.month, next.day, next.hour, next.minute, next.second,
            clock_service_weekday_name(next.weekday));
    } else {
        snprintf(text, sizeof(text), "下次唤醒：%s", esp_err_to_name(next_ret));
    }
    lv_label_set_text(g_wake_preview_label, text);
}

static void home_button_cb(lv_event_t *event)
{
    if (!click_is_valid(event)) return;
    const intptr_t value = reinterpret_cast<intptr_t>(lv_event_get_user_data(event));
    show_page(static_cast<ClockPage>(value));
}

static void create_home_page()
{
    g_time_label = make_label(g_content, "--:--:--");
    if (g_time_label != nullptr) {
        lv_obj_set_width(g_time_label, 420);
        lv_obj_set_style_text_font(g_time_label, &lv_font_montserrat_48, 0);
        lv_obj_set_style_text_color(g_time_label, lv_color_hex(0xF8FAFF), 0);
        lv_obj_align(g_time_label, LV_ALIGN_TOP_MID, 0, 8);
    }
    g_date_label = make_label(g_content, "----/--/--", kSecondaryTextRgb);
    if (g_date_label != nullptr) lv_obj_align(g_date_label, LV_ALIGN_TOP_MID, 0, 84);
    g_weekday_label = make_label(g_content, "星期-", kSecondaryTextRgb);
    if (g_weekday_label != nullptr) lv_obj_align(g_weekday_label, LV_ALIGN_TOP_MID, 0, 120);
    g_wake_preview_label = make_label(g_content, "下次唤醒：--", 0x6FCFE1);
    if (g_wake_preview_label != nullptr) {
        lv_obj_set_width(g_wake_preview_label, 420);
        lv_obj_align(g_wake_preview_label, LV_ALIGN_TOP_MID, 0, 158);
    }

    make_button(g_content, 70, 240, 320, 42, "手动校时", home_button_cb,
        reinterpret_cast<void *>(static_cast<intptr_t>(ClockPage::Manual)));
    make_button(g_content, 70, 294, 320, 42, "定时开机", home_button_cb,
        reinterpret_cast<void *>(static_cast<intptr_t>(ClockPage::Wake)));
    make_button(g_content, 70, 348, 320, 42, "网络对时", home_button_cb,
        reinterpret_cast<void *>(static_cast<intptr_t>(ClockPage::Network)));
    refresh_home();
}

static void manual_save_cb(lv_event_t *event)
{
    if (!click_is_valid(event)) return;
    for (const lv_obj_t *roller : g_manual_rollers) {
        if (roller == nullptr) return;
    }

    Pcf85063DateTime time = {};
    time.year = static_cast<uint16_t>(2000U + lv_roller_get_selected(g_manual_rollers[kManualYear]));
    time.month = static_cast<uint8_t>(1U + lv_roller_get_selected(g_manual_rollers[kManualMonth]));
    time.day = static_cast<uint8_t>(1U + lv_roller_get_selected(g_manual_rollers[kManualDay]));
    time.hour = static_cast<uint8_t>(lv_roller_get_selected(g_manual_rollers[kManualHour]));
    time.minute = static_cast<uint8_t>(lv_roller_get_selected(g_manual_rollers[kManualMinute]));
    time.second = static_cast<uint8_t>(lv_roller_get_selected(g_manual_rollers[kManualSecond]));
    time.weekday = clock_service_weekday_for_date(time.year, time.month, time.day);

    const esp_err_t ret = clock_service_set_datetime(&time);
    if (ret != ESP_OK) {
        ui_common_show_notice("校时失败", esp_err_to_name(ret));
        return;
    }
    char detail[96] = {};
    snprintf(detail, sizeof(detail), "%04u-%02u-%02u %02u:%02u:%02u",
        time.year, time.month, time.day, time.hour, time.minute, time.second);
    ui_common_show_notice("校时成功", detail);
}

static lv_obj_t *create_manual_field(
    const char *name,
    const char *options,
    uint32_t selected,
    int32_t x,
    int32_t y)
{
    lv_obj_t *label = make_label(g_content, name, kSecondaryTextRgb);
    if (label != nullptr) {
        lv_obj_set_width(label, 124);
        lv_obj_set_pos(label, x, y);
    }
    return make_roller(g_content, options, selected, x, y + 28, 124, 116);
}

static void create_manual_page()
{
    ensure_number_options();
    Pcf85063DateTime now = {};
    bool valid = false;
    const esp_err_t ret = clock_service_get_datetime(&now, &valid);
    if (ret != ESP_OK || !valid) {
        now.year = 2000U;
        now.month = 1U;
        now.day = 1U;
        now.hour = 0U;
        now.minute = 0U;
        now.second = 0U;
    }

    const int32_t xs[3] = {20, 168, 316};
    g_manual_rollers[kManualYear] = create_manual_field(
        "年", g_year_options, now.year >= 2000U && now.year <= 2099U ? now.year - 2000U : 0U, xs[0], 4);
    g_manual_rollers[kManualMonth] = create_manual_field(
        "月", g_month_options, now.month >= 1U && now.month <= 12U ? now.month - 1U : 0U, xs[1], 4);
    g_manual_rollers[kManualDay] = create_manual_field(
        "日", g_day_options, now.day >= 1U && now.day <= 31U ? now.day - 1U : 0U, xs[2], 4);
    g_manual_rollers[kManualHour] = create_manual_field("时", g_hour_options, now.hour, xs[0], 176);
    g_manual_rollers[kManualMinute] = create_manual_field("分", g_minute_options, now.minute, xs[1], 176);
    g_manual_rollers[kManualSecond] = create_manual_field("秒", g_second_options, now.second, xs[2], 176);
    make_button(g_content, 120, 344, 220, 40, "保存并校时", manual_save_cb);
}

static void update_wake_controls()
{
    const uint8_t mode = static_cast<uint8_t>(g_wake_edit.mode);
    for (uint8_t i = 0U; i < 4U; ++i) {
        lv_obj_t *button = g_wake_mode_buttons[i];
        if (button == nullptr) continue;
        if (i == mode) lv_obj_add_state(button, LV_STATE_CHECKED);
        else lv_obj_clear_state(button, LV_STATE_CHECKED);
    }
    for (uint8_t i = 0U; i < 7U; ++i) {
        lv_obj_t *button = g_weekday_buttons[i];
        if (button == nullptr) continue;
        if ((g_wake_edit.week_mask & (1U << i)) != 0U) lv_obj_add_state(button, LV_STATE_CHECKED);
        else lv_obj_clear_state(button, LV_STATE_CHECKED);
        if (g_wake_edit.mode == ClockWakeMode::Custom) lv_obj_clear_state(button, LV_STATE_DISABLED);
        else lv_obj_add_state(button, LV_STATE_DISABLED);
    }
}

static void wake_mode_cb(lv_event_t *event)
{
    if (!click_is_valid(event)) return;
    const intptr_t mode = reinterpret_cast<intptr_t>(lv_event_get_user_data(event));
    if (mode < 0 || mode > static_cast<intptr_t>(ClockWakeMode::Custom)) return;
    g_wake_edit.mode = static_cast<ClockWakeMode>(mode);
    update_wake_controls();
}

static void weekday_cb(lv_event_t *event)
{
    if (!click_is_valid(event) || g_wake_edit.mode != ClockWakeMode::Custom) return;
    const intptr_t weekday = reinterpret_cast<intptr_t>(lv_event_get_user_data(event));
    if (weekday < 0 || weekday >= 7) return;
    g_wake_edit.week_mask ^= static_cast<uint8_t>(1U << weekday);
    update_wake_controls();
}

static void wake_save_cb(lv_event_t *event)
{
    if (!click_is_valid(event)) return;
    for (const lv_obj_t *roller : g_wake_time_rollers) {
        if (roller == nullptr) return;
    }
    if (g_wake_edit.mode == ClockWakeMode::Custom && g_wake_edit.week_mask == 0U) {
        ui_common_show_notice("无法保存", "自定义模式至少选择一天");
        return;
    }

    g_wake_edit.hour = static_cast<uint8_t>(lv_roller_get_selected(g_wake_time_rollers[0]));
    g_wake_edit.minute = static_cast<uint8_t>(lv_roller_get_selected(g_wake_time_rollers[1]));
    g_wake_edit.second = static_cast<uint8_t>(lv_roller_get_selected(g_wake_time_rollers[2]));
    const esp_err_t ret = clock_service_set_wake_settings(g_wake_edit);
    if (ret != ESP_OK) {
        ui_common_show_notice("定时设置保存失败", esp_err_to_name(ret));
        return;
    }
    char detail[96] = {};
    snprintf(detail, sizeof(detail), "%s  %02u:%02u:%02u",
        clock_service_wake_mode_name(g_wake_edit.mode),
        g_wake_edit.hour, g_wake_edit.minute, g_wake_edit.second);
    ui_common_show_notice("定时开机已保存", detail);
}

static void create_wake_page()
{
    ensure_number_options();
    clock_service_get_wake_settings(&g_wake_edit);
    static constexpr const char *mode_names[4] = {"关闭", "单次", "工作日", "自定义"};
    for (uint8_t i = 0U; i < 4U; ++i) {
        g_wake_mode_buttons[i] = make_button(g_content, 15 + i * 110, 4, 100, 44,
            mode_names[i], wake_mode_cb, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
    }

    const int32_t xs[3] = {20, 168, 316};
    static constexpr const char *time_names[3] = {"时", "分", "秒"};
    const char *options[3] = {g_hour_options, g_minute_options, g_second_options};
    const uint32_t selected[3] = {g_wake_edit.hour, g_wake_edit.minute, g_wake_edit.second};
    for (uint8_t i = 0U; i < 3U; ++i) {
        lv_obj_t *label = make_label(g_content, time_names[i], kSecondaryTextRgb);
        if (label != nullptr) {
            lv_obj_set_width(label, 124);
            lv_obj_set_pos(label, xs[i], 68);
        }
        g_wake_time_rollers[i] = make_roller(g_content, options[i], selected[i], xs[i], 96, 124, 116);
    }

    lv_obj_t *week_hint = make_label(g_content, "自定义星期（可多选）", kSecondaryTextRgb);
    if (week_hint != nullptr) lv_obj_align(week_hint, LV_ALIGN_TOP_MID, 0, 222);
    static constexpr const char *week_names[7] = {"日", "一", "二", "三", "四", "五", "六"};
    for (uint8_t i = 0U; i < 7U; ++i) {
        g_weekday_buttons[i] = make_button(g_content, 18 + i * 62, 252, 54, 42,
            week_names[i], weekday_cb, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
    }
    make_button(g_content, 120, 340, 220, 42, "保存定时设置", wake_save_cb);
    update_wake_controls();
}

static void refresh_network()
{
    if (g_wifi_label == nullptr || g_ntp_state_label == nullptr) return;

    WifiServiceSnapshot wifi = {};
    char text[128] = {};
    if (!wifi_service_get_snapshot(&wifi)) {
        lv_label_set_text(g_wifi_label, "Wi-Fi：服务未就绪");
    } else if (wifi.connected) {
        snprintf(text, sizeof(text), "Wi-Fi：已连接 %s", wifi.ssid);
        lv_label_set_text(g_wifi_label, text);
    } else {
        snprintf(text, sizeof(text), "Wi-Fi：%s", wifi_service_state_name(wifi.state));
        lv_label_set_text(g_wifi_label, text);
    }

    ClockNtpSnapshot snapshot = {};
    clock_service_get_ntp_snapshot(&snapshot);
    if (snapshot.state == ClockNtpState::Failed && snapshot.last_error != ESP_OK) {
        snprintf(text, sizeof(text), "对时状态：%s  %s",
            clock_service_ntp_state_name(snapshot.state), esp_err_to_name(snapshot.last_error));
    } else {
        snprintf(text, sizeof(text), "对时状态：%s", clock_service_ntp_state_name(snapshot.state));
    }
    lv_label_set_text(g_ntp_state_label, text);

    if (g_ntp_observed_valid && g_ntp_observed_state == ClockNtpState::Syncing &&
        snapshot.state != ClockNtpState::Syncing) {
        if (snapshot.state == ClockNtpState::Success) {
            ui_common_show_notice("网络对时成功", snapshot.server);
        } else if (snapshot.state == ClockNtpState::Failed) {
            ui_common_show_notice("网络对时失败", esp_err_to_name(snapshot.last_error));
        }
    }
    g_ntp_observed_state = snapshot.state;
    g_ntp_observed_valid = true;
}

static void ntp_sync_cb(lv_event_t *event)
{
    if (!click_is_valid(event)) return;
    const esp_err_t ret = clock_service_request_ntp_sync();
    if (ret != ESP_OK) {
        ui_common_show_notice("无法开始网络对时", esp_err_to_name(ret));
        return;
    }
    ClockNtpSnapshot snapshot = {};
    clock_service_get_ntp_snapshot(&snapshot);
    ui_common_show_notice("已开始网络对时", snapshot.server);
}

static void ntp_server_save_cb(lv_event_t *event)
{
    if (!click_is_valid(event) || g_ntp_textarea == nullptr) return;
    const char *server = lv_textarea_get_text(g_ntp_textarea);
    const esp_err_t ret = clock_service_set_ntp_server(server);
    if (ret != ESP_OK) {
        ui_common_show_notice("服务器保存失败", esp_err_to_name(ret));
        return;
    }
    ui_common_show_notice("NTP服务器已保存", server);
    refresh_network();
}

static void create_network_page()
{
    g_wifi_label = make_label(g_content, "Wi-Fi：--", kSecondaryTextRgb, LV_TEXT_ALIGN_LEFT);
    if (g_wifi_label != nullptr) {
        lv_obj_set_width(g_wifi_label, 420);
        lv_label_set_long_mode(g_wifi_label, LV_LABEL_LONG_DOT);
        lv_obj_set_pos(g_wifi_label, 20, 0);
    }
    g_ntp_state_label = make_label(g_content, "对时状态：--", kSecondaryTextRgb, LV_TEXT_ALIGN_LEFT);
    if (g_ntp_state_label != nullptr) {
        lv_obj_set_width(g_ntp_state_label, 420);
        lv_label_set_long_mode(g_ntp_state_label, LV_LABEL_LONG_DOT);
        lv_obj_set_pos(g_ntp_state_label, 20, 30);
    }

    ClockNtpSnapshot snapshot = {};
    clock_service_get_ntp_snapshot(&snapshot);
    g_ntp_textarea = lv_textarea_create(g_content);
    if (g_ntp_textarea != nullptr) {
        lv_obj_set_pos(g_ntp_textarea, 30, 62);
        lv_obj_set_size(g_ntp_textarea, 400, 48);
        lv_textarea_set_one_line(g_ntp_textarea, true);
        lv_textarea_set_max_length(g_ntp_textarea, CLOCK_NTP_SERVER_MAX - 1U);
        lv_textarea_set_accepted_chars(g_ntp_textarea, kNtpAcceptedChars);
        lv_textarea_set_text(g_ntp_textarea, snapshot.server);
        lv_textarea_set_cursor_pos(g_ntp_textarea, LV_TEXTAREA_CURSOR_LAST);
        lv_obj_set_style_text_font(g_ntp_textarea, lv_font_default(), 0);
        lv_obj_set_style_text_color(g_ntp_textarea, lv_color_hex(kTextRgb), 0);
        lv_obj_set_style_bg_color(g_ntp_textarea, lv_color_hex(0x0E1726), 0);
        lv_obj_set_style_bg_opa(g_ntp_textarea, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(g_ntp_textarea, lv_color_hex(0x2B405F), 0);
        lv_obj_set_style_radius(g_ntp_textarea, 10, 0);
        lv_obj_add_event_cb(g_ntp_textarea, control_capture_cb, LV_EVENT_ALL, nullptr);
    }

    make_button(g_content, 20, 122, 200, 40, "立即对时", ntp_sync_cb);
    make_button(g_content, 240, 122, 200, 40, "保存服务器", ntp_server_save_cb);

    g_ntp_keyboard = lv_keyboard_create(g_content);
    if (g_ntp_keyboard != nullptr) {
        lv_obj_set_pos(g_ntp_keyboard, 10, 174);
        lv_obj_set_size(g_ntp_keyboard, 440, 210);
        lv_obj_set_style_text_font(g_ntp_keyboard, lv_font_default(), LV_PART_ITEMS);
        lv_keyboard_set_textarea(g_ntp_keyboard, g_ntp_textarea);
        lv_keyboard_set_mode(g_ntp_keyboard, LV_KEYBOARD_MODE_TEXT_LOWER);
        lv_obj_add_event_cb(g_ntp_keyboard, control_capture_cb, LV_EVENT_ALL, nullptr);
    }
    refresh_network();
}

static const char *page_title(ClockPage page)
{
    switch (page) {
        case ClockPage::Manual: return "手动校时";
        case ClockPage::Wake: return "定时开机";
        case ClockPage::Network: return "网络对时";
        case ClockPage::Home:
        default: return "时钟";
    }
}

static void show_page(ClockPage page)
{
    if (g_content == nullptr || g_header_title == nullptr) return;
    lv_obj_clean(g_content);
    clear_page_refs();
    g_page = page;
    lv_label_set_text(g_header_title, page_title(page));

    switch (page) {
        case ClockPage::Manual: create_manual_page(); break;
        case ClockPage::Wake: create_wake_page(); break;
        case ClockPage::Network: create_network_page(); break;
        case ClockPage::Home:
        default: create_home_page(); break;
    }
    lv_obj_invalidate(g_content);
}

static void return_music_async(void *user_data)
{
    (void)user_data;
    if (app_manager_foreground() != AppId::Clock) return;
    const esp_err_t ret = app_manager_request_foreground(
        AppId::Music, AppTransitionMode::PreserveBackground);
    if (ret != ESP_OK) ESP_LOGW(TAG, "返回Music失败：%s", esp_err_to_name(ret));
}

static void back_click_cb(lv_event_t *event)
{
    if (!click_is_valid(event)) return;
    if (g_page != ClockPage::Home) {
        show_page(ClockPage::Home);
        return;
    }
    lv_async_call(return_music_async, nullptr);
}

static void gesture_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (g_root == nullptr || app_manager_foreground() != AppId::Clock ||
        app_launcher_overlay_is_visible()) return;

    UiGestureAction action = UiGestureAction::None;
    if (!gesture_router_take_action(&action)) return;
    if (action == UiGestureAction::PullUpFromBottom) {
        const esp_err_t ret = app_launcher_overlay_show(g_root, AppId::Clock);
        if (ret != ESP_OK) ESP_LOGW(TAG, "打开共享Launcher失败：%s", esp_err_to_name(ret));
        return;
    }
    if (action == UiGestureAction::PullDownFromTop) {
        lv_async_call(return_music_async, nullptr);
        return;
    }
    if (action == UiGestureAction::SwipeRight) {
        if (g_page == ClockPage::Home) lv_async_call(return_music_async, nullptr);
        else show_page(ClockPage::Home);
    }
}

static void refresh_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (g_root == nullptr || app_manager_foreground() != AppId::Clock ||
        app_launcher_overlay_is_visible()) return;
    if (g_page == ClockPage::Home) refresh_home();
    else if (g_page == ClockPage::Network) refresh_network();
}

static esp_err_t clock_create()
{
    if (g_root != nullptr) return ESP_OK;
    lv_obj_t *screen = lv_screen_active();
    if (screen == nullptr) return ESP_ERR_INVALID_STATE;

    g_root = lv_obj_create(screen);
    if (g_root == nullptr) return ESP_ERR_NO_MEM;
    ui_common_lock_object(g_root);
    lv_obj_set_size(g_root, 460, 460);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_set_style_radius(g_root, 0, 0);
    lv_obj_set_style_border_width(g_root, 0, 0);
    lv_obj_set_style_pad_all(g_root, 0, 0);
    lv_obj_set_style_bg_color(g_root, lv_color_hex(kBackgroundRgb), 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_COVER, 0);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);

    g_header_back = make_button(g_root, 14, 10, 58, 42, "<", back_click_cb);
    g_header_title = make_label(g_root, "时钟");
    if (g_header_title != nullptr) {
        lv_obj_set_width(g_header_title, 280);
        lv_obj_align(g_header_title, LV_ALIGN_TOP_MID, 0, 18);
    }
    lv_obj_t *line = lv_obj_create(g_root);
    if (line != nullptr) {
        ui_common_lock_object(line);
        lv_obj_set_size(line, 400, 1);
        lv_obj_align(line, LV_ALIGN_TOP_MID, 0, 63);
        lv_obj_set_style_border_width(line, 0, 0);
        lv_obj_set_style_bg_color(line, lv_color_hex(0x223149), 0);
        lv_obj_set_style_bg_opa(line, LV_OPA_COVER, 0);
    }

    g_content = lv_obj_create(g_root);
    if (g_content != nullptr) {
        ui_common_lock_object(g_content);
        lv_obj_set_pos(g_content, 0, 64);
        lv_obj_set_size(g_content, 460, 390);
        lv_obj_set_style_radius(g_content, 0, 0);
        lv_obj_set_style_border_width(g_content, 0, 0);
        lv_obj_set_style_pad_all(g_content, 0, 0);
        lv_obj_set_style_bg_opa(g_content, LV_OPA_TRANSP, 0);
    }

    g_gesture_timer = lv_timer_create(gesture_timer_cb, 20U, nullptr);
    g_refresh_timer = lv_timer_create(refresh_timer_cb, 1000U, nullptr);
    if (g_header_back == nullptr || g_header_title == nullptr || line == nullptr ||
        g_content == nullptr || g_gesture_timer == nullptr || g_refresh_timer == nullptr) {
        if (g_refresh_timer != nullptr) {
            lv_timer_delete(g_refresh_timer);
            g_refresh_timer = nullptr;
        }
        if (g_gesture_timer != nullptr) {
            lv_timer_delete(g_gesture_timer);
            g_gesture_timer = nullptr;
        }
        lv_obj_delete(g_root);
        g_root = nullptr;
        g_header_back = nullptr;
        g_header_title = nullptr;
        g_content = nullptr;
        clear_page_refs();
        return ESP_ERR_NO_MEM;
    }

    lv_timer_pause(g_gesture_timer);
    lv_timer_pause(g_refresh_timer);
    return ESP_OK;
}

static esp_err_t clock_enter()
{
    if (g_root == nullptr || g_gesture_timer == nullptr || g_refresh_timer == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    gesture_router_reset();
    show_page(ClockPage::Home);
    set_visible(g_root, true);
    lv_obj_move_foreground(g_root);
    lv_timer_reset(g_gesture_timer);
    lv_timer_resume(g_gesture_timer);
    lv_timer_reset(g_refresh_timer);
    lv_timer_resume(g_refresh_timer);
    lv_obj_invalidate(g_root);
    return ESP_OK;
}

static esp_err_t clock_leave(AppRunState next_state)
{
    if (next_state != AppRunState::Stopped) return ESP_ERR_NOT_SUPPORTED;
    if (g_gesture_timer != nullptr) lv_timer_pause(g_gesture_timer);
    if (g_refresh_timer != nullptr) lv_timer_pause(g_refresh_timer);
    gesture_router_set_control_capture(false);
    gesture_router_reset();
    app_launcher_overlay_hide();
    set_visible(g_root, false);
    return ESP_OK;
}

static void clock_destroy()
{
    gesture_router_set_control_capture(false);
    app_launcher_overlay_destroy();
    if (g_refresh_timer != nullptr) {
        lv_timer_delete(g_refresh_timer);
        g_refresh_timer = nullptr;
    }
    if (g_gesture_timer != nullptr) {
        lv_timer_delete(g_gesture_timer);
        g_gesture_timer = nullptr;
    }
    if (g_root != nullptr) {
        lv_obj_delete(g_root);
        g_root = nullptr;
    }
    g_header_back = nullptr;
    g_header_title = nullptr;
    g_content = nullptr;
    clear_page_refs();
    g_page = ClockPage::Home;
    g_wake_edit = {};
}

} // namespace

esp_err_t clock_app_register()
{
    AppDescriptor descriptor = {};
    descriptor.id = AppId::Clock;
    descriptor.name = "时钟";
    descriptor.supports_background = false;
    descriptor.lifecycle.create = clock_create;
    descriptor.lifecycle.enter = clock_enter;
    descriptor.lifecycle.leave = clock_leave;
    descriptor.lifecycle.destroy = clock_destroy;
    return app_manager_register(descriptor);
}
