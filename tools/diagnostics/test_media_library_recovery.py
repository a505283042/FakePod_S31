#!/usr/bin/env python3
"""Host integration test for real local scan/V2 catalog/group and index code.

Uses a temporary fake TF directory and mocked ESP-IDF allocation/lock and
per-file parsers. The media file bytes are intentionally dummy data: this
validates recovery and catalog ownership, not audio decoding or ESP hardware.
Requires Python 3 and a C++17 compiler (g++).
"""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "src/media/library"
SOURCES = ["media_library.cpp", "media_catalog_v2.cpp", "media_groups_v2.cpp",
           "media_catalog_store_v2.cpp", "media_index_store.cpp"]
HEADERS = ["media_library.h", "media_catalog_v2.h", "media_catalog_store_v2.h",
           "media_index_store.h", "media_groups_v2.h", "media_types.h",
           "media_metadata.h", "media_artwork.h", "media_probe.h"]
STUBS = {
    "esp_err.h": "#pragma once\nusing esp_err_t=int;\nenum {ESP_OK=0,ESP_FAIL=-1,ESP_ERR_NO_MEM=0x101,ESP_ERR_INVALID_ARG,ESP_ERR_INVALID_STATE,ESP_ERR_INVALID_SIZE,ESP_ERR_NOT_FOUND,ESP_ERR_NOT_SUPPORTED,ESP_ERR_TIMEOUT,ESP_ERR_INVALID_RESPONSE,ESP_ERR_INVALID_CRC};\nstatic inline const char* esp_err_to_name(int){return \"mock\";}\n",
    "esp_log.h": "#pragma once\n#define ESP_LOGI(...) do{}while(0)\n#define ESP_LOGE(...) do{}while(0)\n#define ESP_LOGW(...) do{}while(0)\n#define ESP_LOGD(...) do{}while(0)\n",
    "esp_timer.h": "#pragma once\n#include <cstdint>\ninline int64_t esp_timer_get_time(){return 0;}\n",
    "freertos/FreeRTOS.h": "#pragma once\n#include <cstdint>\nusing TickType_t=uint32_t;\n#define pdMS_TO_TICKS(x) (x)\n#define portMAX_DELAY UINT32_MAX\n",
    "freertos/task.h": "#pragma once\ninline void vTaskDelay(unsigned){}\n",
    "sdcard.h": "#pragma once\ninline bool sdcard_is_mounted(){return true;}\n",
    "app_diag_config.h": "#pragma once\n#define APP_DIAG_BOOT_VERBOSE 1\n#define APP_DIAG_LIBRARY_ITEMS 1\n#define APP_DIAG_LIBRARY_METADATA 1\n#define APP_DIAG_LIBRARY_ARTWORK 1\n#define APP_DIAG_DISCARDED_LOGI(...) do{}while(0)\n",
    "esp_heap_caps.h": "#pragma once\n#include <cstdlib>\nenum {MALLOC_CAP_SPIRAM=1,MALLOC_CAP_8BIT=2};\nextern int fail_allocs,fail_matching;\nextern size_t fail_size;\ninline bool fail(size_t n){if(fail_allocs>0){--fail_allocs;return true;}if(fail_matching>0&&n==fail_size){--fail_matching;return true;}return false;}\ninline void* heap_caps_malloc(size_t n,int){return fail(n)?nullptr:malloc(n);}\ninline void* heap_caps_calloc(size_t n,size_t m,int){return fail(n*m)?nullptr:calloc(n,m);}\ninline void* heap_caps_realloc(void*p,size_t n,int){return fail(n)?nullptr:realloc(p,n);}\ninline void heap_caps_free(void*p){free(p);}\ninline size_t heap_caps_get_free_size(int){return 0;}\ninline size_t heap_caps_get_largest_free_block(int){return 0;}\n",
    "storage_io.h": "#pragma once\n#include \"freertos/FreeRTOS.h\"\nextern int lock_attempt,fail_lock_at;\ninline bool storage_sd_lock(TickType_t=portMAX_DELAY){return ++lock_attempt!=fail_lock_at;}\ninline void storage_sd_unlock(){}\ninline bool storage_io_usb_handoff_blocked(){return true;}\nstruct StorageSdLockGuard{bool acquired; explicit StorageSdLockGuard(TickType_t timeout=portMAX_DELAY):acquired(storage_sd_lock(timeout)){}bool locked()const{return acquired;}};\n"
}
MAIN = "#include \"media_library.h\"\n#include \"media_metadata.h\"\n#include \"media_artwork.h\"\n#include \"media_probe.h\"\n#include \"media_catalog_store_v2.h\"\n#include \"media_index_store.h\"\n#include \"system_paths.h\"\n#include <cassert>\n#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n#include <filesystem>\n#include <string>\nint fail_allocs=0, fail_matching=0, lock_attempt=0, fail_lock_at=0, probe_calls=0, meta_calls=0, art_calls=0;\nsize_t fail_size=0;\nstatic bool fail_probe=false, wav_art=false;\nnamespace fs=std::filesystem;\nvoid media_metadata_build_release(MediaMetadataBuildV2*m){if(!m)return;free(m->title);free(m->display_artist);free(m->album);free(m->album_artist);for(unsigned i=0;i<m->artist_count;++i)free(m->artists[i]);free(m->artists);for(unsigned i=0;i<m->lyrics_count;++i){free(m->lyrics[i].path);free(m->lyrics[i].language);}free(m->lyrics);*m={};}\nesp_err_t media_metadata_scan_open_file_v2(FILE*,const char*,MediaFormat,uint64_t,MediaMetadataBuildV2*m){++meta_calls;m->title=strdup(\"Metadata title\");m->metadata_flags=MEDIA_TRACK_META_SCANNED_V2;return ESP_OK;}\nesp_err_t media_metadata_scan_open_file_indexed_v2(FILE*f,const char*p,const char*,MediaFormat format,uint64_t n,MediaMetadataBuildV2*m){return media_metadata_scan_open_file_v2(f,p,format,n,m);}\nesp_err_t media_metadata_clone_from_catalog_v2(const MusicCatalogV2*,uint32_t,MediaMetadataBuildV2*){return ESP_ERR_NO_MEM;}\nvoid media_artwork_build_release_v2(MediaArtworkBuildV2*a){if(a){free(a->external_path);*a={};}}\nesp_err_t media_artwork_find_directory_fallback_v2(const char*,MediaArtworkBuildV2*){return ESP_OK;}\nesp_err_t media_artwork_scan_file_v2(const char*,MediaFormat f,uint64_t,const MediaArtworkBuildV2*,MediaArtworkBuildV2*a){++art_calls;if(wav_art&&f==MediaFormat::WAV){a->source=MediaArtworkSourceV2::Mp3Apic;a->format=MediaArtworkFormatV2::Jpeg;a->data_offset=1;a->data_size=2;a->width=1;a->height=1;return ESP_OK;}return ESP_ERR_NO_MEM;}\nesp_err_t media_artwork_scan_open_file_v2(FILE*,const char*p,MediaFormat f,uint64_t n,const MediaArtworkBuildV2*d,MediaArtworkBuildV2*a){return media_artwork_scan_file_v2(p,f,n,d,a);}\nesp_err_t media_artwork_catalog_reuse_unchanged_v2(const MusicCatalogV2*,uint32_t,const MediaArtworkBuildV2*,bool*u){*u=true;return ESP_OK;}\nesp_err_t media_artwork_clone_exact_from_catalog_v2(const MusicCatalogV2*,uint32_t,MediaArtworkBuildV2*){return ESP_ERR_NO_MEM;}\nesp_err_t media_artwork_clone_from_catalog_v2(const MusicCatalogV2*,uint32_t,const MediaArtworkBuildV2*,MediaArtworkBuildV2*,bool*u){*u=false;return ESP_ERR_NO_MEM;}\nesp_err_t media_probe_open_file(FILE*,MediaFormat,uint64_t,MediaTechnicalInfo*out){++probe_calls;*out={};return fail_probe?ESP_ERR_NO_MEM:ESP_ERR_NOT_SUPPORTED;}\nint main(int argc,char**argv){\n assert(argc==2);\n std::string mode=argv[1]; MediaLibraryChangeSummary changes={};\n if(mode==\"normal\"||mode==\"legacy_wav\"){\n   fail_probe=true;\n   assert(media_library_scan(&changes)==ESP_OK);assert(media_library_is_ready());assert(media_library_get_count()==3);\n   assert(changes.issue_count>=2&&probe_calls==2&&meta_calls==(mode==\"legacy_wav\"?2:3));\n   assert(fs::exists(SystemPaths::kMusicIndexV2)&&fs::exists(SystemPaths::kMusicManifestV2));\n }else if(mode==\"wav_migrate\"){\n   wav_art=true;assert(media_library_scan(&changes)==ESP_OK&&changes.had_previous_catalog&&media_library_get_count()==3);\n   bool found=false;for(size_t i=0;i<media_library_get_count();++i)if(media_library_get_format(i)==MediaFormat::WAV){MediaArtworkViewV2 a={}; assert(media_library_get_artwork_view(i,&a)&&a.ref->source==MediaArtworkSourceV2::Mp3Apic);found=true;}assert(found&&meta_calls>=1&&probe_calls<=2);\n   MediaCatalogSnapshotV2 snap={}; assert(media_catalog_store_v2_load(&snap)==ESP_OK);media_catalog_store_v2_release(&snap);\n }else if(mode==\"lock_retry\"){\n   fail_lock_at=3;\n   assert(media_library_scan(&changes)==ESP_OK&&media_library_get_count()==3&&probe_calls==2);\n   assert(lock_attempt>3&&fs::exists(SystemPaths::kMusicIndexV2));\n }else if(mode==\"build_reduced\"){\n   fail_size=3*sizeof(TrackRowV2);fail_matching=2;\n   assert(media_library_scan(&changes)==ESP_OK&&media_library_get_count()==3&&fail_matching==0);\n   // A memory-reduced catalog must not masquerade as a full persistent index.\n   assert(!fs::exists(SystemPaths::kMusicIndexV2)&&changes.issue_count>0);\n }else if(mode==\"exact_capacity\"){\n   fail_size=128*sizeof(MediaIndexRecord);fail_matching=1;\n   assert(media_library_scan(&changes)==ESP_OK&&media_library_get_count()==3&&fail_matching==0);\n   assert(fs::exists(SystemPaths::kMusicIndexV2));\n }else if(mode==\"all_fail\"){\n   fail_allocs=100000;\n   assert(media_library_scan(&changes)==ESP_ERR_NO_MEM&&!media_library_is_ready());\n   assert(!fs::exists(SystemPaths::kMusicIndexV2));\n }else if(mode==\"incremental\"){\n   assert(media_library_scan(&changes)==ESP_OK);assert(media_library_get_count()==4&&changes.had_previous_catalog);\n }else if(mode==\"cached\"){\n   fail_allocs=1;assert(media_library_scan(&changes)==ESP_OK);assert(changes.had_previous_catalog&&media_library_get_count()==4&&probe_calls==0);\n }else if(mode==\"basic\"){\n   fail_allocs=1;assert(media_library_scan(&changes)==ESP_OK);assert(media_library_get_count()==4&&!changes.had_previous_catalog);\n   assert(probe_calls==0&&meta_calls==0&&art_calls==0&&!fs::exists(SystemPaths::kMusicIndexV2));\n }else if(mode==\"tmp\"){\n   fs::copy_file(SystemPaths::kMusicIndexV2,SystemPaths::kMusicIndexV2Temp,fs::copy_options::overwrite_existing);\n   fs::copy_file(SystemPaths::kMusicManifestV2,SystemPaths::kMusicManifestV2Temp,fs::copy_options::overwrite_existing);\n   MediaCatalogSnapshotV2 c={};fail_allocs=1;assert(media_catalog_store_v2_load(&c)==ESP_OK&&c.source==MediaCatalogLoadSourceV2::Final);\n   assert(fs::exists(SystemPaths::kMusicIndexV2Temp)&&fs::exists(SystemPaths::kMusicManifestV2Temp));media_catalog_store_v2_release(&c);\n }else assert(false);\n printf(\"PASS %s count=%zu issues=%u probe=%d meta=%d art=%d\\n\",mode.c_str(),media_library_get_count(),changes.issue_count,probe_calls,meta_calls,art_calls);\n}\n"

