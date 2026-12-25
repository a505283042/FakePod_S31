#include "lyrics_text_layout.h"

#include <limits.h>
#include <string.h>

#include "font/font_manager.h"
#include "lyrics_service.h"
#include "lvgl.h"
// LVGL 9.2 把 lv_area_intersect 收进了 private 头，公开头里不再声明。
#include "misc/lv_area_private.h"

namespace {

static constexpr size_t kFormattedBytes = LYRICS_VIEW_TEXT_BYTES + 8U;

static size_t decode_utf8(const uint8_t *p, uint32_t *codepoint)
{
    if (p == nullptr || codepoint == nullptr || p[0] == 0U) {
        return 0U;
    }
    if (p[0] < 0x80U) {
        *codepoint = p[0];
        return 1U;
    }
    if ((p[0] & 0xE0U) == 0xC0U && p[1] != 0U && (p[1] & 0xC0U) == 0x80U) {
        const uint32_t cp = ((p[0] & 0x1FU) << 6U) | (p[1] & 0x3FU);
        if (cp >= 0x80U) {
            *codepoint = cp;
            return 2U;
        }
    }
    if ((p[0] & 0xF0U) == 0xE0U && p[1] != 0U && p[2] != 0U &&
        (p[1] & 0xC0U) == 0x80U && (p[2] & 0xC0U) == 0x80U) {
        const uint32_t cp = ((p[0] & 0x0FU) << 12U) |
            ((p[1] & 0x3FU) << 6U) | (p[2] & 0x3FU);
        if (cp >= 0x800U && !(cp >= 0xD800U && cp <= 0xDFFFU)) {
            *codepoint = cp;
            return 3U;
        }
    }
    if ((p[0] & 0xF8U) == 0xF0U && p[1] != 0U && p[2] != 0U && p[3] != 0U &&
        (p[1] & 0xC0U) == 0x80U && (p[2] & 0xC0U) == 0x80U && (p[3] & 0xC0U) == 0x80U) {
        const uint32_t cp = ((p[0] & 0x07U) << 18U) |
            ((p[1] & 0x3FU) << 12U) | ((p[2] & 0x3FU) << 6U) | (p[3] & 0x3FU);
        if (cp >= 0x10000U && cp <= 0x10FFFFU) {
            *codepoint = cp;
            return 4U;
        }
    }
    return 0U;
}

static int32_t measure_text_range(const char *begin, const char *end)
{
    if (begin == nullptr || end == nullptr || begin >= end) {
        return 0;
    }
    const lv_font_t *font = font_manager_get_ui_font();
    if (font == nullptr || font->get_glyph_dsc == nullptr) {
        return static_cast<int32_t>(end - begin) * 12;
    }

    int32_t width = 0;
    const uint8_t *p = reinterpret_cast<const uint8_t *>(begin);
    const uint8_t *limit = reinterpret_cast<const uint8_t *>(end);
    while (p < limit && *p != 0U) {
        uint32_t cp = 0U;
        const size_t used = decode_utf8(p, &cp);
        if (used == 0U || p + used > limit) {
            ++p;
            continue;
        }
        uint32_t next_cp = 0U;
        if (p + used < limit) {
            decode_utf8(p + used, &next_cp);
        }
        width += static_cast<int32_t>(lv_font_get_glyph_width(font, cp, next_cp));
        p += used;
    }
    return width;
}

static bool is_ascii_space(uint32_t cp)
{
    return cp == ' ' || cp == '\t';
}

static bool is_latin_word_codepoint(uint32_t cp)
{
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
        (cp >= '0' && cp <= '9')) {
        return true;
    }
    if ((cp >= 0x00C0U && cp <= 0x02AFU) && cp != 0x00D7U && cp != 0x00F7U) {
        return true;
    }
    return cp == '\'' || cp == '-' || cp == 0x2010U || cp == 0x2011U || cp == 0x2019U;
}

static bool is_preferred_break_after(uint32_t cp)
{
    switch (cp) {
        case ',': case '.': case '!': case '?': case ';': case ':':
        case 0x3001U: // 、
        case 0x3002U: // 。
        case 0xFF0CU: // ，
        case 0xFF0EU: // ．
        case 0xFF01U: // ！
        case 0xFF1FU: // ？
        case 0xFF1BU: // ；
        case 0xFF1AU: // ：
            return true;
        default:
            return false;
    }
}

