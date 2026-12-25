#pragma once
#include <algorithm>
#include <stdint.h>

// Pure, seek-safe geometry. No wall-clock animation and no wraparound.
struct LyricsMarqueeFrame {
    int32_t offset = 0;
    int32_t highlight = 0;
};
inline LyricsMarqueeFrame lyrics_marquee_frame(int32_t width, int32_t viewport,
    bool timed, bool word_timed, int32_t highlight, uint64_t position,
    uint32_t start, uint32_t end, uint64_t track_end, int32_t boundary_permille = 750)
{
    LyricsMarqueeFrame f{};
    f.highlight = word_timed ? std::clamp<int32_t>(highlight, 0, width) : width;
    const int32_t overflow = std::max<int32_t>(0, width - viewport);
    if (!timed || !overflow || position <= start) return f;
    uint64_t stop = end == UINT32_MAX ? track_end : end;
    if (track_end > start && stop > track_end) stop = track_end;
    if (stop <= start) stop = uint64_t(start) + 4000U; // unknown last-line duration only
    const uint64_t span = stop - start;
    const uint64_t deadline = std::max<uint64_t>(1, span - std::min<uint64_t>(300, span / 5));
    const uint64_t elapsed = std::min(position - start, deadline);
    if (elapsed >= deadline) { f.offset = overflow; return f; }
    // Word timing drives reading position. A final time-based ramp guarantees
    // the tail is visible even when a held note or sparse word tags lag behind.
    if (word_timed) {
        const int32_t by_word = int32_t(int64_t(overflow) * f.highlight / std::max<int32_t>(1, width));
        const uint64_t ramp = deadline * 3 / 4;
        const int32_t by_time = elapsed > ramp ?
            int32_t(uint64_t(overflow) * (elapsed - ramp) / (deadline - ramp)) : 0;
        // boundary_permille 越小，已唱边界越靠左，后面的字越早进屏；
        // 单行宽度受限的页面（频谱/磁带）用它避免唱到还没滚进来。
        const int32_t follow = std::max<int32_t>(0,
            f.highlight - viewport * std::clamp<int32_t>(boundary_permille, 200, 1000) / 1000);
        f.offset = std::clamp<int32_t>(std::max<int32_t>({by_word, by_time, follow}), 0, overflow);
    } else {
        f.offset = int32_t(uint64_t(overflow) * elapsed / deadline);
    }
    return f;
}
