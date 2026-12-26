#include "clock_app.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "app_launcher_overlay.h"
#include "app_manager.h"
#include "clock_service.h"
#include "esp_log.h"
#include "font/font_manager.h"
#include "gesture/gesture_router.h"
#include "lvgl.h"
#include "ui_common.h"
#include "widgets/tap_text_keypad.h"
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

// 滚轮改为无限循环（LV_ROLLER_MODE_INFINITE）后，get_selected() 的原始索引
// 可能超出选项数，因此所有读取点都要先按下面的选项数取模再换算数值。
static constexpr uint32_t kYearFirst = 2026U;
static constexpr uint32_t kYearOptionCount = 100U;   // 2026~2125，2026 年以前不再提供
static constexpr uint32_t kMonthOptionCount = 12U;
static constexpr uint32_t kDayOptionCount = 31U;
static constexpr uint32_t kHourOptionCount = 24U;
static constexpr uint32_t kMinuteOptionCount = 60U;
static constexpr uint32_t kSecondOptionCount = 60U;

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
static lv_obj_t *g_wake_autoplay_switch = nullptr;
static ClockWakeSettings g_wake_edit = {};

static lv_obj_t *g_wifi_label = nullptr;
static lv_obj_t *g_ntp_state_label = nullptr;
static lv_obj_t *g_ntp_textarea = nullptr;
static ClockNtpState g_ntp_observed_state = ClockNtpState::Idle;
static bool g_ntp_observed_valid = false;

static bool g_options_ready = false;
static char g_year_options[500] = {};
static char g_month_options[32] = {};
static char g_day_options[96] = {};
static char g_hour_options[80] = {};
static char g_minute_options[192] = {};
static char g_second_options[192] = {};
// 键盘直接写字符串，因此这里放开到所有键位能产生的字符；保存时再做一次合法性过滤。
static constexpr char kNtpAcceptedChars[] =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_:/:@?=&";

// NTP 服务器输入使用共享的三页多击键盘（widgets/tap_text_keypad）。
// 三页字符由 k10 模式键循环切换：字母 -> 数字 -> 符号 -> 字母。
static TapTextKeypad g_ntp_keypad = {};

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
    // 无限循环模式按字体行高估算副本页数，先设字体再设选项。
    lv_obj_set_style_text_font(roller, font_manager_get_ui_font(), 0);
    // 无限循环：滚到末项后继续回到首项（59→0、12→1、23→0、31→1）。
    lv_roller_set_options(roller, options, LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(roller, 3U);
    lv_roller_set_selected(roller, selected, LV_ANIM_OFF);
    lv_obj_set_pos(roller, x, y);
    lv_obj_set_size(roller, width, height);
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

// 无限循环模式下 lv_roller_get_selected() 的原始索引可能超出真实选项数，
// 统一在此取模，保证换算出的数值始终落在有效范围内。
static uint32_t roller_selected_mod(const lv_obj_t *roller, uint32_t option_count)
{
    if (roller == nullptr || option_count == 0U) return 0U;
    return lv_roller_get_selected(roller) % option_count;
}

// 指定年月的最大天数：用于把手动校时里选到的非法日期（如 2 月 31 日）收敛到月末。
static uint8_t days_in_month(uint16_t year, uint8_t month)
{
    static constexpr uint8_t kDays[12] =
        {31U, 28U, 31U, 30U, 31U, 30U, 31U, 31U, 30U, 31U, 30U, 31U};
    if (month < 1U || month > 12U) return 31U;
    if (month != 2U) return kDays[month - 1U];
    const bool leap = (year % 4U == 0U && year % 100U != 0U) || year % 400U == 0U;
    return leap ? 29U : 28U;
}

// 手动校时：日的可设置天数随所选年月变化（2 月 28/29、4 月 30 …）。
static bool g_updating_day_options = false;

static void refresh_day_options()
{
    if (g_updating_day_options) return;
    lv_obj_t *year_roller = g_manual_rollers[kManualYear];
    lv_obj_t *month_roller = g_manual_rollers[kManualMonth];
    lv_obj_t *day_roller = g_manual_rollers[kManualDay];
    if (year_roller == nullptr || month_roller == nullptr || day_roller == nullptr) return;

    const uint16_t year = static_cast<uint16_t>(
        kYearFirst + roller_selected_mod(year_roller, kYearOptionCount));
    const uint8_t month = static_cast<uint8_t>(
        roller_selected_mod(month_roller, kMonthOptionCount) + 1U);
    const uint8_t days = days_in_month(year, month);
    if (days == 0U) return;

    // 先记下当前选择，超出当月天数就收敛到月末，再重建选项。
    const uint32_t day_index = lv_roller_get_selected(day_roller) % days;
    build_number_options(g_day_options, sizeof(g_day_options), 1, static_cast<int>(days));
    g_updating_day_options = true;
    lv_roller_set_options(day_roller, g_day_options, LV_ROLLER_MODE_INFINITE);
    lv_roller_set_selected(day_roller, day_index, LV_ANIM_OFF);
    g_updating_day_options = false;
}

static void manual_date_changed_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_VALUE_CHANGED) return;
    refresh_day_options();
}

