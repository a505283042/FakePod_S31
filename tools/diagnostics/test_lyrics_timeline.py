#!/usr/bin/env python3
"""Compile the actual lyrics parser/projection + TextEncoding on a host.
ESP/FreeRTOS interfaces are stubbed; this is not a device playback test.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
service = (ROOT / "src/ui/lyrics/lyrics_service.cpp").read_text()
def section(a, b):
    i = service.index(a)
    return service[i:service.index(b, i)]

prefix = r'''
#include <algorithm>
#include <new>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>
#include "esp_heap_caps.h"
#include "lyrics_service.h"
#include "text_encoding.h"
static unsigned alloc_calls = 0, fail_at = 0;
static std::unordered_set<void*> live;
void *heap_caps_malloc(size_t n, unsigned caps) {
    assert(caps & MALLOC_CAP_SPIRAM);
    ++alloc_calls;
    if (alloc_calls == fail_at) return nullptr;
    void *p = malloc(n);
    if (p) live.insert(p);
    return p;
}
void heap_caps_free(void *p) {
    if (p) { assert(live.erase(p) == 1); free(p); }
}
#define ESP_LOGI(...) ((void)0)
'''
tests = r'''
static LyricsDocument parse(const std::string &s) {
    LyricsDocument d = {};
    assert(lyrics_parse_utf8_lrc(s.data(), s.size(), &d) == ESP_OK);
    return d;
}
static const char *text(const LyricsDocument &d, uint32_t i) {
    return d.text_pool + lyrics_group_row(d,i).text_off;
}
static void release(LyricsDocument &d) {
    lyrics_document_release(&d);
    assert(live.empty());
}
static LyricsWindowLine at(const LyricsDocument &d, uint32_t i, uint64_t ms) {
    LyricsWindowLine line = {};
    lyrics_copy_utf8(line.text, sizeof(line.text), text(d,i));
    lyrics_project_words(d, lyrics_group_row(d,i), ms, &line);
    return line;
}
static LyricsDocument parse_sub(std::string s, LyricsFormat fmt) {
    LyricsDocument d={};
    assert(lyrics_parse_lrc(s.data(),s.size(),&d,fmt)==ESP_OK);
    return d;
}
static LyricsWindowLine current_sub(const LyricsDocument &d,uint64_t pos) {
    LyricsWindowSnapshot snap={};
    lyrics_build_window(d,pos,LyricsDisplayMode::Original,LYRICS_USE_DISPLAY_MODE,&snap,nullptr);
    return snap.lines[2];
}
static const char *ass_header="[Script Info]\nTitle: test\n[Events]\n"
    "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";

static LyricsDocument parse_emb(std::string raw,bool id3=false,bool unsync=false,bool synced=false) {
    LyricsDocument d={};
    assert(lyrics_parse_embedded(raw.data(),raw.size(),id3,unsync,synced,&d)==ESP_OK);
    return d;
}
static std::string uslt(uint8_t enc,std::string text) {
    std::string s(1,char(enc)); s+="eng"; s+='\0';
    if (enc==1||enc==2) s+='\0';
    return s+text;
}
static void sylt_entry(std::string &raw,const std::string &t,uint32_t ms) {
    raw+=t; raw+='\0';
    for(int shift=24;shift>=0;shift-=8) raw+=char(ms>>shift);
}

int main() {
    {
        auto d = parse("[offset:100]\n[00:12.00][00:20.000]hello &amp; world\n[00:10.00]先\n");
        assert(d.line_count == 3 && d.row_count == 3 && d.word_count == 0);
        assert(lyrics_group_row(d,0).time_ms == 10100);
        assert(lyrics_group_row(d,1).time_ms == 12100);
        assert(!strcmp(text(d,1), "hello & world"));
        assert(!strcmp(text(d,2), "hello & world"));
        release(d); puts("PASS ordinary LRC / repeats / offset / entities");
    }
    {
        auto d = parse("[00:12.00]晚[00:12.30]风[00:12.80]\n[00:15.000]next\n");
        assert(d.line_count == 2 && d.word_count == 2 && !strcmp(text(d,0),"晚风"));
        auto w = at(d,0,12450);
        assert(w.word_timed && w.completed_utf8_bytes == 3 && w.active_word_begin == 3 &&
               w.active_word_end == 6 && w.active_word_progress_permille == 300);
        auto back = at(d,0,12150);
        assert(back.active_word_progress_permille == 500 && !back.completed_utf8_bytes);
        release(d); puts("PASS square word LRC / forward and backward seek");
    }
    {
        auto d = parse("[00:12.00]<00:12.00>Good <00:12.50>night<00:13.00>\n");
        assert(!strcmp(text(d,0),"Good night"));
        assert(d.word_count == 2 && d.words[0].end_byte == 5);
        auto w = at(d,0,12750);
        assert(w.completed_utf8_bytes == 5 && w.active_word_progress_permille == 500);
        release(d); puts("PASS enhanced ESLyric / word spacing / terminal marker");
    }
    {
        auto d = parse("[12000,1000](12000,300,0)晚(12400,500,0)风\n");
        assert(!strcmp(text(d,0),"晚风") && d.word_count == 2);
        assert(at(d,0,12350).completed_utf8_bytes == 3 && at(d,0,12350).active_word_end == 0);
        assert(at(d,0,12650).active_word_progress_permille == 500);
        release(d); puts("PASS YRC / explicit gap");
    }
    {
        auto d = parse("[12000,1000]晚(12000,300)风(12400,500)\n");
        assert(!strcmp(text(d,0),"晚风") && d.word_count == 2);
        assert(at(d,0,12650).active_word_progress_permille == 500);
        release(d); puts("PASS plaintext QRC");
    }
    {
        auto d = parse("[00:12.00]<00:12.00>星<00:12.50>\n[00:12.00]Star\n[00:12.00]Hoshi\n[00:12.00]Star\n[00:13.00]次\n");
        assert(d.line_count == 2 && d.row_count == 4 && d.groups);
        assert(!strcmp(text(d,0),"星"));
        assert(!strcmp(d.text_pool + d.lines[1].text_off,"Star"));
        assert(!strcmp(d.text_pool + d.lines[2].text_off,"Hoshi"));
        assert(lyrics_group_first(d,1)==3);
        release(d); puts("PASS simultaneous independent variants");
    }
    {
        auto d = parse("[offset:-500]\n[00:00.200]<00:00.200>A<00:00.800>B<00:01.000>\n");
        assert(lyrics_group_row(d,0).time_ms == 0);
        assert(at(d,0,0).active_word_progress_permille == 500);
        release(d); puts("PASS negative offset across playback origin");
    }
    {
        auto d = parse("[00:10.00]<00:11.00>坏<00:10.50>轴<00:12.00>\n");
        assert(d.word_count == 0 && !strcmp(text(d,0),"坏轴"));
        release(d); puts("PASS invalid word ordering degrades to line");
    }
    {
        auto d = parse("[42949672960:00.00]bad\n[00:15.00]ok\n");
        assert(d.line_count == 1 && !strcmp(text(d,0),"ok"));
        release(d); puts("PASS overflow rejected");
    }
    {
        std::string s = "[00:00.00]";
        for (int i = 0; i < 80; ++i) s += "星";
        auto d = parse(s);
        auto w = at(d,0,0);
        assert(strlen(w.text) == 189);
        release(d); puts("PASS UTF-8 truncation");
    }
    {
        alloc_calls = 0; fail_at = 3;
        auto d = parse("[00:12.00]<00:12.00>A<00:13.00>\n");
        assert(!d.words && !d.word_count && !strcmp(text(d,0),"A"));
        release(d);
        alloc_calls = 0; fail_at = 1;
        LyricsDocument bad = {};
        const char *lrc = "[00:10.00]hello";
        assert(lyrics_parse_utf8_lrc(lrc,strlen(lrc),&bad) == ESP_ERR_NO_MEM);
        assert(live.empty());
        fail_at = 0; puts("PASS allocation failures / release");
    }
    {
        alloc_calls = 0; fail_at = 3; // plain line allocations rows, pool, groups
        auto d = parse("[00:01.00]A\n[00:01.00]B\n");
        assert(d.line_count == 1 && d.row_count == 1 && !d.groups);
        release(d); fail_at = 0; puts("PASS group index allocation fallback");
    }
    {
        std::string str = "[00:10.00]";
        str += "\xd0\xc7"; // GBK 星
        LyricsDocument d = {};
        assert(lyrics_parse_lrc(str.data(),str.size(),&d)==ESP_OK);
        assert(!strcmp(text(d,0),"星"));
        release(d);
        std::string utf16 = "\xff\xfe";
        for (char c : std::string("[00:10.00]A")) { utf16 += c; utf16 += '\0'; }
        assert(lyrics_parse_lrc(utf16.data(),utf16.size(),&d)==ESP_OK);
        assert(!strcmp(text(d,0),"A"));
        release(d); puts("PASS actual GBK / UTF-16LE conversion");
    }
    {
        auto d = parse("[tool:LDDC test]\n[00:10.00]Hoshi\n[00:10.00]<00:10.00>星<00:11.00>\n[00:10.00]Star\n[00:12.00]次\n");
        LyricsWindowSnapshot snap = {};
        LyricsWindowExtras extras = {};
        lyrics_build_window(d,10500,LyricsDisplayMode::All,LYRICS_USE_DISPLAY_MODE,&snap,&extras);
        assert(!strcmp(snap.lines[2].text,"星") && snap.lines[2].word_timed &&
               snap.lines[2].active_word_progress_permille == 500);
        assert(extras.count == 2 && !strcmp(extras.lines[0].text,"Star") && !strcmp(extras.lines[1].text,"Hoshi"));
        snap = {}; extras = {};
        lyrics_build_window(d,10500,LyricsDisplayMode::Romanization,LYRICS_USE_DISPLAY_MODE,&snap,&extras);
        assert(!strcmp(snap.lines[2].text,"Hoshi") && !snap.lines[2].word_timed);
        snap = {}; extras = {};
        lyrics_build_window(d,12000,LyricsDisplayMode::All,LYRICS_USE_DISPLAY_MODE,&snap,&extras);
        assert(!strcmp(snap.lines[2].text,"次") && extras.count == 0);
        release(d); puts("PASS LDDC default triple / partial lines / all and roman modes");
    }
    {
        auto d = parse("[fakepod:orig,ts]\n[00:01.00]A\n[00:01.00]译\n[00:03.00]B\n");
        LyricsWindowSnapshot snap = {};
        lyrics_build_window(d,1000,LyricsDisplayMode::Translation,LYRICS_USE_DISPLAY_MODE,&snap,nullptr);
        assert(!strcmp(snap.lines[2].text,"译"));
        assert(!(snap.available_modes & lyrics_mode_bit(LyricsDisplayMode::Romanization)));
        snap = {};
        lyrics_build_window(d,1000,LyricsDisplayMode::All,LYRICS_USE_DISPLAY_MODE,&snap,nullptr);
        assert(snap.effective_mode == LyricsDisplayMode::OriginalTranslation);
        release(d); puts("PASS explicit combined track declaration and partial availability");
    }
    {
        auto d = parse("[00:01.00]A\n[00:01.00]B\n");
        LyricsWindowSnapshot snap = {};
        lyrics_build_window(d,1000,LyricsDisplayMode::Translation,LYRICS_USE_DISPLAY_MODE,&snap,nullptr);
        assert(snap.effective_mode == LyricsDisplayMode::Original);
        assert(snap.available_modes & lyrics_mode_bit(LyricsDisplayMode::Alternate1));
        assert(!(snap.available_modes & lyrics_mode_bit(LyricsDisplayMode::Translation)));
        snap = {};
        lyrics_build_window(d,1000,LyricsDisplayMode::Alternate1,LYRICS_USE_DISPLAY_MODE,&snap,nullptr);
        assert(!strcmp(snap.lines[2].text,"B"));
        release(d); puts("PASS ambiguous groups retain neutral alternate");
    }
    {
        auto d = parse("[00:10.000]A\n[00:12.000]B\n[00:15.000]C\n");
        auto trans = parse("[00:10.200]译甲\n[00:15.050]译丙\n");
        auto roma = parse("[00:10.000]<00:10.000>Roma<00:11.000>\n");
        d.translation = static_cast<LyricsDocument *>(lyrics_psram_alloc(sizeof(LyricsDocument)));
        d.romanization = static_cast<LyricsDocument *>(lyrics_psram_alloc(sizeof(LyricsDocument)));
        assert(d.translation && d.romanization);
        new (d.translation) LyricsDocument(trans);
        new (d.romanization) LyricsDocument(roma);
        LyricsWindowSnapshot snap = {};
        LyricsWindowExtras extras = {};
        lyrics_build_window(d,10500,LyricsDisplayMode::All,LYRICS_USE_DISPLAY_MODE,&snap,&extras);
        assert(extras.count == 2 && !strcmp(extras.lines[0].text,"译甲") && !strcmp(extras.lines[1].text,"Roma"));
        snap = {}; extras = {};
        lyrics_build_window(d,12000,LyricsDisplayMode::All,LYRICS_USE_DISPLAY_MODE,&snap,&extras);
        assert(!strcmp(snap.lines[2].text,"B") && extras.count == 0); // never repeat previous translation
        snap = {}; extras = {};
        lyrics_build_window(d,15200,LyricsDisplayMode::Translation,LYRICS_USE_DISPLAY_MODE,&snap,&extras);
        assert(snap.current_line_index == 1 && !strcmp(snap.lines[2].text,"译丙"));
        snap = {}; extras = {};
        lyrics_build_window(d,10300,LyricsDisplayMode::Translation,LYRICS_USE_DISPLAY_MODE,&snap,&extras);
        assert(snap.current_line_index == 0 && !strcmp(snap.lines[2].text,"译甲"));
        release(d); puts("PASS independent sidecars / nearest alignment / seek / ownership release");
    }

    {
        auto d = parse("[tool:LDDC test]\n[00:01.00]<00:01.00>A<00:01.50>B<00:02.00>\n[00:01.00]<00:01.00>译<00:02.00>\n");
        assert(lyrics_available_modes(d)&lyrics_mode_bit(LyricsDisplayMode::Translation));
        release(d);
        d = parse("[tool:LDDC test]\n[00:01.00]A\n[00:01.00]B\n");
        assert(!(lyrics_available_modes(d)&lyrics_mode_bit(LyricsDisplayMode::Translation)));
        release(d); puts("PASS LDDC paired timing evidence vs ambiguous pair");
    }
    {
        auto d = parse("[00:10.00]<00:10.00>one <00:11.00>two<00:12.00>\n[00:15.00]next\n");
        LyricsWindowSnapshot snap = {};
        lyrics_build_window(d,11500,LyricsDisplayMode::Original,LYRICS_USE_DISPLAY_MODE,&snap,nullptr);
        assert(snap.lines[2].current && snap.lines[2].word_timed);
        assert(snap.lines[2].end_ms == 12000 && snap.lines[2].has_explicit_end);
        assert(snap.lines[2].active_word_progress_permille == 500);
        release(d); puts("PASS timed line deadline uses last word end before next line");
    }
    {
        auto d = parse("[00:10.00]original\n[00:14.00]next\n");
        auto extra = parse("[00:10.00]<00:10.00>trans <00:11.00>late<00:12.00>\n[00:20.00]later\n");
        d.translation = lyrics_take_optional_document(&extra);
        LyricsWindowSnapshot snap = {};
        LyricsWindowExtras extras = {};
        lyrics_build_window(d,11500,LyricsDisplayMode::All,LYRICS_USE_DISPLAY_MODE,&snap,&extras);
        assert(!snap.lines[2].word_timed && snap.lines[2].end_ms == 14000);
        assert(extras.count == 1 && extras.lines[0].word_timed);
        assert(extras.lines[0].end_ms == 12000 && extras.lines[0].active_word_progress_permille == 500);
        release(d); puts("PASS companion follows independent timed words");
    }
    {
        auto d = parse("[00:01.00]A\n");
        auto extra = parse("[00:01.00]B\n");
        fail_at = alloc_calls+1;
        assert(lyrics_take_optional_document(&extra) == nullptr);
        fail_at = 0;
        assert(!extra.lines && !extra.text_pool && !d.translation);
        assert(!strcmp(text(d,0),"A"));
        release(d); puts("PASS optional language ownership allocation failure preserves primary");
    }

    {
        auto d=parse_sub("1\r\n00:00:01,000 --> 00:00:03,500 X1:0 X2:20\r\n<i>Hello &amp; world</i>\r\n第二行<br>尾\r\n\r\n"
            "2\r\n00:00:05,000 --> 00:00:06,030\r\nNext\r\n",LyricsFormat::Srt);
        assert(d.line_count==2 && d.explicit_gaps && d.word_count==0);
        assert(!strcmp(text(d,0),"Hello & world 第二行 尾"));
        assert(!current_sub(d,999).valid);
        auto cur=current_sub(d,1000);
        assert(cur.valid && cur.current && cur.end_ms==3500 && cur.has_explicit_end);
        assert(!current_sub(d,3500).valid && !current_sub(d,4999).valid);
        assert(current_sub(d,5000).current && !strcmp(current_sub(d,5000).text,"Next"));
        assert(!current_sub(d,6030).valid && current_sub(d,2500).current);
        release(d); puts("PASS SRT CRLF/multiline/entity/style/coordinates/exact cue gaps/backward SEEK");
    }
    {
        auto s=std::string(ass_header)+
            "Comment: 0,0:00:00.00,0:00:00.20,Default,,0,0,0,,not lyric\n"
            "Dialogue: 0,0:00:02.00,0:00:06.00,Default,,0,0,0,,{\\an8}{\\k50}渡{\\kf100}口{\\ko50} test, comma\\Nline\n";
        auto d=parse_sub(s,LyricsFormat::Ass);
        assert(d.line_count==1 && d.word_count==3 && d.explicit_gaps);
        assert(!strcmp(text(d,0),"渡口 test, comma line"));
        auto cur=current_sub(d,3000);
        assert(cur.word_timed && cur.completed_utf8_bytes==3 &&
            cur.active_word_begin==3 && cur.active_word_end==6 && cur.active_word_progress_permille==500);
        assert(cur.end_ms==4000 && current_sub(d,5999).valid && !current_sub(d,6000).valid);
        release(d); puts("PASS ASS style/commas/linebreak and real k/kf/ko centisecond karaoke");
    }
    {
        auto s=std::string("[Events]\nFormat: End, Style, Start, Text\n"
            "Dialogue: 0:00:04.00,Default,0:00:01.00,{\\p1}m 0 0 l 10 10{\\p0}{\\K50}A{\\kt100}B\n"
            "Dialogue: 0:00:05.00,Default,0:00:04.00,{\\k500}C\n"
            "Dialogue: 0:00:06.00,Default,0:00:05.00,{\\p1}m 0 0 l 10 10\n"
            "Dialogue: 0:00:07.00,Default,0:00:06.00,D\\hE\n");
        auto d=parse_sub(s,LyricsFormat::Ass);
        assert(d.line_count==3 && d.word_count==0);
        assert(!strcmp(text(d,0),"AB") && !strcmp(text(d,1),"C") && !strcmp(text(d,2),"D E"));
        assert(!current_sub(d,1500).word_timed && !current_sub(d,5000).valid);
        release(d); puts("PASS ASS reordered Format, vector drawing ignored, unsupported/overlong karaoke degrades");
    }
    {
        auto s=std::string("1\n00:00:04,000 --> 00:00:03,000\ninvalid interval\n\n"
            "2\n999999:00:00,000 --> 999999:00:02,000\noverflow\n\n"
            "3\n00:00:08,000 --> 00:00:10,000\nLater\n\n"
            "4\n00:00:02,000 --> 00:00:04,000\nEarlier\n\n"
            "5\n00:00:02,000 --> 00:00:03,000\nAlternate\n");
        auto d=parse_sub(s,LyricsFormat::Srt);
        assert(d.line_count==2 && d.row_count==3 && !strcmp(text(d,0),"Earlier"));
        LyricsWindowSnapshot snap={};
        lyrics_build_window(d,2500,LyricsDisplayMode::Alternate1,LYRICS_USE_DISPLAY_MODE,&snap,nullptr);
        assert(!strcmp(snap.lines[2].text,"Alternate"));
        snap={};
        lyrics_build_window(d,3000,LyricsDisplayMode::Alternate1,LYRICS_USE_DISPLAY_MODE,&snap,nullptr);
        assert(!snap.lines[2].valid);
        release(d); puts("PASS malformed/overflow cues skipped, out-of-order sorting, alternate independent end");
    }
    {
        std::string s="\xff\xfe";
        for (char c:std::string("1\n00:00:01,000 --> 00:00:02,000\nA\n"))
            {s+=c; s+='\0';}
        auto d=parse_sub(s,LyricsFormat::Srt);
        assert(d.line_count==1 && !strcmp(text(d,0),"A")); release(d);
        std::string bad="not a subtitle";
        assert(lyrics_parse_lrc(bad.data(),bad.size(),&d,LyricsFormat::Srt)==ESP_ERR_NOT_FOUND);
        assert(live.empty()); puts("PASS UTF-16 BOM subtitle conversion and no valid cue failure isolation");
    }
    {
        auto s=std::string(ass_header)+
            "Dialogue: 0,0:00:01.00,0:00:03.00,Default,,0,0,0,,{\\k50\\t(0,100,\\kf99)}A{\\k50}B\n"
            "Dialogue: 0,0:00:04.00,0:00:06.00,Default,,0,0,0,,{unclosed{{{\n";
        auto d=parse_sub(s,LyricsFormat::Ass);
        assert(d.line_count==2 && d.word_count==2);
        assert(d.words[0].end_ms==500 && d.words[1].end_ms==1000);
        assert(!strcmp(text(d,0),"AB") && !strcmp(text(d,1),"{unclosed{{{"));
        release(d); puts("PASS ASS nested transform not interpreted as karaoke; malformed brace handled once");
    }
    {
        auto s=std::string(ass_header)+"Dialogue: 0,0:00:01.00,0:00:03.00,Default,,0,0,0,,{\\k50}A{\\k50}B\n";
        LyricsDocument d={}; 
        fail_at=alloc_calls+1; assert(lyrics_parse_lrc(s.data(),s.size(),&d,LyricsFormat::Ass)==ESP_ERR_NO_MEM);
        fail_at=0; assert(live.empty());
        fail_at=alloc_calls+2; assert(lyrics_parse_lrc(s.data(),s.size(),&d,LyricsFormat::Ass)==ESP_ERR_NO_MEM);
        fail_at=0; assert(live.empty());
        fail_at=alloc_calls+3; assert(lyrics_parse_lrc(s.data(),s.size(),&d,LyricsFormat::Ass)==ESP_OK);
        fail_at=0; assert(d.word_count==0 && !strcmp(text(d,0),"AB"));
        release(d); puts("PASS subtitle PSRAM allocation failures, optional karaoke fallback and release");
    }

    {
        auto d=parse_emb("[00:01.00]one\n[00:03.00]two\n");
        assert(!d.unsynced && d.line_count==2 && !strcmp(text(d,1),"two"));
        release(d);
        d=parse_emb("line one\nline two\nline three\nline four\nline five\nline six\n");
        assert(d.unsynced && d.line_count==6);
        LyricsWindowSnapshot snap={}; LyricsWindowExtras extras={};
        lyrics_build_window(d,999999,LyricsDisplayMode::All,LYRICS_USE_DISPLAY_MODE,&snap,&extras,1);
        assert(snap.unsynced && snap.current_line_index==1 && !snap.lines[0].current &&
            !strcmp(snap.lines[0].text,"line six") && !snap.lines[1].valid && !extras.count);
        snap={};
        lyrics_build_window(d,0,LyricsDisplayMode::All,LYRICS_USE_DISPLAY_MODE,&snap,nullptr,99);
        assert(snap.current_line_index==1);
        release(d); puts("PASS embedded Vorbis synced LRC and untimed manual paging independent of playback");
    }
    {
        auto d=parse_emb(uslt(3,"[00:02.00]中文\n"),true);
        assert(!d.unsynced && !strcmp(text(d,0),"中文")); release(d);
        d=parse_emb(uslt(0,std::string("caf")+char(0xe9)),true);
        assert(d.unsynced && !strcmp(text(d,0),"café")); release(d);
        std::string raw; raw+=char(1); raw+="eng"; raw+=char(0xff);raw+=char(0xfe);
        raw+='d';raw+='\0';raw+='\0';raw+='\0'; // descriptor with LE BOM; body inherits
        raw+='A';raw+='\0';raw+='B';raw+='\0';
        d=parse_emb(raw,true);
        assert(d.unsynced && !strcmp(text(d,0),"AB"));release(d);
        std::string de=uslt(0,std::string("a")+char(0xff)+char(0)+char(0xe1));
        d=parse_emb(de,true,true);
        assert(!strcmp(text(d,0),"aÿá"));release(d);
        puts("PASS USLT UTF8, Latin1, UTF16 inherited BOM and frame unsync");
    }
    {
        std::string s(1,char(3)); s+="eng";s+=char(2);s+=char(1);s+='\0';
        sylt_entry(s,"\n渡",1000); sylt_entry(s,"口 ",1500);sylt_entry(s,"test",2000);
        sylt_entry(s,"\nnext",3000);
        auto d=parse_emb(s,true,false,true);
        assert(!d.unsynced && d.line_count==2 && d.word_count==4 && !strcmp(text(d,0),"渡口 test"));
        assert(d.words[0].end_ms==500 && d.words[1].end_ms==1000 && d.words[2].end_ms==2000);
        auto cur=at(d,0,1750);
        assert(cur.word_timed && cur.active_word_begin==3 && cur.active_word_progress_permille==500);
        release(d);
        s=std::string(1,char(3))+"eng";s+=char(2);s+=char(1);s+='\0';
        sylt_entry(s,"line one",500); sylt_entry(s,"line two",1000);
        d=parse_emb(s,true,false,true);
        assert(d.line_count==2 && !strcmp(text(d,1),"line two")); release(d);
        s[4]=1;
        assert(lyrics_parse_embedded(s.data(),s.size(),true,false,true,&d)==ESP_ERR_NOT_SUPPORTED);
        assert(live.empty()); puts("PASS SYLT true millisecond words, newline grouping, per-entry fallback and MPEG-frame refusal");
    }
    {
        std::string s(1,char(3)); s+="eng";s+=char(2);s+=char(1);s+='\0';
        sylt_entry(s,"\nA",1000);sylt_entry(s,"B",1200);
        LyricsDocument d={};
        fail_at=alloc_calls+2; // optional word pool
        assert(lyrics_parse_embedded(s.data(),s.size(),true,false,true,&d)==ESP_OK);
        fail_at=0; assert(d.word_count==0&&!strcmp(text(d,0),"AB"));release(d);
        fail_at=alloc_calls+1;
        assert(lyrics_parse_embedded(s.data(),s.size(),true,false,true,&d)==ESP_ERR_NO_MEM);
        fail_at=0; assert(live.empty());
        s.pop_back();
        assert(lyrics_parse_embedded(s.data(),s.size(),true,false,true,&d)==ESP_ERR_INVALID_RESPONSE);
        assert(live.empty());
        std::string long_text(160,'a');d=parse_emb(long_text);
        assert(d.unsynced && d.line_count==6 && strlen(text(d,0))==28);release(d);
        puts("PASS embedded allocation failures, malformed SYLT, plain long-row wrapping");
    }

}
'''
with tempfile.TemporaryDirectory() as t:
    p = Path(t)
    (p/"freertos").mkdir()
    (p/"freertos/FreeRTOS.h").write_text("#pragma once\nusing TickType_t = unsigned;\n")
    (p/"esp_err.h").write_text("""#pragma once
