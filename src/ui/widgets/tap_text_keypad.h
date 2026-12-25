#pragma once

#include <stdint.h>

#include "lvgl.h"
#include "widgets/quick_index_keyboard.h"

// 三页多击文本键盘（字母 / 数字 / 符号），由曲库搜索的 2x5 自绘键盘承载。
// 时钟 App 的 NTP 服务器输入与设置 App 的 Wi-Fi 密码输入共用这一份实现，
// 避免两处多击/长按/整串插入逻辑分叉。
enum class TapKeyMode : uint8_t {
    Letters = 0,
    Digits,
    Symbols,
};

enum class TapKeyAction : uint8_t {
    Input = 0,   // 输入字符，或整串插入（".com"、"http://"）
    Delete,      // 删除末位字符
    SwitchMode,  // 切换到下一页字符
};

struct TapKeyDef {
    const char *label = "";
    const char *chars = nullptr;   // 多击循环字符集；长度大于 1 时窗口内重复点击切换字符
    const char *insert = nullptr;  // 整串插入，优先于 chars
    TapKeyAction action = TapKeyAction::Input;
};

// 多击判定窗口：同一按键在此窗口内重复点击，依次切换该键上的下一个字符；
// 窗口过期后重新从该键的第一个字符开始（与 T9 打字习惯一致）。
static constexpr uint32_t kTapMultiTapWindowMs = 600U;

// 键盘直接操作的目标文本框最多允许的字符数（不含结尾 '\0'）。
static constexpr uint8_t kTapTextKeypadBufferSize = 128U;

struct TapTextKeypad {
    QuickIndexKeyboard keyboard = {};
    lv_obj_t *textarea = nullptr;
    const char *length_notice_title = "输入已达长度上限";
    uint8_t max_length = 0U;
    TapKeyMode mode = TapKeyMode::Letters;
    uint8_t tap_key = UINT8_MAX;
    uint8_t tap_index = 0U;
    uint32_t tap_tick = 0U;
    // 长按删除期间置位，用于吞掉抬手时 LVGL 补发的那一次 CLICKED。
    bool delete_longpress = false;
};

// 创建键盘。textarea 由调用方创建，键盘只负责向其中追加/删除字符。
// 返回 false 时 keypad 已被清空，调用方不必再处理。
bool tap_text_keypad_create(
    TapTextKeypad *keypad,
    lv_obj_t *parent,
    int32_t x,
    int32_t y,
    int32_t width,
    int32_t height,
    lv_obj_t *textarea,
    uint8_t max_length,
    const char *length_notice_title);

// 清空多击中间状态（保存或切页前调用），不影响输入框已有内容。
void tap_text_keypad_reset(TapTextKeypad *keypad);
