#!/usr/bin/env python3
"""Run actual pure lyrics page layout calculations with a host text-width stub.
This checks vertical bounds, not final LVGL appearance or font metrics.
"""
from pathlib import Path
import tempfile
import subprocess

ROOT=Path(__file__).resolve().parents[2]
ui=(ROOT/"src/ui/lyrics/lyrics_view.cpp").read_text()
def section(a,b):
    i=ui.index(a)
    return ui[i:ui.index(b,i)]
src=r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include "lyrics_service.h"
static int32_t lyrics_text_measure_width(const char *text) {
    return strlen(text)>30 ? 500 : 120;
}
'''+section("static constexpr int32_t LYRICS_LINE_X", "static constexpr uint32_t LYRICS_POLL_MS")+section("struct LyricsLayout", "static lv_obj_t *g_root")+section("static constexpr int32_t kAuxLineHeight", "static lv_timer_t *g_poll_timer")+section("static bool lyrics_view_current_needs_two_lines", "static void lyrics_view_apply_line_role")+r'''
int main() {
    constexpr int header_end=113, footer_begin=410;
    for (auto mode : {LyricsDisplayMode::Original, LyricsDisplayMode::OriginalTranslation,
                      LyricsDisplayMode::OriginalRomanization, LyricsDisplayMode::All}) {
        for (bool wide : {false,true}) {
            LyricsWindowSnapshot w={};
            w.effective_mode=mode;
            w.lines[2].valid=w.lines[2].current=true;
            strcpy(w.lines[2].text,wide?"This line is deliberately too long to fit in one row":"short");
            auto layout=lyrics_view_build_layout(w);
            assert(layout.current_two_lines==wide);
            assert(layout.h[2]==layout.primary_h+layout.aux_slots*kAuxLineHeight);
            size_t top=layout.aux_slots?1:0, bottom=layout.aux_slots?3:4;
            assert(layout.y[top]>=header_end);
            assert(layout.y[bottom]+layout.h[bottom]<=footer_begin);
            for(size_t i=top;i<bottom;++i) assert(layout.y[i]+layout.h[i]<layout.y[i+1]);
            printf("PASS layout mode=%u wide=%u aux=%u top=%ld bottom=%ld\n",
                unsigned(mode),unsigned(wide),unsigned(layout.aux_slots),
                long(layout.y[top]),long(layout.y[bottom]+layout.h[bottom]));
        }
    }
}
'''
with tempfile.TemporaryDirectory() as t:
    p=Path(t)
    (p/"freertos").mkdir()
    (p/"freertos/FreeRTOS.h").write_text("#pragma once\nusing TickType_t=unsigned;\n")
    (p/"esp_err.h").write_text("#pragma once\nusing esp_err_t=int;\n#define ESP_OK 0\n")
    (p/"layout.cpp").write_text("#include <initializer_list>\n"+src)
    subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-I",str(p),
        "-I",str(ROOT/"src/ui/lyrics"),str(p/"layout.cpp"),"-o",str(p/"layout")],check=True)
    subprocess.run([str(p/"layout")],check=True)
