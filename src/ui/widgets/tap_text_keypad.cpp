#include "widgets/tap_text_keypad.h"

#include <stdio.h>
#include <string.h>

#include "font/font_manager.h"
#include "ui_common.h"

namespace {

static const TapKeyDef *tap_key_defs(TapKeyMode mode)
{
    // 字母页：k1~k8 为多击字母组，k9 删除，k10 切到数字页。
    static const TapKeyDef letters[QUICK_INDEX_KEY_COUNT] = {
        {"abc", "abc"}, {"def", "def"}, {"ghi", "ghi"}, {"jkl", "jkl"}, {"mno", "mno"},
        {"pqrs", "pqrs"}, {"tuv", "tuv"}, {"wxyz", "wxyz"},
        {"删除", nullptr, nullptr, TapKeyAction::Delete},
        {"数字", nullptr, nullptr, TapKeyAction::SwitchMode},
    };
    // 数字页：每键两个数字靠多击切换，k6/k7 单字符，k8 整串插入 .com。
    static const TapKeyDef digits[QUICK_INDEX_KEY_COUNT] = {
        {"12", "12"}, {"34", "34"}, {"56", "56"}, {"78", "78"}, {"90", "90"},
        {".", "."}, {"-", "-"}, {".com", nullptr, ".com"},
        {"删除", nullptr, nullptr, TapKeyAction::Delete},
        {"符号", nullptr, nullptr, TapKeyAction::SwitchMode},
    };
    // 符号页：k1~k7 单字符，k8 整串插入 http://。
    static const TapKeyDef symbols[QUICK_INDEX_KEY_COUNT] = {
        {"/", "/"}, {":", ":"}, {"_", "_"}, {"@", "@"}, {"?", "?"}, {"=", "="}, {"&", "&"},
        {"http://", nullptr, "http://"},
        {"删除", nullptr, nullptr, TapKeyAction::Delete},
        {"字母", nullptr, nullptr, TapKeyAction::SwitchMode},
    };

    switch (mode) {
        case TapKeyMode::Digits: return digits;
        case TapKeyMode::Symbols: return symbols;
        case TapKeyMode::Letters:
        default: return letters;
    }
}

// "http://" 这类长串标签会超出单键宽度，改用 LVGL 默认小字号；
// 含中文的短标签继续使用 UI 主字体。
static bool label_needs_compact_font(const char *text)
{
    if (text == nullptr) return false;
    const size_t length = strlen(text);
    if (length <= 4U) return false;
    for (size_t index = 0U; index < length; ++index) {
        if (static_cast<unsigned char>(text[index]) >= 0x80U) return false;
    }
    return true;
}

// 三页切换时同步刷新 10 个按键标签（含字体）与选中态。
static void apply_layout(TapTextKeypad *keypad)
{
    if (keypad == nullptr) return;
    const TapKeyDef *defs = tap_key_defs(keypad->mode);
    const char *labels[QUICK_INDEX_KEY_COUNT] = {};
    for (uint8_t index = 0U; index < QUICK_INDEX_KEY_COUNT; ++index) {
        labels[index] = defs[index].label;
    }
    quick_index_keyboard_set_labels(&keypad->keyboard, labels);
    quick_index_keyboard_set_selected(&keypad->keyboard, -1);

    for (uint8_t index = 0U; index < QUICK_INDEX_KEY_COUNT; ++index) {
        lv_obj_t *label = keypad->keyboard.labels[index];
        if (label == nullptr) continue;
        lv_obj_set_style_text_font(
            label,
            label_needs_compact_font(defs[index].label) ? lv_font_default() : font_manager_get_ui_font(),
            0);
    }
}

// 追加输入；超长直接忽略并提示。
static bool input_append(TapTextKeypad *keypad, const char *chunk)
{
    if (keypad == nullptr || keypad->textarea == nullptr ||
        chunk == nullptr || chunk[0] == '\0') {
        return false;
    }
    const char *current = lv_textarea_get_text(keypad->textarea);
    const size_t current_length = current != nullptr ? strlen(current) : 0U;
    const size_t add_length = strlen(chunk);
    if (current_length + add_length > keypad->max_length) {
        char detail[32] = {};
        snprintf(detail, sizeof(detail), "最多 %u 个字符",
            static_cast<unsigned>(keypad->max_length));
        ui_common_show_notice(keypad->length_notice_title, detail);
        return false;
    }

    char text[kTapTextKeypadBufferSize] = {};
    // 逐段 memcpy，避免 snprintf 拼接触发 format-truncation 告警（长度已在上方校验）。
    if (current_length > 0U) {
        memcpy(text, current, current_length);
    }
    memcpy(text + current_length, chunk, add_length + 1U);
    lv_textarea_set_text(keypad->textarea, text);
    lv_textarea_set_cursor_pos(keypad->textarea, LV_TEXTAREA_CURSOR_LAST);
    return true;
}

// 删除末位字符；返回是否真的删掉了字符。
static bool input_delete_last(TapTextKeypad *keypad)
{
    if (keypad == nullptr || keypad->textarea == nullptr) return false;
    const char *current = lv_textarea_get_text(keypad->textarea);
    const size_t length = current != nullptr ? strlen(current) : 0U;
    if (length == 0U) return false;
    size_t keep = length - 1U;
    if (keep > kTapTextKeypadBufferSize - 1U) keep = kTapTextKeypadBufferSize - 1U;
    char text[kTapTextKeypadBufferSize] = {};
    memcpy(text, current, keep);
    text[keep] = '\0';
    lv_textarea_set_text(keypad->textarea, text);
    lv_textarea_set_cursor_pos(keypad->textarea, LV_TEXTAREA_CURSOR_LAST);
    return true;
}

// k9 删除键的长按连续删除。
static void delete_longpress_cb(lv_event_t *event)
{
    if (event == nullptr) return;
    auto *keypad = static_cast<TapTextKeypad *>(lv_event_get_user_data(event));
    if (keypad == nullptr) return;
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_LONG_PRESSED) {
        keypad->delete_longpress = true;
    } else if (code == LV_EVENT_LONG_PRESSED_REPEAT) {
        input_delete_last(keypad);
    } else if (code == LV_EVENT_PRESS_LOST) {
        keypad->delete_longpress = false;
    }
}

