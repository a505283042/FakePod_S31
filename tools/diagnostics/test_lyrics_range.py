#!/usr/bin/env python3
"""Compile actual LyricsTask range reader with host storage/QoS mocks."""
from pathlib import Path
import tempfile
import subprocess
ROOT=Path(__file__).resolve().parents[2]
src=(ROOT/"src/ui/lyrics/lyrics_service.cpp").read_text()
start=src.index("static esp_err_t lyrics_read_file(")
end=src.index("static esp_err_t lyrics_read_nas_lrc",start)
# Isolate the reader itself, not HTTP helper functions after it.
body=src[start:src.index("\n}",start)+2]
prefix=r'''
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <climits>
#include <sys/stat.h>
#include <string>
using esp_err_t=int;
enum {ESP_OK,ESP_ERR_INVALID_ARG,ESP_ERR_INVALID_STATE,ESP_ERR_INVALID_SIZE,ESP_ERR_NOT_FOUND,ESP_ERR_NO_MEM,ESP_FAIL};
static constexpr size_t LYRICS_FILE_MAX_BYTES=256U*1024U,LYRICS_READ_CHUNK_BYTES=2048;
static constexpr uint32_t LYRICS_RETRY_DELAY_TICKS=1,portMAX_DELAY=UINT32_MAX;
struct LyricsLoadRequest { uint32_t request_id=1; };
struct StorageSdLockGuard { explicit StorageSdLockGuard(uint32_t){} explicit operator bool() const {return true;} };
static bool g_sd_file_open=false,latest=true,cancel_at_yield=false;
static unsigned yields=0,live=0;
static bool lyrics_request_is_latest(uint32_t){return latest;}
static bool lyrics_storage_window_open(){return true;}
static void vTaskDelay(uint32_t){++yields;if(cancel_at_yield)latest=false;}
static void *lyrics_psram_alloc(size_t n){auto *p=malloc(n);if(p)++live;return p;}
static void heap_caps_free(void *p){if(p){--live;free(p);}}
'''
test=r'''
int main(int argc,char **argv) {
    assert(argc==2);
    std::string data(20000,'a');for(size_t i=0;i<data.size();++i)data[i]=char(i%253+1);
    FILE *f=fopen(argv[1],"wb");assert(f&&fwrite(data.data(),1,data.size(),f)==data.size());fclose(f);
    LyricsLoadRequest r{};char *out=nullptr;size_t n=0;
    assert(lyrics_read_file(r,argv[1],&out,&n,10000,5000)==ESP_OK);
    assert(n==5000&&!memcmp(out,data.data()+10000,n)&&!g_sd_file_open&&yields==3);
    heap_caps_free(out);assert(!live);
    puts("PASS exact embedded range and 2KiB cooperative slices");
    assert(lyrics_read_file(r,argv[1],&out,&n,19000,2000)==ESP_ERR_INVALID_SIZE);
    assert(!out&&!n&&!live);
    cancel_at_yield=true;
    assert(lyrics_read_file(r,argv[1],&out,&n,10000,5000)==ESP_ERR_INVALID_STATE);
    assert(!g_sd_file_open&&!out&&!n&&!live);
    puts("PASS out-of-range rejected; superseded request closes file and releases PSRAM");
}
'''
with tempfile.TemporaryDirectory() as directory:
    p=Path(directory)
    (p/"test.cpp").write_text(prefix+body+test)
    subprocess.run(["g++","-std=c++17","-Wall","-Wextra","-Werror","-fsanitize=undefined",
        str(p/"test.cpp"),"-o",str(p/"test")],check=True)
    subprocess.run([str(p/"test"),str(p/"audio.bin")],check=True)
