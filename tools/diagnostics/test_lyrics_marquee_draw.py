#!/usr/bin/env python3
"""Compile the actual renderer against narrow LVGL 9 draw API stubs.
Check coordinates, clip split, UTF-8 measurement and invalidation; not pixels."""
from pathlib import Path
import tempfile
import subprocess
ROOT = Path(__file__).resolve().parents[2]
lvgl = r'''
#pragma once
#include <stdint.h>
#include <algorithm>
struct lv_font_t { int line_height=20; void *get_glyph_dsc=(void*)1; };
struct lv_area_t { int32_t x1,y1,x2,y2; };
struct lv_layer_t { lv_area_t _clip_area; };
struct lv_event_t { void *data; lv_layer_t *layer; };
using lv_event_cb_t = void(*)(lv_event_t*);
struct lv_obj_t { int width=100; int height=32; int invalid=0; lv_event_cb_t draw=nullptr,del=nullptr; void *data=nullptr; };
using lv_color_t=uint32_t;
enum {LV_PART_MAIN, LV_LABEL_LONG_CLIP, LV_EVENT_DRAW_MAIN, LV_EVENT_DELETE, LV_OPA_COVER=255, LV_TEXT_ALIGN_LEFT=0, LV_TEXT_FLAG_EXPAND=1};
struct lv_draw_label_dsc_t { const char *text; const lv_font_t *font; int opa,align,flag; lv_color_t color; };
inline lv_font_t test_font;
inline const lv_font_t *lv_obj_get_style_text_font(lv_obj_t*,int) { return &test_font; }
inline int lv_font_get_glyph_width(const lv_font_t*,uint32_t c,uint32_t) { return c>127?20:10; }
inline int lv_obj_get_width(lv_obj_t *o) { return o->width; }
inline void lv_obj_get_coords(lv_obj_t *o,lv_area_t *a) { *a={0,0,o->width-1,o->height-1}; }
inline void lv_label_set_text(lv_obj_t*,const char*) {}
inline void lv_label_set_long_mode(lv_obj_t*,int) {}
inline void lv_obj_add_event_cb(lv_obj_t *o,lv_event_cb_t cb,int code,void *data) { if(code==LV_EVENT_DRAW_MAIN)o->draw=cb;else o->del=cb; o->data=data; }
inline void lv_obj_invalidate(lv_obj_t *o) { ++o->invalid; }
inline void *lv_event_get_user_data(lv_event_t *e) { return e->data; }
inline lv_layer_t *lv_event_get_layer(lv_event_t *e) { return e->layer; }
inline int lv_area_get_width(const lv_area_t *a) { return a->x2-a->x1+1; }
inline int lv_area_get_height(const lv_area_t *a) { return a->y2-a->y1+1; }
inline void lv_draw_label_dsc_init(lv_draw_label_dsc_t *d) { *d={}; }
inline lv_color_t lv_color_hex(uint32_t c) {return c;}
void lv_draw_label(lv_layer_t*,const lv_draw_label_dsc_t*,const lv_area_t*);
'''
area_private = r'''
#pragma once
#include "lvgl.h"
inline bool lv_area_intersect(lv_area_t *o,const lv_area_t *a,const lv_area_t *b) {
    *o={std::max(a->x1,b->x1),std::max(a->y1,b->y1),std::min(a->x2,b->x2),std::min(a->y2,b->y2)};
    return o->x1<=o->x2 && o->y1<=o->y2;
}
'''
test = r'''
#include <cassert>
#include <cstring>
#include <cstdio>
#include <vector>
#include "lyrics_text_layout.h"
struct Draw { lv_area_t clip,area; uint32_t color; };
static std::vector<Draw> draws;
void lv_draw_label(lv_layer_t *l,const lv_draw_label_dsc_t *d,const lv_area_t *a) {
    draws.push_back({l->_clip_area,*a,d->color});
}
int main() {
    lv_obj_t o; LyricsMarquee s;
    lyrics_marquee_bind(s,&o,1,2);
    lv_layer_t layer{{0,0,99,31}}; lv_event_t ev{o.data,&layer};
    lyrics_marquee_static(s,"中文abc");
    o.draw(&ev);
    assert(s.width==70 && draws.size()==1 && draws[0].area.x1==15 && draws[0].color==2);
    assert(layer._clip_area.x1==0 && layer._clip_area.x2==99);
    puts("PASS real renderer short UTF-8 row centered and clip restored");
    draws.clear();
    LyricsWindowLine line={}; line.valid=line.current=line.word_timed=true;
    line.time_ms=1000; line.end_ms=5000;
    strcpy(line.text,"中文abcdefghijklmnopqrst");
    line.completed_utf8_bytes=3; line.active_word_begin=3; line.active_word_end=6;
    line.active_word_progress_permille=500;
    lyrics_marquee_set(s,line,1100,0);
    o.draw(&ev);
    assert(s.width==240 && s.highlight==30 && draws.size()==2);
    assert(draws[0].color==2 && draws[1].color==1);
    assert(draws[0].clip.x2+1==draws[1].clip.x1);
    assert(draws[0].area.x1==draws[1].area.x1);
    int n=o.invalid; lyrics_marquee_set(s,line,1100,0); assert(o.invalid==n);
    lyrics_marquee_set(s,line,4700,0); assert(s.offset==148);
    draws.clear(); o.draw(&ev); assert(draws.back().area.x2==95);
    lyrics_marquee_set(s,line,1000,0); assert(s.offset==0);
    puts("PASS actual draw clip, interpolated glyph width, no pause invalidation, end/seek geometry");
    lyrics_marquee_static(s,"abc\ndef");
    n=o.invalid; lyrics_marquee_static(s,"abc\ndef"); assert(o.invalid==n);
    assert(!strcmp(s.text,"abc def"));
    lyrics_marquee_clear(s); assert(!s.text[0]);
    o.del(&ev); assert(!s.obj);
    puts("PASS phone single line, unchanged text deduplication, clear/delete");
}
'''
with tempfile.TemporaryDirectory() as directory:
    p = Path(directory)
    (p/"font").mkdir(); (p/"freertos").mkdir(); (p/"misc").mkdir()
    (p/"lvgl.h").write_text(lvgl)
    (p/"misc/lv_area_private.h").write_text(area_private)
    (p/"font/font_manager.h").write_text('#pragma once\n#include "lvgl.h"\ninline const lv_font_t *font_manager_get_ui_font(){return &test_font;}\n')
    (p/"freertos/FreeRTOS.h").write_text("#pragma once\nusing TickType_t=unsigned;\n")
    (p/"esp_err.h").write_text("#pragma once\nusing esp_err_t=int;\n#define ESP_OK 0\n")
    (p/"test.cpp").write_text(test)
    lib=ROOT/"src/ui/lyrics"
    subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-fsanitize=undefined",
                   "-I",str(p),"-I",str(lib),str(p/"test.cpp"),str(lib/"lyrics_text_layout.cpp"),
                   "-o",str(p/"test")],check=True)
    subprocess.run([str(p/"test")],check=True)