static void ensure_number_options()
{
    if (g_options_ready) return;
    build_number_options(g_year_options, sizeof(g_year_options),
        static_cast<int>(kYearFirst), static_cast<int>(kYearFirst + kYearOptionCount - 1U));
    build_number_options(g_month_options, sizeof(g_month_options),
        1, static_cast<int>(kMonthOptionCount));
    build_number_options(g_day_options, sizeof(g_day_options),
        1, static_cast<int>(kDayOptionCount));
    build_number_options(g_hour_options, sizeof(g_hour_options),
        0, static_cast<int>(kHourOptionCount) - 1);
    build_number_options(g_minute_options, sizeof(g_minute_options),
        0, static_cast<int>(kMinuteOptionCount) - 1);
    build_number_options(g_second_options, sizeof(g_second_options),
        0, static_cast<int>(kSecondOptionCount) - 1);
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
    g_wake_autoplay_switch = nullptr;
    g_wifi_label = nullptr;
    g_ntp_state_label = nullptr;
    g_ntp_textarea = nullptr;
    // 页面内容已被 lv_obj_clean 整体删除，键盘结构体必须同时归零，
    // 否则会留下指向已销毁按键的悬空指针。
    g_ntp_keypad = {};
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
    // 全部读取点先取模再换算，避免无限循环模式下的越界索引被当成真实数值。
    time.year = static_cast<uint16_t>(
        kYearFirst + roller_selected_mod(g_manual_rollers[kManualYear], kYearOptionCount));
    time.month = static_cast<uint8_t>(
        1U + roller_selected_mod(g_manual_rollers[kManualMonth], kMonthOptionCount));
    const uint8_t picked_day = static_cast<uint8_t>(
        1U + roller_selected_mod(g_manual_rollers[kManualDay], kDayOptionCount));
    time.day = picked_day;
    time.hour = static_cast<uint8_t>(
        roller_selected_mod(g_manual_rollers[kManualHour], kHourOptionCount));
    time.minute = static_cast<uint8_t>(
        roller_selected_mod(g_manual_rollers[kManualMinute], kMinuteOptionCount));
    time.second = static_cast<uint8_t>(
        roller_selected_mod(g_manual_rollers[kManualSecond], kSecondOptionCount));

    // 选到当月不存在的日期时按当月最大天数收敛，避免 RTC 写入非法日期。
    const uint8_t max_day = days_in_month(time.year, time.month);
    const bool day_clamped = time.day > max_day;
    if (day_clamped) time.day = max_day;
    time.weekday = clock_service_weekday_for_date(time.year, time.month, time.day);

    const esp_err_t ret = clock_service_set_datetime(&time);
    if (ret != ESP_OK) {
        ui_common_show_notice("校时失败", esp_err_to_name(ret));
        return;
    }
    char detail[96] = {};
    if (day_clamped) {
        snprintf(detail, sizeof(detail), "%02u月没有%02u日，已按%02u日校时",
            time.month, picked_day, time.day);
        ui_common_show_notice("日期已修正", detail);
        return;
    }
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
    // 初始化恢复选中项同样取模，保证索引一定小于选项数。
    const uint32_t year_index = now.year >= kYearFirst
        ? static_cast<uint32_t>(now.year - kYearFirst) % kYearOptionCount : 0U;
    const uint32_t month_index = now.month >= 1U
        ? static_cast<uint32_t>(now.month - 1U) % kMonthOptionCount : 0U;
    const uint32_t day_index = now.day >= 1U
        ? static_cast<uint32_t>(now.day - 1U) % kDayOptionCount : 0U;
    g_manual_rollers[kManualYear] = create_manual_field(
        "年", g_year_options, year_index, xs[0], 4);
    g_manual_rollers[kManualMonth] = create_manual_field(
        "月", g_month_options, month_index, xs[1], 4);
    g_manual_rollers[kManualDay] = create_manual_field(
        "日", g_day_options, day_index, xs[2], 4);
    g_manual_rollers[kManualHour] = create_manual_field(
        "时", g_hour_options, static_cast<uint32_t>(now.hour) % kHourOptionCount, xs[0], 176);
    g_manual_rollers[kManualMinute] = create_manual_field(
        "分", g_minute_options, static_cast<uint32_t>(now.minute) % kMinuteOptionCount, xs[1], 176);
    g_manual_rollers[kManualSecond] = create_manual_field(
        "秒", g_second_options, static_cast<uint32_t>(now.second) % kSecondOptionCount, xs[2], 176);
    // 年/月一改，日的选项立刻按当月实际天数重建。
    if (g_manual_rollers[kManualYear] != nullptr) {
        lv_obj_add_event_cb(g_manual_rollers[kManualYear], manual_date_changed_cb,
            LV_EVENT_VALUE_CHANGED, nullptr);
    }
    if (g_manual_rollers[kManualMonth] != nullptr) {
        lv_obj_add_event_cb(g_manual_rollers[kManualMonth], manual_date_changed_cb,
            LV_EVENT_VALUE_CHANGED, nullptr);
    }
    refresh_day_options();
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

static void wake_autoplay_cb(lv_event_t *event)
{
    if (event == nullptr || lv_event_get_code(event) != LV_EVENT_VALUE_CHANGED) return;
    if (g_wake_autoplay_switch == nullptr) return;
    g_wake_edit.auto_play = lv_obj_has_state(g_wake_autoplay_switch, LV_STATE_CHECKED);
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

    // 无限循环模式下仍按选项数取模，避免越界索引被当成时间值。
    g_wake_edit.hour = static_cast<uint8_t>(
        roller_selected_mod(g_wake_time_rollers[0], kHourOptionCount));
    g_wake_edit.minute = static_cast<uint8_t>(
        roller_selected_mod(g_wake_time_rollers[1], kMinuteOptionCount));
    g_wake_edit.second = static_cast<uint8_t>(
        roller_selected_mod(g_wake_time_rollers[2], kSecondOptionCount));
    if (g_wake_autoplay_switch != nullptr) {
        g_wake_edit.auto_play = lv_obj_has_state(g_wake_autoplay_switch, LV_STATE_CHECKED);
    }
    const esp_err_t ret = clock_service_set_wake_settings(g_wake_edit);
    if (ret != ESP_OK) {
        ui_common_show_notice("定时设置保存失败", esp_err_to_name(ret));
        return;
    }
    char detail[96] = {};
    snprintf(detail, sizeof(detail), "%s  %02u:%02u:%02u  开机播放:%s",
        clock_service_wake_mode_name(g_wake_edit.mode),
        g_wake_edit.hour, g_wake_edit.minute, g_wake_edit.second,
        g_wake_edit.auto_play ? "开" : "关");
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
    const uint32_t selected[3] = {
        static_cast<uint32_t>(g_wake_edit.hour) % kHourOptionCount,
        static_cast<uint32_t>(g_wake_edit.minute) % kMinuteOptionCount,
        static_cast<uint32_t>(g_wake_edit.second) % kSecondOptionCount};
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

    // 开机自动启播与保存放同一行：左侧文字与开关，右侧保存按钮。
    lv_obj_t *autoplay_label = make_label(g_content, "开机播放", kSecondaryTextRgb, LV_TEXT_ALIGN_LEFT);
    if (autoplay_label != nullptr) {
        lv_obj_set_width(autoplay_label, 104);
        lv_obj_set_pos(autoplay_label, 14, 322);
    }
    g_wake_autoplay_switch = lv_switch_create(g_content);
    if (g_wake_autoplay_switch != nullptr) {
        lv_obj_set_pos(g_wake_autoplay_switch, 146, 316);
        lv_obj_set_size(g_wake_autoplay_switch, 74, 38);
        lv_obj_set_style_radius(g_wake_autoplay_switch, 19, 0);
        lv_obj_set_style_border_width(g_wake_autoplay_switch, 1, 0);
        lv_obj_set_style_border_color(g_wake_autoplay_switch, lv_color_hex(0x2B405F), 0);
        lv_obj_set_style_bg_color(g_wake_autoplay_switch, lv_color_hex(kButtonRgb), 0);
        lv_obj_set_style_bg_opa(g_wake_autoplay_switch, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(g_wake_autoplay_switch, lv_color_hex(0x16768A), LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(g_wake_autoplay_switch, lv_color_hex(0x57D9E8), LV_PART_KNOB);
        if (g_wake_edit.auto_play) lv_obj_add_state(g_wake_autoplay_switch, LV_STATE_CHECKED);
        lv_obj_add_event_cb(g_wake_autoplay_switch, control_capture_cb, LV_EVENT_ALL, nullptr);
        lv_obj_add_event_cb(g_wake_autoplay_switch, wake_autoplay_cb, LV_EVENT_VALUE_CHANGED, nullptr);
    }

    make_button(g_content, 232, 314, 208, 44, "保存设置", wake_save_cb);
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

// ---------------- NTP 服务器输入键盘（共享三页多击键盘） ----------------

// 键盘本体、多击窗口、删除键长按连删、".com"/"http://" 整串插入全部由
// widgets/tap_text_keypad 提供，时钟页只保留 NTP 服务名的清洗规则。

// NTP 服务名只允许字母数字与 ".-_:"；URL 里的 "/、@、?、=、&" 等一律过滤。
static bool ntp_char_allowed(char ch)
{
    if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) return true;
    return ch == '.' || ch == '-' || ch == '_' || ch == ':';
}

// 保存前清洗：剥掉 http:// 或 https:// 协议前缀，再过滤非法字符。
static void ntp_server_sanitize(
    const char *raw,
    char *out,
    size_t out_size,
    bool *prefix_stripped,
    bool *chars_filtered)
{
    if (prefix_stripped != nullptr) *prefix_stripped = false;
    if (chars_filtered != nullptr) *chars_filtered = false;
    if (out == nullptr || out_size == 0U) return;
    out[0] = '\0';

    const char *cursor = raw != nullptr ? raw : "";
    if (strncasecmp(cursor, "https://", 8U) == 0) {
        cursor += 8U;
        if (prefix_stripped != nullptr) *prefix_stripped = true;
    } else if (strncasecmp(cursor, "http://", 7U) == 0) {
        cursor += 7U;
        if (prefix_stripped != nullptr) *prefix_stripped = true;
    }

    size_t used = 0U;
    for (; *cursor != '\0'; ++cursor) {
        if (!ntp_char_allowed(*cursor)) {
            if (chars_filtered != nullptr) *chars_filtered = true;
            continue;
        }
        if (used + 1U >= out_size) {
            if (chars_filtered != nullptr) *chars_filtered = true;
            break;
        }
        out[used++] = *cursor;
    }
    out[used] = '\0';
}

static void ntp_server_save_cb(lv_event_t *event)
{
    if (!click_is_valid(event) || g_ntp_textarea == nullptr) return;

    char server[CLOCK_NTP_SERVER_MAX] = {};
    bool prefix_stripped = false;
    bool chars_filtered = false;
    ntp_server_sanitize(
        lv_textarea_get_text(g_ntp_textarea), server, sizeof(server), &prefix_stripped, &chars_filtered);
    tap_text_keypad_reset(&g_ntp_keypad);
    if (server[0] == '\0') {
        ui_common_show_notice("服务器名不能为空", "请先输入 NTP 服务器名称");
        return;
    }

    const esp_err_t ret = clock_service_set_ntp_server(server);
    if (ret != ESP_OK) {
        ui_common_show_notice("服务器保存失败", esp_err_to_name(ret));
        return;
    }
    if (prefix_stripped || chars_filtered) {
        // 回写清洗后的文本，避免输入框继续显示带前缀或非法字符的旧串。
        lv_textarea_set_text(g_ntp_textarea, server);
        lv_textarea_set_cursor_pos(g_ntp_textarea, LV_TEXTAREA_CURSOR_LAST);
    }
    if (prefix_stripped) {
        ui_common_show_notice("已自动去除协议前缀", server);
    } else if (chars_filtered) {
        ui_common_show_notice("已过滤非法字符", server);
    } else {
        ui_common_show_notice("NTP服务器已保存", server);
    }
    refresh_network();
}

static void create_ntp_keyboard()
{
    if (g_ntp_textarea == nullptr) return;
    // 键盘占内容区下部（y=174，高 200，内容区高 390），
    // 输入框（y=62~110）与“立即对时/保存服务器”按钮（y=122~162）都在其上方，不会被遮挡。
    if (!tap_text_keypad_create(
            &g_ntp_keypad, g_content, 10, 174, 440, 200, g_ntp_textarea,
            static_cast<uint8_t>(CLOCK_NTP_SERVER_MAX - 1U), "服务器名已达长度上限")) {
        ESP_LOGW(TAG, "创建NTP输入键盘失败");
        return;
    }
    // 键盘按键需要在按下时抢占手势通道，否则拖动会被识别成翻页/滚动。
    for (uint8_t index = 0U; index < QUICK_INDEX_KEY_COUNT; ++index) {
        lv_obj_add_event_cb(g_ntp_keypad.keyboard.buttons[index], control_capture_cb, LV_EVENT_ALL, nullptr);
    }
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
        lv_obj_set_style_text_font(g_ntp_textarea, font_manager_get_ui_font(), 0);
        lv_obj_set_style_text_color(g_ntp_textarea, lv_color_hex(kTextRgb), 0);
        lv_obj_set_style_bg_color(g_ntp_textarea, lv_color_hex(0x0E1726), 0);
        lv_obj_set_style_bg_opa(g_ntp_textarea, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(g_ntp_textarea, lv_color_hex(0x2B405F), 0);
        lv_obj_set_style_radius(g_ntp_textarea, 10, 0);
        lv_obj_add_event_cb(g_ntp_textarea, control_capture_cb, LV_EVENT_ALL, nullptr);
    }

    make_button(g_content, 20, 122, 200, 40, "立即对时", ntp_sync_cb);
    make_button(g_content, 240, 122, 200, 40, "保存服务器", ntp_server_save_cb);

    create_ntp_keyboard();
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