static bool is_bad_second_line_start(uint32_t cp)
{
    switch (cp) {
        case ',': case '.': case '!': case '?': case ';': case ':':
        case ')': case ']': case '}':
        case 0x3001U: case 0x3002U:
        case 0xFF0CU: case 0xFF0EU: case 0xFF01U: case 0xFF1FU:
        case 0xFF1BU: case 0xFF1AU:
        case 0xFF09U: // ）
        case 0x3011U: // 】
        case 0x300BU: // 》
        case 0x300DU: // 」
        case 0x300FU: // 』
            return true;
        default:
            return false;
    }
}

static size_t copy_trimmed_range(
    char *out,
    size_t out_size,
    const char *begin,
    const char *end)
{
    if (out == nullptr || out_size == 0U || begin == nullptr || end == nullptr || begin >= end) {
        if (out != nullptr && out_size > 0U) {
            out[0] = '\0';
        }
        return 0U;
    }
    while (begin < end && (*begin == ' ' || *begin == '\t')) {
        ++begin;
    }
    while (end > begin && (end[-1] == ' ' || end[-1] == '\t')) {
        --end;
    }
    const size_t bytes = static_cast<size_t>(end - begin);
    const size_t copy_bytes = bytes < out_size - 1U ? bytes : out_size - 1U;
    memcpy(out, begin, copy_bytes);
    out[copy_bytes] = '\0';
    return copy_bytes;
}

static void copy_text(char *out, size_t out_size, const char *text)
{
    if (out == nullptr || out_size == 0U) {
        return;
    }
    if (text == nullptr) {
        out[0] = '\0';
        return;
    }
    const size_t bytes = strnlen(text, out_size - 1U);
    memcpy(out, text, bytes);
    out[bytes] = '\0';
}

static void truncate_to_width(char *text, size_t text_size, int32_t max_width)
{
    if (text == nullptr || text_size == 0U || text[0] == '\0' ||
        lyrics_text_measure_width(text) <= max_width) {
        return;
    }

    constexpr char suffix[] = "...";
    const int32_t suffix_width = lyrics_text_measure_width(suffix);
    const int32_t content_limit = max_width > suffix_width ? max_width - suffix_width : max_width;
    const char *begin = text;
    const char *p = text;
    const char *best_end = text;
    while (*p != '\0') {
        uint32_t cp = 0U;
        const size_t used = decode_utf8(reinterpret_cast<const uint8_t *>(p), &cp);
        if (used == 0U) {
            ++p;
            continue;
        }
        const char *candidate_end = p + used;
        if (measure_text_range(begin, candidate_end) > content_limit) {
            break;
        }
        best_end = candidate_end;
        p = candidate_end;
    }

    char tmp[kFormattedBytes] = {};
    const size_t kept = copy_trimmed_range(tmp, sizeof(tmp), begin, best_end);
    if (kept + sizeof(suffix) <= sizeof(tmp)) {
        memcpy(tmp + kept, suffix, sizeof(suffix));
    }
    copy_text(text, text_size, tmp);
}

} // namespace

int32_t lyrics_text_measure_width(const char *text)
{
    if (text == nullptr || text[0] == '\0') {
        return 0;
    }
    return measure_text_range(text, text + strlen(text));
}

