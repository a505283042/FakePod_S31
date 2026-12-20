#!/usr/bin/env python3
"""Check the production time-axis geometry without LVGL or ESP hardware."""
from pathlib import Path
import tempfile
import subprocess
ROOT = Path(__file__).resolve().parents[2]
source = r'''
#include <cassert>
#include <cstdio>
#include "lyrics_marquee_math.h"
int main() {
    auto frame = [](uint64_t pos, bool words=false, int32_t fill=0) {
        return lyrics_marquee_frame(900,408,true,words,fill,pos,1000,6000,0);
    };
    assert(lyrics_marquee_frame(100,408,true,false,0,3000,1000,6000,0).offset==0);
    assert(frame(500).offset==0 && frame(1000).offset==0);
    assert(frame(3000).offset>0 && frame(3000).offset<492);
    assert(frame(5700).offset==492 && frame(5999).offset==492);
    assert(frame(3000).highlight==900);
    puts("PASS short centered, long line reveals tail 300ms early without loop");
    assert(frame(2000,true,0).offset==0 && frame(2000,true,0).highlight==0);
    auto mid=frame(2600,true,450);
    assert(mid.highlight==450 && mid.offset>0);
    assert(frame(5700,true,20).offset==492);
    puts("PASS word progress drives scroll; final ramp guarantees tail");
    assert(frame(3000).offset==frame(3000).offset);
    assert(frame(1300).offset<frame(3000).offset);
    assert(frame(5700).offset==492 && frame(1000).offset==0);
    puts("PASS pause deterministic, bidirectional seek");
    assert(lyrics_marquee_frame(900,408,true,false,0,9700,1000,UINT32_MAX,10000).offset==492);
    assert(lyrics_marquee_frame(900,408,true,false,0,4700,1000,UINT32_MAX,0).offset==492);
    assert(lyrics_marquee_frame(900,408,false,false,0,9700,1000,UINT32_MAX,0).offset==0);
    assert(lyrics_marquee_frame(900,408,true,false,0,1030,1000,1035,0).offset==492);
    puts("PASS last-line duration/fallback, previews static, subsecond line");
}
'''
with tempfile.TemporaryDirectory() as directory:
    p = Path(directory)
    (p/"test.cpp").write_text(source)
    subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-fsanitize=undefined",
                    "-I",str(ROOT/"src/ui/lyrics"),str(p/"test.cpp"),"-o",str(p/"test")],check=True)
    subprocess.run([str(p/"test")],check=True)