def run():
    with tempfile.TemporaryDirectory(prefix="fakepod-library-") as directory:
        work = Path(directory)
        card = work / "sdcard"
        for name, contents in STUBS.items():
            file = work / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text(contents, encoding="utf-8")
        for name in SOURCES + HEADERS:
            content = (LIB / name).read_text(encoding="utf-8")
            if name == "media_library.cpp":
                content = content.replace('"/sdcard/MUSIC"', '"' + (card / "MUSIC").as_posix() + '"')
            (work / name).write_text(content, encoding="utf-8")
        paths = (ROOT / "src/system/system_paths.h").read_text(encoding="utf-8")
        (work / "system_paths.h").write_text(paths.replace("/sdcard/", card.as_posix() + "/"), encoding="utf-8")
        (work / "host_main.cpp").write_text(MAIN, encoding="utf-8")
        exe = work / "test_catalog.exe"
        subprocess.run(["g++", "-std=c++17", "-I.", "-fsanitize=undefined",
                        *SOURCES, "host_main.cpp", "-o", str(exe)], cwd=work, check=True)
        def prepare():
            shutil.rmtree(card, ignore_errors=True)
            (card / "MUSIC/sub").mkdir(parents=True)
            for name in ["a.flac", "sub/b.mp3", "c.wav"]:
                (card / "MUSIC" / name).write_bytes(b"dummy")
        def check(mode):
            subprocess.run([str(exe), mode], cwd=work, check=True)
        # Simulate an old catalog with no WAV metadata locator. The original
        # scanner skipped WAV in this branch. Then use the latest scanner.
        legacy = work / "legacy_library.cpp"
        legacy.write_text((work / "media_library.cpp").read_text().replace(
            "const bool deep_metadata_format = deep_probe_format || format == MediaFormat::WAV;",
            "const bool deep_metadata_format = deep_probe_format;"))
        legacy_exe = work / "legacy.exe"
        subprocess.run(["g++", "-std=c++17", "-I.", "-fsanitize=undefined",
                        "legacy_library.cpp", *SOURCES[1:], "host_main.cpp", "-o", str(legacy_exe)],
                       cwd=work, check=True)
        prepare()
        subprocess.run([str(legacy_exe), "legacy_wav"], cwd=work, check=True)
        check("wav_migrate")
        for mode in ["lock_retry", "build_reduced", "exact_capacity", "all_fail"]:
            prepare()
            check(mode)
        prepare()
        check("normal")
        (card / "MUSIC/d.flac").write_bytes(b"dummy")
        for mode in ["incremental", "cached", "tmp"]:
            check(mode)
        shutil.rmtree(card / "System")
        check("basic")

if __name__ == "__main__":
    run()
