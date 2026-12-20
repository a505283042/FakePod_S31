#!/usr/bin/env python3
"""Compile the real RIFF walker, ID3 metadata and APIC scanner with host stubs."""
from pathlib import Path
import tempfile
import subprocess

ROOT=Path(__file__).resolve().parents[2]
LIB=ROOT/"src/media/library"
meta=(LIB/"media_metadata.cpp").read_text()
art=(LIB/"media_artwork.cpp").read_text()
def section(s,a,b):
    i=s.index(a)
    return s[i:s.index(b,i)]

common=r'''
#include <algorithm>
#include <cassert>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <sys/stat.h>
#include <string>
#include <vector>
#include "esp_err.h"
#include "media_riff_id3.h"
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define MALLOC_CAP_SPIRAM 1U
#define MALLOC_CAP_8BIT 2U
#define APP_DIAG_LIBRARY_ARTWORK 0
static unsigned allocations=0, fail_at=0;
static void *heap_caps_malloc(size_t n,unsigned) {
    if (++allocations==fail_at) return nullptr;
    return malloc(n);
}
[[maybe_unused]] static void *heap_caps_realloc(void *p,size_t n,unsigned) {
    if (++allocations==fail_at) return nullptr;
    return realloc(p,n);
}
static void heap_caps_free(void *p) { free(p); }
static std::string le32(uint32_t v) {
    std::string s;for(int i=0;i<4;++i) s+=char(v>>(i*8));return s;
}
static std::string be32(uint32_t v) {
    std::string s;for(int i=3;i>=0;--i) s+=char(v>>(i*8));return s;
}
static std::string synchsafe(uint32_t v) {
    std::string s;for(int i=3;i>=0;--i) s+=char((v>>(i*7))&127);return s;
}
static std::string frame(const char *id,const std::string &b) {
    return std::string(id)+be32(b.size())+std::string(2,'\0')+b;
}
static std::string tag(const std::string &frames) {
    return "ID3"+std::string("\x03\0\0",3)+synchsafe(frames.size())+frames;
}
static std::string chunk(const char *id,const std::string &body) {
    return std::string(id,4)+le32(body.size())+body+(body.size()%2?std::string(1,'\0'):std::string());
}
static std::string wav(const std::string &tags) {
    std::string body="WAVE"+chunk("JUNK","odd")+
        chunk("data",std::string(64,'\x55'))+chunk("ID3 ",tags);
    return "RIFF"+le32(body.size())+body;
}
static FILE *temp(const std::string &s) {
    FILE *f=tmpfile();assert(f);assert(fwrite(s.data(),1,s.size(),f)==s.size());rewind(f);return f;
}
static bool find(FILE *f,uint64_t size,MediaRiffId3Range *r) {
    return media_riff_find_id3(size,[&](uint64_t off,uint8_t *buf,size_t n) {
        return off<=LONG_MAX && fseek(f,long(off),SEEK_SET)==0 && fread(buf,1,n,f)==n;
    },r);
}
'''
meta_test=r'''
int main() {
    std::string uslt=std::string("\x03" "eng\0",5)+"[00:01.00]abc";
    auto data=wav(tag(frame("USLT",uslt)));
    FILE *f=temp(data);MediaRiffId3Range r{};
    assert(find(f,data.size(),&r)&&r.offset>64);
    MediaMetadataBuildV2 m{};
    assert(media_metadata_scan_open_file_common_v2(f,"dummy.wav",nullptr,true,MediaFormat::WAV,data.size(),&m)==ESP_OK);
    assert(m.lyrics_count==1 && m.lyrics[0].data_offset==r.offset+20 &&
           m.lyrics[0].data_size==uslt.size() && m.lyrics[0].kind==MediaLyricsKindV2::Unsynced);
    assert(m.lyrics[0].flags&MEDIA_LYRICS_REF_ID3_FRAME_PAYLOAD_V2);
    assert(!memcmp(data.data()+m.lyrics[0].data_offset,uslt.data(),uslt.size()));
    assert(m.metadata_flags&MEDIA_TRACK_META_SCANNED_V2);
    media_metadata_build_release(&m);
    fclose(f);puts("PASS actual WAV metadata scanner USLT locator after PCM and odd RIFF chunk");
    f=temp(data);
    fail_at=allocations+1; // language allocation only; metadata must survive
    assert(media_metadata_scan_open_file_common_v2(f,"dummy.wav",nullptr,true,MediaFormat::WAV,data.size(),&m)==ESP_OK);
    fail_at=0;assert(!m.lyrics_count && (m.metadata_flags&MEDIA_TRACK_META_SCANNED_V2));
    media_metadata_build_release(&m);fclose(f);
    puts("PASS optional embedded lyric locator allocation failure keeps scanned WAV");
    auto bad=wav("ID3"+std::string("\x03\0\0",3)+synchsafe(400000)+uslt);
    f=temp(bad);
    assert(media_metadata_scan_open_file_common_v2(f,"dummy.wav",nullptr,true,MediaFormat::WAV,bad.size(),&m)==ESP_OK);
    assert(!m.lyrics_count && (m.metadata_flags&MEDIA_TRACK_META_SCANNED_V2));
    media_metadata_build_release(&m);fclose(f);
    puts("PASS bad WAV ID3 tag length isolated to metadata");
    std::string value="[00:01.00]FLAC embedded lyric";
    auto tag_text=std::string("SYNCED LYRICS=")+value;
    std::string comment=le32(0)+le32(1)+le32(tag_text.size())+tag_text;
    std::string flac="fLaC"+std::string(1,char(0x84))+be32(comment.size()).substr(1)+comment;
    f=temp(flac);
    assert(media_metadata_scan_open_file_common_v2(f,"dummy.flac",nullptr,true,MediaFormat::FLAC,flac.size(),&m)==ESP_OK);
    assert(m.lyrics_count==1&&m.lyrics[0].kind==MediaLyricsKindV2::Synced&&m.lyrics[0].data_size==value.size());
    assert(!memcmp(flac.data()+m.lyrics[0].data_offset,value.data(),value.size()));
    media_metadata_build_release(&m);fclose(f);
    puts("PASS actual FLAC Vorbis synced lyric field locator");

}
'''
art_test=r'''
int main() {
    // Only header is needed for the production locator scanner, not JPEG/PNG decoding.
    std::string png("\x89PNG\r\n\x1a\n",8);png+=be32(13);png+="IHDR";png+=be32(460);png+=be32(460);
    auto payload=std::string("\0image/png\0\x03\0",13)+png;
    auto data=wav(tag(frame("APIC",payload)));
    FILE *f=temp(data);MediaRiffId3Range r{};assert(find(f,data.size(),&r));
    MediaArtworkBuildV2 a{};
    assert(media_artwork_scan_open_file_v2(f,"dummy.wav",MediaFormat::WAV,data.size(),nullptr,&a)==ESP_OK);
    assert(a.source==MediaArtworkSourceV2::Mp3Apic && a.format==MediaArtworkFormatV2::Png);
    assert(a.data_offset==r.offset+20+13 && a.data_size==png.size() && a.width==460 && a.height==460);
    assert(!memcmp(data.data()+a.data_offset,png.data(),png.size()));
    media_artwork_build_release_v2(&a);fclose(f);
    puts("PASS actual WAV cover scanner APIC offset, PNG dimensions and physical payload");
    const std::string jpeg("\xff\xd8\xff\xc0\0\x07\x08\0\x20\0\x30",11);
    auto jpg=std::string("\0image/jpeg\0\x03\0",14)+jpeg;
    data=wav(tag(frame("APIC",jpg)));
    f=temp(data);
    assert(media_artwork_scan_open_file_v2(f,"dummy.wav",MediaFormat::WAV,data.size(),nullptr,&a)==ESP_OK);
    assert(a.format==MediaArtworkFormatV2::Jpeg && a.width==48 && a.height==32);
    media_artwork_build_release_v2(&a);fclose(f);
    puts("PASS JPEG APIC locator");
    MediaArtworkBuildV2 fallback{};fallback.source=MediaArtworkSourceV2::ExternalFile;
    fallback.external_path=const_cast<char *>("fallback.jpg");fallback.data_size=500;fallback.format=MediaArtworkFormatV2::Jpeg;
    data=wav(tag(frame("APIC",std::string("\0image/png\0\x03\0",13)+std::string(3,'x'))));
    f=temp(data);
    assert(media_artwork_scan_open_file_v2(f,"dummy.wav",MediaFormat::WAV,data.size(),&fallback,&a)==ESP_OK);
    assert(a.source==MediaArtworkSourceV2::ExternalFile);media_artwork_build_release_v2(&a);fclose(f);
    auto oversized=std::string("\0image/png\0\x03\0",13)+png+std::string(MEDIA_ARTWORK_MAX_COMPRESSED_BYTES_V2,'x');
    data=wav(tag(frame("APIC",oversized))); f=temp(data);
    assert(media_artwork_scan_open_file_v2(f,"dummy.wav",MediaFormat::WAV,data.size(),&fallback,&a)==ESP_OK);
    assert(a.source==MediaArtworkSourceV2::ExternalFile);media_artwork_build_release_v2(&a);fclose(f);
    puts("PASS corrupt and oversized WAV art uses directory fallback");
    data=wav(tag(frame("APIC",payload)));f=temp(data);
    // Inject failure on APIC prefix read; fallback may still allocate.
    fail_at=allocations+1;
    assert(media_artwork_scan_open_file_v2(f,"dummy.wav",MediaFormat::WAV,data.size(),&fallback,&a)==ESP_OK);
    fail_at=0; assert(a.source==MediaArtworkSourceV2::ExternalFile);media_artwork_build_release_v2(&a);fclose(f);
    puts("PASS APIC allocation failure isolates cover and uses fallback");
    uint64_t pcm=64ULL*1024*1024;uint64_t tagoff=12+8+pcm+8;
    std::string head="RIFF"+le32(tagoff+10-8)+"WAVE", pcm_header="data"+le32(pcm),
        id3_header="id3 "+le32(10), id3_magic="ID3";
    unsigned reads=0;MediaRiffId3Range range{};
    assert(media_riff_find_id3(tagoff+10,[&](uint64_t off,uint8_t *buf,size_t n) {
        ++reads; const std::string *src=off==0?&head:off==12?&pcm_header:
            off==tagoff-8?&id3_header:off==tagoff?&id3_magic:nullptr;
        if(!src||n>src->size()) return false;
        memcpy(buf,src->data(),n);return true;
    },&range));
    assert(range.offset==tagoff&&reads==4);
    f=temp(data.substr(0,data.size()-3));assert(!find(f,data.size()-3,&range));fclose(f);
    puts("PASS sparse 64MiB PCM skipped in four header reads; truncated RIFF rejected");
}
'''
with tempfile.TemporaryDirectory() as directory:
    p=Path(directory)
    (p/"esp_err.h").write_text('''#pragma once
using esp_err_t=int;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_INVALID_SIZE 2
#define ESP_ERR_INVALID_RESPONSE 3
#define ESP_ERR_NO_MEM 4
#define ESP_ERR_NOT_FOUND 5
#define ESP_ERR_NOT_SUPPORTED 6
''')
    meta_code=common+'\n#include "media_metadata.h"\n'+section(meta,'static constexpr size_t MAX_TEXT_FRAME_BYTES','static constexpr TickType_t LIBRARY_SD_LOCK_TIMEOUT')+section(meta,'static void *metadata_alloc','static esp_err_t parse_id3v1')+section(meta,'static esp_err_t read_utf8_value','static esp_err_t apply_opus_tag_comment')+section(meta,'static esp_err_t parse_flac_vorbis','static esp_err_t media_metadata_scan_open_file_common_v2')+r'''
static esp_err_t parse_opus_tags(FILE*,uint64_t,MediaMetadataBuildV2*){return ESP_ERR_NOT_SUPPORTED;}
static esp_err_t parse_id3v1(FILE*,uint64_t,MediaMetadataBuildV2*){return ESP_OK;}
'''+section(meta,'static esp_err_t media_metadata_scan_open_file_common_v2','esp_err_t media_metadata_scan_open_file_v2')+meta_test
    art_code=common+'\n#include "media_artwork.h"\n'+section(art,'static constexpr size_t IMAGE_HEADER_SCAN_BYTES','static constexpr TickType_t LIBRARY_SD_LOCK_TIMEOUT')+section(art,'static uint32_t read_be24','static esp_err_t scan_flac_embedded')+section(art,'static size_t id3_description_terminator','static bool inspect_external_file')+r'''
static esp_err_t scan_flac_embedded(FILE*,uint64_t,MediaArtworkBuildV2*){return ESP_ERR_NOT_SUPPORTED;}
static esp_err_t scan_opus_embedded(FILE*,uint64_t,MediaArtworkBuildV2*){return ESP_ERR_NOT_SUPPORTED;}
'''+section(art,'esp_err_t media_artwork_scan_open_file_v2','esp_err_t media_artwork_scan_file_v2')+art_test
    for name,code in [('meta',meta_code),('art',art_code)]:
        (p/(name+'.cpp')).write_text(code)
        subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror','-Wno-unused-function',
            '-fsanitize=undefined','-fno-sanitize-recover=all','-I',str(p),'-I',str(LIB),
            str(p/(name+'.cpp')),'-o',str(p/name)],check=True)
        subprocess.run([str(p/name)],check=True)
