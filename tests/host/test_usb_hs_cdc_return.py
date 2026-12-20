"""Compile the actual single-DAC USB service with host mocks.

Validate HS/FS CDC-only descriptor contents, MSC negotiation diagnostics,
safe ejection and repeat entry. Not an ESP-IDF ABI/electrical/Windows test.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
mock = r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
using esp_err_t = int;
using gpio_num_t = int;
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM };
inline const char *esp_err_to_name(int) { return "mock"; }
template<class... T> void mock_log(T...) {}
#define ESP_LOGI(...) mock_log(__VA_ARGS__)
#define ESP_LOGW(...) mock_log(__VA_ARGS__)
#define ESP_LOGE(...) mock_log(__VA_ARGS__)
using TickType_t = uint32_t;
#define pdMS_TO_TICKS(ms) (ms)
TickType_t xTaskGetTickCount();
void vTaskDelay(TickType_t);
enum { SDMMC_HOST_FLAG_DEINIT_ARG=1, SDMMC_FREQ_HIGHSPEED=40000 };
struct sdmmc_host_t { int flags, slot, max_freq_khz; esp_err_t (*init)(); esp_err_t (*deinit_p)(int); esp_err_t (*deinit)(); };
sdmmc_host_t make_host();
#define SDMMC_HOST_DEFAULT() make_host()
struct sdmmc_slot_config_t { int width, clk, cmd, d0, d1, d2, d3; };
#define SDMMC_SLOT_CONFIG_DEFAULT() sdmmc_slot_config_t{}
struct sdmmc_card_t { struct { unsigned capacity, sector_size; } csd; };
esp_err_t sdmmc_host_init_slot(int, sdmmc_slot_config_t *);
esp_err_t sdmmc_card_init(sdmmc_host_t *, sdmmc_card_t *);
#ifndef TUD_OPT_HIGH_SPEED
#define TUD_OPT_HIGH_SPEED 1
#endif
// TinyUSB descriptor macro stand-ins emit the standard USB descriptor fields.
#define LO(v) ((v)&0xff)
#define HI(v) (((v)>>8)&0xff)
#define TUD_CONFIG_DESC_LEN 9
#define TUD_CDC_DESC_LEN 66
#define TUD_CONFIG_DESCRIPTOR(n, interfaces, str, length, attr, power) \
    9,2,LO(length),HI(length),interfaces,n,str,(0x80|attr),((power)/2)
#define TUD_CDC_DESCRIPTOR(itf,str,notify,notify_size,out,in,packet_size) \
    8,11,itf,2,2,2,0,0, \
    9,4,itf,0,1,2,2,0,str, \
    5,0x24,0,0x20,1,5,0x24,1,0,(itf+1),4,0x24,2,2,5,0x24,6,itf,(itf+1), \
    7,5,notify,3,LO(notify_size),HI(notify_size),16, \
    9,4,(itf+1),0,2,0x0a,0,0,0, \
    7,5,out,2,LO(packet_size),HI(packet_size),0, \
    7,5,in,2,LO(packet_size),HI(packet_size),0
enum { TINYUSB_EVENT_ATTACHED, TINYUSB_EVENT_DETACHED };
struct tinyusb_event_t { int id; };
using device_cb_t = void (*)(tinyusb_event_t *, void *);
struct tinyusb_config_t {
    device_cb_t cb;
    bool high_speed;
    struct { const uint8_t *full_speed_config; const uint8_t *high_speed_config; } descriptor;
};
#define TINYUSB_CONFIG_HIGH_SPEED(cb, arg) tinyusb_config_t{cb,true,{nullptr,nullptr}}
esp_err_t tinyusb_driver_install(tinyusb_config_t *);
esp_err_t tinyusb_driver_uninstall();
enum { TINYUSB_CDC_ACM_0 };
struct tinyusb_config_cdcacm_t { int cdc_port; };
esp_err_t tinyusb_cdcacm_init(tinyusb_config_cdcacm_t *);
esp_err_t tinyusb_cdcacm_deinit(int);
esp_err_t tinyusb_console_init(int);
esp_err_t tinyusb_console_deinit(int);
enum tusb_speed_t { TUSB_SPEED_FULL, TUSB_SPEED_HIGH, TUSB_SPEED_INVALID };
tusb_speed_t tud_speed_get();
bool tud_mounted();
enum { TINYUSB_MSC_EVENT_MOUNT_START, TINYUSB_MSC_EVENT_MOUNT_COMPLETE,
       TINYUSB_MSC_EVENT_MOUNT_FAILED, TINYUSB_MSC_EVENT_FORMAT_REQUIRED };
enum { TINYUSB_MSC_STORAGE_MOUNT_USB, TINYUSB_MSC_STORAGE_MOUNT_APP };
using tinyusb_msc_storage_handle_t = void *;
struct tinyusb_msc_event_t { int id, mount_point; };
using storage_cb_t = void (*)(tinyusb_msc_storage_handle_t, tinyusb_msc_event_t *, void *);
struct tinyusb_msc_storage_config_t {
    int mount_point;
    struct { const char *base_path; struct { int max_files; } config; int format_flags; } fat_fs;
    struct { sdmmc_card_t *card; } medium;
};
esp_err_t tinyusb_msc_new_storage_sdmmc(tinyusb_msc_storage_config_t *, tinyusb_msc_storage_handle_t *);
esp_err_t tinyusb_msc_set_storage_callback(storage_cb_t, void *);
esp_err_t tinyusb_msc_delete_storage(tinyusb_msc_storage_handle_t);
'''
harness = r'''
#include "mock.h"
#include "usb_storage_service.h"
#include <cassert>
#include <string>
static bool driver=false, raw=false, lun=false, cdc=false, console=false;
static bool is_composite=false, mounted=false, no_msc_host=false,
            fail_delete=false, fail_install=false, fail_cdc_only_install=false;
static unsigned ticks=1, unplugged_tick=0, composite_installs=0, cdc_only_installs=0;
static tusb_speed_t msc_speed=TUSB_SPEED_HIGH, cdc_speed=TUSB_SPEED_FULL,
                    current_speed=TUSB_SPEED_INVALID;
static device_cb_t device_cb=nullptr;
static storage_cb_t storage_cb=nullptr;
static void event(int id) {
    mounted=id==TINYUSB_EVENT_ATTACHED;
    tinyusb_event_t e{id};
    if(device_cb) device_cb(&e,nullptr);
}
static void validate_cdc_only(const uint8_t *p, unsigned bulk_size) {
    assert(p && p[0]==9 && p[1]==2 && p[4]==2);
    unsigned total=p[2]|(unsigned(p[3])<<8);
    assert(total==75);
    unsigned bulk=0, interfaces=0;
    bool notify=false, epout=false, epin=false;
    for(unsigned pos=0;pos<total;) {
        unsigned len=p[pos], type=p[pos+1];
        assert(len>=2 && pos+len<=total);
        if(type==4) {
            assert(p[pos+2]==interfaces++);
            assert(p[pos+5]!=8); // no MSC interface on CDC-only
            assert(p[pos+5]==2 || p[pos+5]==0x0a);
        }
        if(type==5) {
            unsigned ep=p[pos+2], attr=p[pos+3]&3;
            unsigned size=p[pos+4]|(unsigned(p[pos+5])<<8);
            if(attr==2) {
                assert(size==bulk_size && (ep==0x02 || ep==0x82));
                bulk++; epout|=ep==0x02; epin|=ep==0x82;
            } else {
                assert(ep==0x81 && attr==3 && size==8);
                notify=true;
            }
        }
        pos+=len;
    }
    assert(interfaces==2 && bulk==2 && notify && epout && epin);
}
TickType_t xTaskGetTickCount() { return ticks; }
void vTaskDelay(TickType_t n) { ticks+=n; }
esp_err_t init_host() { assert(!raw); raw=true; return ESP_OK; }
esp_err_t deinit_host() { assert(raw && !lun); raw=false; return ESP_OK; }
sdmmc_host_t make_host() { return {0,0,0,init_host,nullptr,deinit_host}; }
esp_err_t sdmmc_host_init_slot(int,sdmmc_slot_config_t *cfg) { assert(cfg->width==4); return ESP_OK; }
esp_err_t sdmmc_card_init(sdmmc_host_t *h,sdmmc_card_t *c) {
    assert(h->max_freq_khz==40000);
    c->csd={2000,512}; return ESP_OK;
}
esp_err_t tinyusb_msc_new_storage_sdmmc(tinyusb_msc_storage_config_t *cfg,tinyusb_msc_storage_handle_t *h) {
    assert(raw && cfg->medium.card && !lun);
    lun=true; *h=reinterpret_cast<void *>(1); return ESP_OK;
}
esp_err_t tinyusb_msc_set_storage_callback(storage_cb_t cb,void *) { storage_cb=cb; return ESP_OK; }
esp_err_t tinyusb_msc_delete_storage(tinyusb_msc_storage_handle_t h) {
    assert(h && lun && raw);
    if(fail_delete) return ESP_ERR_INVALID_STATE;
    lun=false; return ESP_OK;
}
esp_err_t tinyusb_driver_install(tinyusb_config_t *cfg) {
    assert(!driver && cfg->high_speed);
    if(unplugged_tick) assert(ticks-unplugged_tick>=120);
    if(fail_install) return ESP_FAIL;
    if(cfg->descriptor.full_speed_config || cfg->descriptor.high_speed_config) {
        assert(!raw && !lun);
        validate_cdc_only(cfg->descriptor.full_speed_config,64);
        validate_cdc_only(cfg->descriptor.high_speed_config,512);
        if(fail_cdc_only_install) return ESP_FAIL;
        is_composite=false; current_speed=cdc_speed; ++cdc_only_installs;
    } else {
        assert(raw && lun);
        is_composite=true; current_speed=msc_speed; ++composite_installs;
    }
    driver=true; device_cb=cfg->cb;
    if(!is_composite || !no_msc_host) event(TINYUSB_EVENT_ATTACHED);
    return ESP_OK;
}
esp_err_t tinyusb_driver_uninstall() {
    assert(driver && !cdc && !console);
    event(TINYUSB_EVENT_DETACHED);
    driver=false; unplugged_tick=ticks; return ESP_OK;
}
esp_err_t tinyusb_cdcacm_init(tinyusb_config_cdcacm_t *) {
    assert(driver && !cdc); cdc=true; return ESP_OK;
}
esp_err_t tinyusb_cdcacm_deinit(int) { assert(cdc && !console); cdc=false; return ESP_OK; }
esp_err_t tinyusb_console_init(int) { assert(cdc && !console); console=true; return ESP_OK; }
esp_err_t tinyusb_console_deinit(int) { assert(console); console=false; return ESP_OK; }
tusb_speed_t tud_speed_get() { assert(driver && mounted); return current_speed; }
bool tud_mounted() { return driver && mounted; }
static unsigned speed_mbps() { return msc_speed==TUSB_SPEED_HIGH ? 480U : 12U; }
static void start() {
    assert(usb_storage_service_begin_runtime_transition());
    assert(usb_storage_service_blocks_normal_runtime());
    assert(usb_storage_service_start()==ESP_OK);
    usb_storage_service_finish_runtime_transition();
    assert(driver && is_composite && lun && raw && cdc && console);
    assert(usb_storage_service_is_active());
    assert(usb_storage_service_connected_speed_mbps()==(no_msc_host ? 0U : speed_mbps()));
}
static void safe_eject() {
    assert(!usb_storage_service_begin_runtime_return(false));
    event(TINYUSB_EVENT_DETACHED);
    assert(usb_storage_service_connected_speed_mbps()==0U);
    assert(usb_storage_service_last_speed_mbps()==speed_mbps());
    assert(!usb_storage_service_auto_return_requested());
    assert(!usb_storage_service_begin_runtime_return(false));
    tinyusb_msc_event_t e{TINYUSB_MSC_EVENT_MOUNT_COMPLETE,TINYUSB_MSC_STORAGE_MOUNT_APP};
    storage_cb(reinterpret_cast<void *>(1),&e,nullptr);
    assert(usb_storage_service_auto_return_requested());
    assert(!usb_storage_service_begin_runtime_return(false));
    vTaskDelay(250);
    assert(usb_storage_service_begin_runtime_return(false));
}
static void returned(unsigned last) {
    assert(usb_storage_service_stop()==ESP_OK);
    assert(driver && !is_composite && !raw && !lun && cdc && console);
    assert(usb_storage_service_blocks_normal_runtime());
    assert(usb_storage_service_connected_speed_mbps()==0U);
    assert(usb_storage_service_last_speed_mbps()==last); // CDC attach must not replace MSC speed
    usb_storage_service_finish_runtime_return(true);
    assert(!usb_storage_service_blocks_normal_runtime());
}
int main(int argc,char **argv) {
    assert(argc==2); std::string test=argv[1];
    assert(!usb_storage_service_blocks_normal_runtime());
    assert(usb_storage_service_last_speed_mbps()==0U);
    if(test=="repeat") {
        for(int i=0;i<3;++i) {
            msc_speed=i==1 ? TUSB_SPEED_FULL : TUSB_SPEED_HIGH;
            cdc_speed=i==1 ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL;
            start(); safe_eject(); returned(speed_mbps());
        }
        assert(composite_installs==3 && cdc_only_installs==3);
    } else if(test=="no_host_after_cdc") {
        start(); safe_eject(); returned(480);
        no_msc_host=true;
        start();
        assert(usb_storage_service_last_speed_mbps()==0U);
        assert(!usb_storage_service_begin_runtime_return(false));
        vTaskDelay(1500);
        assert(!usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        returned(0);
    } else if(test=="delete_busy") {
        start(); safe_eject(); fail_delete=true;
        assert(usb_storage_service_stop()!=ESP_OK && raw && lun && driver && is_composite);
        assert(cdc_only_installs==0);
        usb_storage_service_cancel_runtime_return();
        fail_delete=false; assert(usb_storage_service_begin_runtime_return(true));
        returned(480);
    } else if(test=="boot_service") {
        assert(usb_storage_service_start()==ESP_OK);
        assert(usb_storage_service_connected_speed_mbps()==480U);
        safe_eject(); returned(480);
    } else if(test=="install_failure") {
        fail_install=true;
        assert(usb_storage_service_begin_runtime_transition());
        assert(usb_storage_service_start()!=ESP_OK);
        usb_storage_service_cancel_runtime_transition();
        assert(!raw && !lun && !driver && !usb_storage_service_blocks_normal_runtime());
    } else if(test=="cdc_only_install_failure") {
        start(); safe_eject(); fail_cdc_only_install=true;
        assert(usb_storage_service_stop()==ESP_OK);
        assert(!raw && !lun && !driver && !usb_storage_service_is_active());
        assert(usb_storage_service_last_speed_mbps()==480U);
        usb_storage_service_finish_runtime_return(true);
        assert(!usb_storage_service_blocks_normal_runtime());
    } else if(test=="renegotiate") {
        start(); event(TINYUSB_EVENT_DETACHED);
        assert(usb_storage_service_connected_speed_mbps()==0U);
        assert(usb_storage_service_last_speed_mbps()==480U);
        msc_speed=TUSB_SPEED_FULL; current_speed=TUSB_SPEED_FULL;
        event(TINYUSB_EVENT_ATTACHED);
        assert(usb_storage_service_connected_speed_mbps()==12U);
        safe_eject(); returned(12);
    } else assert(false);
}
'''
with tempfile.TemporaryDirectory() as td:
    temp = Path(td)
    (temp / "mock.h").write_text(mock)
    for name in ("esp_err.h", "driver/sdmmc_host.h", "esp_log.h", "freertos/FreeRTOS.h",
                 "freertos/task.h", "sdmmc_cmd.h", "tinyusb.h", "tinyusb_default_config.h",
                 "tinyusb_cdc_acm.h", "tinyusb_console.h", "tinyusb_msc.h", "tusb.h"):
        path = temp / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "mock.h"\n')
    source = temp / "test.cpp"
    source.write_text(harness)
    target = temp / "usb_hs_cdc"
    includes = (temp, root / "src/board", root / "src/system")
    flags = [os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
             *[str(a) for path in includes for a in ("-I", path)]]
    actual = root / "src/system/usb_storage_service.cpp"
    subprocess.run([*flags, str(source), str(actual), "-o", str(target)], check=True)
    for case in ("repeat", "no_host_after_cdc", "delete_busy", "boot_service",
                 "install_failure", "cdc_only_install_failure", "renegotiate"):
        subprocess.run([str(target), case], check=True)
        print(f"PASS: single-DAC USB {case}")
    result = subprocess.run([*flags, "-fsyntax-only", "-DTUD_OPT_HIGH_SPEED=0", str(actual)],
                            capture_output=True, text=True, check=False)
    assert result.returncode != 0 and "requires the native High-Speed OTG configuration" in result.stderr
    print("PASS: single-DAC USB HS build guard")