using esp_err_t=int;
enum { ESP_OK=0, ESP_ERR_INVALID_ARG=1, ESP_ERR_INVALID_SIZE=2,
ESP_ERR_NO_MEM=3, ESP_ERR_INVALID_RESPONSE=4, ESP_ERR_NOT_FOUND=5,
ESP_ERR_NOT_SUPPORTED=6 };
""")
    (p/"esp_heap_caps.h").write_text("""#pragma once
#include <stddef.h>
#define MALLOC_CAP_SPIRAM 1U
#define MALLOC_CAP_8BIT 2U
void *heap_caps_malloc(size_t, unsigned);
void heap_caps_free(void *);
""")
    source = prefix + section("static constexpr size_t LYRICS_FILE_MAX_BYTES", "static constexpr size_t LYRICS_READ_CHUNK_BYTES") + section("static constexpr size_t LYRICS_MAX_TIMESTAMPS_PER_TEXT_LINE", "struct LyricsLoadRequest") + section("struct LyricsWordRow", "static QueueHandle_t") + section("static void *lyrics_psram_alloc", "static bool lyrics_request_is_latest") + section("static bool parse_uint_component", "static void lyrics_attach_sidecar") + tests
    (p/"test.cpp").write_text(source)
    exe=p/"test"
    subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-fsanitize=undefined","-fno-sanitize-recover=all",
        "-I",str(p),"-I",str(ROOT/"src/ui/lyrics"),"-I",str(ROOT/"src/text"),
        str(p/"test.cpp"),str(ROOT/"src/text/text_encoding.cpp"),"-o",str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