static void key_clicked_cb(uint8_t key_index, void *user_data)
{
    auto *keypad = static_cast<TapTextKeypad *>(user_data);
    if (keypad == nullptr || keypad->textarea == nullptr ||
        key_index >= QUICK_INDEX_KEY_COUNT) {
        return;
    }

    const TapKeyDef &def = tap_key_defs(keypad->mode)[key_index];
    if (def.action == TapKeyAction::SwitchMode) {
        // 模式键：字母 -> 数字 -> 符号 -> 字母。
        keypad->mode = keypad->mode == TapKeyMode::Letters ? TapKeyMode::Digits :
            (keypad->mode == TapKeyMode::Digits ? TapKeyMode::Symbols : TapKeyMode::Letters);
        keypad->tap_key = UINT8_MAX;
        keypad->tap_index = 0U;
        apply_layout(keypad);
        return;
    }

    if (def.action == TapKeyAction::Delete) {
        if (keypad->delete_longpress) {
            // 长按期间已经连续删过，抬手时 LVGL 仍会补发一次 CLICKED，这里吞掉。
            keypad->delete_longpress = false;
            return;
        }
        keypad->tap_key = UINT8_MAX;
        input_delete_last(keypad);
        return;
    }

    if (def.insert != nullptr) {
        // ".com"、"http://" 按整串插入。
        keypad->tap_key = UINT8_MAX;
        keypad->tap_index = 0U;
        input_append(keypad, def.insert);
        return;
    }

    const char *chars = def.chars != nullptr ? def.chars : "";
    const size_t count = strlen(chars);
    if (count == 0U) return;
    if (count == 1U) {
        // 单字符键每次点击都直接追加，不做替换。
        keypad->tap_key = UINT8_MAX;
        keypad->tap_index = 0U;
        input_append(keypad, chars);
        return;
    }

    // 多击：窗口内重复点同一键时，先删掉该键上一次写入的字符，再写组内下一个字符。
    const uint32_t now = lv_tick_get();
    uint8_t tap_index = 0U;
    if (keypad->tap_key == key_index &&
        (now - keypad->tap_tick) <= kTapMultiTapWindowMs &&
        input_delete_last(keypad)) {
        tap_index = static_cast<uint8_t>((keypad->tap_index + 1U) % count);
    }
    keypad->tap_key = key_index;
    keypad->tap_index = tap_index;
    keypad->tap_tick = now;
    const char chunk[2] = {chars[tap_index], '\0'};
    input_append(keypad, chunk);
}

} // namespace

bool tap_text_keypad_create(
    TapTextKeypad *keypad,
    lv_obj_t *parent,
    int32_t x,
    int32_t y,
    int32_t width,
    int32_t height,
    lv_obj_t *textarea,
    uint8_t max_length,
    const char *length_notice_title)
{
    if (keypad == nullptr || parent == nullptr || textarea == nullptr) return false;
    *keypad = {};
    keypad->textarea = textarea;
    keypad->length_notice_title =
        length_notice_title != nullptr ? length_notice_title : "输入已达长度上限";
    keypad->max_length = max_length > (kTapTextKeypadBufferSize - 1U)
        ? static_cast<uint8_t>(kTapTextKeypadBufferSize - 1U)
        : max_length;

    if (!quick_index_keyboard_create(
            &keypad->keyboard, parent, x, y, width, height, key_clicked_cb, keypad)) {
        *keypad = {};
        return false;
    }
    // k9（索引 8）删除键：长按连续删除末位字符。
    // LVGL 的事件过滤器只支持"全量或单个事件码"匹配，这里挂全量后在回调内按码分派。
    lv_obj_add_event_cb(keypad->keyboard.buttons[8U], delete_longpress_cb, LV_EVENT_ALL, keypad);
    apply_layout(keypad);
    return true;
}

void tap_text_keypad_reset(TapTextKeypad *keypad)
{
    if (keypad == nullptr) return;
    keypad->tap_key = UINT8_MAX;
    keypad->tap_index = 0U;
    keypad->tap_tick = 0U;
    keypad->delete_longpress = false;
}
