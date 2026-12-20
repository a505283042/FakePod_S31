#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

// 支持 Catalog 外置歌词及当前本地曲目的逐字歌词候选。
// 歌词正文由低优先级 LyricsTask 从 TF 卡增量读取并解析；LVGL 只读取轻量窗口快照。
enum class LyricsLoadState : uint8_t
{
    Idle = 0,
    Loading,
    Ready,
    NoLyrics,
    Unsupported,
    Failed,
};

static constexpr size_t LYRICS_VIEW_WINDOW_LINES = 5U;
static constexpr size_t LYRICS_VIEW_TEXT_BYTES = 192U;
static constexpr size_t LYRICS_MAX_ALTERNATES = 2U;

enum class LyricsDisplayMode : uint8_t
{
    Original = 0, Translation, Romanization, OriginalTranslation,
    OriginalRomanization, All, Alternate1, Alternate2, Count
};
static constexpr uint16_t lyrics_mode_bit(LyricsDisplayMode mode)
{
    return static_cast<uint8_t>(mode) < static_cast<uint8_t>(LyricsDisplayMode::Count)
        ? static_cast<uint16_t>(1U << static_cast<uint8_t>(mode)) : 0U;
}
static constexpr uint8_t LYRICS_USE_DISPLAY_MODE = UINT8_MAX;

struct LyricsWindowLine
{
    bool valid = false;
    bool current = false;
    uint32_t time_ms = 0;
    char text[LYRICS_VIEW_TEXT_BYTES] = {};
    // Only current line has word projection; offsets index normalized UTF-8.
    uint32_t end_ms = UINT32_MAX;
    bool has_explicit_end = false;
    bool word_timed = false;
    uint16_t completed_utf8_bytes = 0;
    uint16_t active_word_begin = 0;
    uint16_t active_word_end = 0;
    uint16_t active_word_progress_permille = 0;
};

struct LyricsWindowSnapshot
{
    LyricsLoadState state = LyricsLoadState::Idle;
    esp_err_t result = ESP_OK;
    uint32_t revision = 0;
    uint32_t catalog_generation = 0;
    uint32_t track_index = UINT32_MAX;
    bool is_nas = false;
    bool unsynced = false; // manual page, no playback-synchronized line
    uint32_t line_count = 0;
    uint32_t current_line_index = UINT32_MAX;
    LyricsWindowLine lines[LYRICS_VIEW_WINDOW_LINES] = {};
    // The format does not necessarily identify the language of simultaneous lines.
    uint8_t alternate_count = 0;
    uint16_t available_modes = 0;
    LyricsDisplayMode preferred_mode = LyricsDisplayMode::Original;
    LyricsDisplayMode effective_mode = LyricsDisplayMode::Original;
};

// Optional current-line companion text; compact views need not allocate this.
struct LyricsWindowExtras
{
    uint8_t count = 0;
    LyricsWindowLine lines[2] = {};
};
bool lyrics_service_set_display_mode(LyricsDisplayMode mode);

// 启动低优先级 LyricsTask。任务平时阻塞等待请求，不参与 AudioTask 热路径。
esp_err_t lyrics_service_start();
bool lyrics_service_is_ready();

// USB MSC 热切换前阻止新歌词读取，并等待已经打开的 LRC 文件安全 fclose。
bool lyrics_service_prepare_storage_handoff(TickType_t timeout_ticks);
void lyrics_service_resume_storage_after_handoff();

// 提交当前 Track 的歌词加载请求。只保留最新请求；迟到结果不会覆盖新 Track。
bool lyrics_service_request_track(uint32_t track_index);

// 根据 AudioStateSnapshot.position_ms 获取当前行前后各两行的只读副本。
// Default follows shared display preference; explicit variant=0/1/2 selects
// original/unnamed alternative without changing that preference.
bool lyrics_service_get_window(uint32_t track_index, uint64_t position_ms,
                               LyricsWindowSnapshot *out_snapshot,
                               uint8_t variant = LYRICS_USE_DISPLAY_MODE,
                               LyricsWindowExtras *extras = nullptr, uint32_t manual_page = 0U);

const char *lyrics_load_state_name_cn(LyricsLoadState state);