bool lyrics_text_format_balanced(
    const char *text,
    int32_t max_width,
    char *out,
    size_t out_size)
{
    if (out == nullptr || out_size == 0U) {
        return false;
    }
    out[0] = '\0';
    if (text == nullptr || text[0] == '\0') {
        return false;
    }

    const size_t total_bytes = strlen(text);
    const char *text_end = text + total_bytes;
    if (lyrics_text_measure_width(text) <= max_width) {
        copy_text(out, out_size, text);
        return false;
    }

    struct BreakChoice {
        const char *first_end = nullptr;
        const char *second_begin = nullptr;
        int32_t score = INT32_MAX;
        bool both_fit = false;
    } best_safe, best_hard;

    const char *p = text;
    while (p < text_end && *p != '\0') {
        uint32_t cp = 0U;
        const size_t used = decode_utf8(reinterpret_cast<const uint8_t *>(p), &cp);
        if (used == 0U) {
            ++p;
            continue;
        }
        const char *after = p + used;
        if (after >= text_end) {
            break;
        }

        const char *first_end = after;
        const char *second_begin = after;
        bool preferred = is_preferred_break_after(cp);
        if (is_ascii_space(cp)) {
            first_end = p;
            second_begin = after;
            preferred = true;
            while (second_begin < text_end && (*second_begin == ' ' || *second_begin == '\t')) {
                ++second_begin;
            }
        }
        if (first_end <= text || second_begin >= text_end) {
            p = after;
            continue;
        }

        uint32_t second_cp = 0U;
        decode_utf8(reinterpret_cast<const uint8_t *>(second_begin), &second_cp);
        const bool splits_latin_word =
            is_latin_word_codepoint(cp) && is_latin_word_codepoint(second_cp);
        const int32_t first_w = measure_text_range(text, first_end);
        const int32_t second_w = measure_text_range(second_begin, text_end);
        const bool first_fit = first_w <= max_width;
        const bool both_fit = first_fit && second_w <= max_width;
        if (!both_fit && !first_fit) {
            p = after;
            continue;
        }

        const int32_t imbalance = first_w > second_w ? first_w - second_w : second_w - first_w;
        int32_t score = both_fit ? imbalance : (max_width - first_w);
        if (preferred) {
            score -= 18;
        }
        if (is_bad_second_line_start(second_cp)) {
            score += 80;
        }

        // 英文/拉丁单词内部的断点只作为最后兜底；只要存在空格、标点、
        // 中英文边界或中文字符边界，就绝不从单词中间拆开。
        BreakChoice &candidate = splits_latin_word ? best_hard : best_safe;
        if ((both_fit && !candidate.both_fit) ||
            (both_fit == candidate.both_fit && score < candidate.score)) {
            candidate.first_end = first_end;
            candidate.second_begin = second_begin;
            candidate.score = score;
            candidate.both_fit = both_fit;
        }
        p = after;
    }

    const BreakChoice &best =
        best_safe.first_end != nullptr ? best_safe : best_hard;
    if (best.first_end == nullptr || best.second_begin == nullptr) {
        copy_text(out, out_size, text);
        return false;
    }

    char first[kFormattedBytes] = {};
    char second[kFormattedBytes] = {};
    copy_trimmed_range(first, sizeof(first), text, best.first_end);
    copy_trimmed_range(second, sizeof(second), best.second_begin, text_end);
    truncate_to_width(second, sizeof(second), max_width);

    const size_t first_bytes = strlen(first);
    const size_t second_bytes = strlen(second);
    if (first_bytes + second_bytes + 2U > out_size) {
        copy_text(out, out_size, text);
        return false;
    }
    memcpy(out, first, first_bytes);
    out[first_bytes] = '\n';
    memcpy(out + first_bytes + 1U, second, second_bytes + 1U);
    return true;
}


#include "lyrics_marquee_math.h"

namespace {
constexpr int32_t kMarqueeInset = 4;

int32_t marquee_prefix(const LyricsMarquee &s, size_t bytes)
{
    const size_t len = strlen(s.text);
    const auto *p = reinterpret_cast<const uint8_t *>(s.text);
    size_t i = 0;
    int32_t width = 0;
    bytes = std::min(bytes, len);
    while (i < bytes) {
        uint32_t cp = 0, next = 0;
        const size_t n = decode_utf8(p+i, &cp);
        if (!n || i+n > bytes) break;
        if (i+n < len) decode_utf8(p+i+n, &next);
        width += s.font ? lv_font_get_glyph_width(s.font, cp, next) : 12;
        i += n;
    }
    return width;
}

void marquee_draw(lv_event_t *event)
{
    auto *s = static_cast<LyricsMarquee *>(lv_event_get_user_data(event));
    if (!s || !s->obj || !s->font || !s->text[0]) return;
    lv_layer_t *layer = lv_event_get_layer(event);
    if (!layer) return;
    lv_area_t viewport;
    lv_obj_get_coords(s->obj, &viewport);
    viewport.x1 += kMarqueeInset;
    viewport.x2 -= kMarqueeInset;
    const lv_area_t saved = layer->_clip_area;
    lv_area_t clip;
    if (!lv_area_intersect(&clip, &viewport, &saved)) return;
    const int32_t vw = lv_area_get_width(&viewport);
    const int32_t x = viewport.x1 + std::max<int32_t>(0, (vw - s->width) / 2) - s->offset;
    const int32_t y = viewport.y1 + std::max<int32_t>(0, (lv_area_get_height(&viewport) -
        int32_t(s->font->line_height)) / 2);
    const lv_area_t area = {x, y, x + std::max<int32_t>(1, s->width) - 1, y + s->font->line_height - 1};
    if (!lv_area_intersect(&clip, &clip, &area)) return;
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.text = s->text;
    dsc.font = s->font;
    dsc.opa = LV_OPA_COVER;
    dsc.align = LV_TEXT_ALIGN_LEFT;
    dsc.flag = LV_TEXT_FLAG_EXPAND;
    // Split into disjoint clipped draws. Glyphs keep their original kerning
    // and position even while the active word boundary moves across a glyph.
    const int32_t boundary = x + s->highlight;
    if (clip.x1 < boundary) {
        layer->_clip_area = clip;
        layer->_clip_area.x2 = std::min(clip.x2, boundary - 1);
        dsc.color = lv_color_hex(s->accent_rgb);
        lv_draw_label(layer, &dsc, &area);
    }
    if (clip.x2 >= boundary) {
        layer->_clip_area = clip;
        layer->_clip_area.x1 = std::max(clip.x1, boundary);
        dsc.color = lv_color_hex(s->base_rgb);
        lv_draw_label(layer, &dsc, &area);
    }
    layer->_clip_area = saved;
}

static bool marquee_update_text(LyricsMarquee &s, const char *text)
{
    if (!s.obj) return false;
    const auto *font = lv_obj_get_style_text_font(s.obj, LV_PART_MAIN);
    const int32_t viewport = std::max<int32_t>(1, lv_obj_get_width(s.obj) - 2*kMarqueeInset);
    char normalized[sizeof(s.text)] = {};
    size_t n = std::min(strlen(text), sizeof(normalized)-1);
    while (n && (static_cast<unsigned char>(text[n]) & 0xc0U) == 0x80U) --n;
    memcpy(normalized,text,n);
    // AVRCP titles can contain newline delimiters, unlike parsed LRC rows.
    for (char *p = normalized; *p; ++p) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    const bool text_changed = strcmp(s.text, normalized) != 0;
    const bool changed = text_changed || font != s.font || viewport != s.viewport;
    if (text_changed) memcpy(s.text,normalized,n+1);
    if (changed) {
        s.font = font;
        s.viewport = viewport;
        s.width = marquee_prefix(s, strlen(s.text));
        s.completed = s.begin = s.end = UINT16_MAX;
    }
    return changed;
}
}

