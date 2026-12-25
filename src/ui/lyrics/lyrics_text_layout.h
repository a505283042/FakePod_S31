#pragma once

#include <stddef.h>
#include <stdint.h>

// 按当前界面字体测量 UTF-8 文本宽度。
int32_t lyrics_text_measure_width(const char *text);

// 短句保持单行；超过 max_width 时按实际字形宽度寻找接近中点的断点，最多输出两行。
// 返回 true 表示输出中实际插入了换行；极端超长第二行会在末尾省略。
bool lyrics_text_format_balanced(
    const char *text,
    int32_t max_width,
    char *out,
    size_t out_size);


#include "lvgl.h"
#include "lyrics_service.h"

// One persistent label-sized draw region per row; no child per word.
struct LyricsMarquee {
    lv_obj_t *obj = nullptr;
    const lv_font_t *font = nullptr;
    char text[LYRICS_VIEW_TEXT_BYTES] = {};
    uint32_t base_rgb = 0;
    uint32_t accent_rgb = 0;
    int32_t width = 0, viewport = 0, offset = 0, highlight = 0;
    // 已唱边界在视口里的位置（千分比）：越小越早把后面的字滚进屏幕。
    int32_t boundary_permille = 750;
    uint16_t completed = UINT16_MAX, begin = UINT16_MAX, end = UINT16_MAX;
    int32_t completed_px = 0, begin_px = 0, end_px = 0;
};
void lyrics_marquee_bind(LyricsMarquee &s, lv_obj_t *obj, uint32_t base_rgb, uint32_t accent_rgb);
// 副轨语义会随显示模式变化（同一槽位可能是翻译或罗马音），颜色需要跟着重设。
void lyrics_marquee_set_colors(LyricsMarquee &s, uint32_t base_rgb, uint32_t accent_rgb);
void lyrics_marquee_set(LyricsMarquee &s, const LyricsWindowLine &line,
                        uint64_t position, uint64_t track_end);
void lyrics_marquee_static(LyricsMarquee &s, const char *text);
void lyrics_marquee_clear(LyricsMarquee &s);