void lyrics_marquee_bind(LyricsMarquee &s, lv_obj_t *obj, uint32_t base_rgb, uint32_t accent_rgb)
{
    if (!obj || s.obj == obj) return;
    s = {};
    s.obj = obj;
    s.base_rgb = base_rgb;
    s.accent_rgb = accent_rgb;
    lv_label_set_text(obj, "");
    lv_label_set_long_mode(obj, LV_LABEL_LONG_CLIP);
    lv_obj_add_event_cb(obj, marquee_draw, LV_EVENT_DRAW_MAIN, &s);
    lv_obj_add_event_cb(obj, [](lv_event_t *e) {
        static_cast<LyricsMarquee *>(lv_event_get_user_data(e))->obj = nullptr;
    }, LV_EVENT_DELETE, &s);
}

void lyrics_marquee_set_colors(LyricsMarquee &s, uint32_t base_rgb, uint32_t accent_rgb)
{
    if (s.base_rgb == base_rgb && s.accent_rgb == accent_rgb) return;
    s.base_rgb = base_rgb;
    s.accent_rgb = accent_rgb;
    if (s.obj) lv_obj_invalidate(s.obj);
}

void lyrics_marquee_set(LyricsMarquee &s, const LyricsWindowLine &line,
                        uint64_t position, uint64_t track_end)
{
    if (!s.obj) return;
    const bool changed = marquee_update_text(s, line.valid ? line.text : "");
    int32_t fill = 0;
    if (line.current && line.word_timed) {
        if (s.completed != line.completed_utf8_bytes) {
            s.completed = line.completed_utf8_bytes;
            s.completed_px = marquee_prefix(s, s.completed);
        }
        if (s.begin != line.active_word_begin || s.end != line.active_word_end) {
            s.begin = line.active_word_begin;
            s.end = line.active_word_end;
            s.begin_px = marquee_prefix(s,s.begin);
            s.end_px = marquee_prefix(s,s.end);
        }
        fill = std::max(s.completed_px, s.begin_px +
            (s.end_px - s.begin_px) * int32_t(line.active_word_progress_permille) / 1000);
    }
    auto frame = lyrics_marquee_frame(s.width,s.viewport,line.valid && line.current,
        line.current && line.word_timed,fill,position,line.time_ms,line.end_ms,track_end,
        s.boundary_permille);
    if (changed || frame.offset != s.offset || frame.highlight != s.highlight) {
        s.offset = frame.offset;
        s.highlight = frame.highlight;
        lv_obj_invalidate(s.obj);
    }
}

void lyrics_marquee_static(LyricsMarquee &s, const char *text)
{
    if (!s.obj) return;
    const bool changed = marquee_update_text(s, text ? text : "");
    if (changed || s.offset || s.highlight != s.width) {
        s.offset = 0;
        s.highlight = s.width;
        lv_obj_invalidate(s.obj);
    }
}
void lyrics_marquee_clear(LyricsMarquee &s) { lyrics_marquee_static(s, ""); }
