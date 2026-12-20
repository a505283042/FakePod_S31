"""Compile the actual USB storage service against GPIO/SDMMC/TinyUSB fault mocks.

Checks HS MSC-only configuration, negotiated-speed reporting, route ordering and TF ownership,
not ESP-IDF ABI, USB electrical behavior,
or native serial re-enumeration on real hardware.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
config = (root / "sdkconfig.defaults").read_text(encoding="utf-8")
assert "CONFIG_TINYUSB_MSC_ENABLED=y" in config
assert "# CONFIG_TINYUSB_CDC_ENABLED is not set" in config
assert "CONFIG_TINYUSB_CDC_ENABLED=y" not in config
assert "CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y" in config
assert "CONFIG_TINYUSB_MSC_BUFSIZE=8192" in config
assert "sdkconfig_path = sdkconfig.fakepod_s31_dual_hs_msc" in (root / "platformio.ini").read_text(encoding="utf-8")
mock = r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#ifndef CONFIG_IDF_TARGET_ESP32S31
#define CONFIG_IDF_TARGET_ESP32S31 1
#endif
#ifndef TUD_OPT_HIGH_SPEED
#define TUD_OPT_HIGH_SPEED 1
#endif
#define CONFIG_TINYUSB_MSC_ENABLED 1
#define CONFIG_TINYUSB_MSC_BUFSIZE 8192
#ifndef CONFIG_TINYUSB_CDC_ENABLED
#define CONFIG_TINYUSB_CDC_ENABLED 0
#endif
#define CFG_TUD_MSC 1
#ifndef CFG_TUD_CDC
#define CFG_TUD_CDC 0
#endif
#define CFG_TUD_MTP 0
#define CFG_TUD_HID 0
#define CFG_TUD_MIDI 0
#ifndef CFG_TUD_VENDOR
#define CFG_TUD_VENDOR 0
#endif
#define CFG_TUD_ECM_RNDIS 0
#define CFG_TUD_NCM 0
#define CFG_TUD_DFU 0
#define CFG_TUD_DFU_RUNTIME 0
#define CFG_TUD_BTH 0
using esp_err_t = int;
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM };
inline const char *esp_err_to_name(int) { return "mock"; }
template<class... T> void mock_log(T...) {}
#define ESP_LOGI(...) mock_log(__VA_ARGS__)
#define ESP_LOGW(...) mock_log(__VA_ARGS__)
#define ESP_LOGE(...) mock_log(__VA_ARGS__)
using gpio_num_t = int;
enum { GPIO_MODE_OUTPUT=1, GPIO_PULLUP_DISABLE=0, GPIO_PULLDOWN_DISABLE=0 };
struct gpio_config_t { uint64_t pin_bit_mask; int mode, pull_up_en, pull_down_en; };
esp_err_t gpio_config(const gpio_config_t *);
esp_err_t gpio_set_level(gpio_num_t, int);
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
enum { TINYUSB_EVENT_ATTACHED, TINYUSB_EVENT_DETACHED };
struct tinyusb_event_t { int id; };
using device_cb_t = void (*)(tinyusb_event_t *, void *);
struct tinyusb_config_t { device_cb_t cb; bool high_speed; };
#define TINYUSB_CONFIG_HIGH_SPEED(cb, arg) tinyusb_config_t{cb,true}
esp_err_t tinyusb_driver_install(tinyusb_config_t *);
esp_err_t tinyusb_driver_uninstall();
enum tusb_speed_t { TUSB_SPEED_FULL, TUSB_SPEED_HIGH, TUSB_SPEED_LOW, TUSB_SPEED_INVALID };
tusb_speed_t tud_speed_get();
bool tud_disconnect();
bool tud_connect();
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
static int sel=0;
static bool driver=false, raw=false, lun=false, pullup=false;
static bool fail_install=false, fail_callback=false, fail_disconnect=false, fail_connect=false,
            fail_delete=false, fail_uninstall=false, fail_high=false;
static tusb_speed_t negotiated_speed=TUSB_SPEED_HIGH;
static unsigned ticks=1, high_tick=0, detach_tick=0;
static device_cb_t device_cb=nullptr;
static storage_cb_t storage_cb=nullptr;
esp_err_t gpio_config(const gpio_config_t *cfg) {
    assert(cfg->pin_bit_mask==2 && cfg->mode==GPIO_MODE_OUTPUT && sel==0);
    assert(cfg->pull_up_en==0 && cfg->pull_down_en==0);
    return ESP_OK;
}
esp_err_t gpio_set_level(gpio_num_t pin,int level) {
    assert(pin==1);
    if(level) {
        assert(raw && lun && driver && !pullup);
        if(fail_high) return ESP_FAIL;
        high_tick=ticks;
    } else if(sel==1) {
        assert(!raw && !lun && !pullup && ticks-detach_tick>=120);
    }
    sel=level; return ESP_OK;
}
TickType_t xTaskGetTickCount() { return ticks; }
void vTaskDelay(TickType_t n) { ticks+=n; }
esp_err_t init_host() { assert(sel==0 && !raw); raw=true; return ESP_OK; }
esp_err_t deinit_host() { assert(raw && !lun); raw=false; return ESP_OK; }
sdmmc_host_t make_host() { return {0,0,0,init_host,nullptr,deinit_host}; }
esp_err_t sdmmc_host_init_slot(int,sdmmc_slot_config_t *) { return ESP_OK; }
esp_err_t sdmmc_card_init(sdmmc_host_t *,sdmmc_card_t *c) { c->csd={2000,512}; return ESP_OK; }
esp_err_t tinyusb_msc_new_storage_sdmmc(tinyusb_msc_storage_config_t *cfg,tinyusb_msc_storage_handle_t *h) {
    assert(sel==0 && raw && cfg->medium.card && !lun);
    lun=true; *h=reinterpret_cast<void *>(1); return ESP_OK;
}
esp_err_t tinyusb_msc_set_storage_callback(storage_cb_t cb,void *) {
    if(fail_callback) return ESP_FAIL;
    storage_cb=cb; return ESP_OK;
}
esp_err_t tinyusb_msc_delete_storage(tinyusb_msc_storage_handle_t h) {
    assert(h && lun && raw);
    if(fail_delete) return ESP_ERR_INVALID_STATE;
    lun=false; return ESP_OK;
}
esp_err_t tinyusb_driver_install(tinyusb_config_t *cfg) {
    assert(sel==0 && raw && lun && !driver && cfg->high_speed);
    if(fail_install) return ESP_FAIL;
    driver=true; pullup=true; device_cb=cfg->cb; return ESP_OK;
}
esp_err_t tinyusb_driver_uninstall() {
    assert(driver && !lun && !pullup);
    if(fail_uninstall) return ESP_FAIL;
    driver=false; return ESP_OK;
}
tusb_speed_t tud_speed_get() { assert(driver && pullup && sel==1); return negotiated_speed; }
bool tud_disconnect() {
    assert(driver);
    if(fail_disconnect) { fail_disconnect=false; return false; }
    pullup=false; detach_tick=ticks; return true;
}
bool tud_connect() {
    assert(driver && raw && lun && sel==1 && ticks-high_tick>=120 && !pullup);
    if(fail_connect) return false;
    pullup=true; return true;
}
static void normal() {
    assert(sel==0 && !raw && !lun && !driver && !pullup);
    assert(!usb_storage_service_has_raw_owner() && !usb_storage_service_is_active());
    assert(!usb_storage_service_blocks_normal_runtime());
    assert(usb_storage_service_connected_speed_mbps()==0U);
}
static void start() {
    assert(usb_storage_service_begin_runtime_transition());
    assert(usb_storage_service_blocks_normal_runtime());
    assert(usb_storage_service_start()==ESP_OK);
    usb_storage_service_finish_runtime_transition();
    assert(sel==1 && driver && lun && raw && pullup && usb_storage_service_is_active());
    assert(!usb_storage_service_begin_runtime_transition());
    assert(usb_storage_service_init_serial_mode()!=ESP_OK && sel==1);
    assert(usb_storage_service_connected_speed_mbps()==0U);
    assert(usb_storage_service_last_speed_mbps()==0U);
}
static void eject() {
    tinyusb_event_t event{TINYUSB_EVENT_ATTACHED};
    device_cb(&event,nullptr);
    const unsigned expected=negotiated_speed==TUSB_SPEED_HIGH ? 480U :
        negotiated_speed==TUSB_SPEED_FULL ? 12U : 0U;
    assert(usb_storage_service_connected_speed_mbps()==expected);
    assert(usb_storage_service_last_speed_mbps()==expected);
    event.id=TINYUSB_EVENT_DETACHED;
    device_cb(&event,nullptr);
    assert(usb_storage_service_connected_speed_mbps()==0U);
    assert(usb_storage_service_last_speed_mbps()==expected);
    assert(!usb_storage_service_auto_return_requested());
    assert(!usb_storage_service_begin_runtime_return(false));
    tinyusb_msc_event_t returned{TINYUSB_MSC_EVENT_MOUNT_COMPLETE,TINYUSB_MSC_STORAGE_MOUNT_APP};
    storage_cb(reinterpret_cast<void *>(1),&returned,nullptr);
    assert(usb_storage_service_auto_return_requested());
    assert(!usb_storage_service_begin_runtime_return(false));
    vTaskDelay(250);
    assert(usb_storage_service_begin_runtime_return(false));
}
int main(int argc,char **argv) {
    assert(argc==2);
    std::string test=argv[1];
    assert(usb_storage_service_init_serial_mode()==ESP_OK);
    normal();
    if(test=="repeat") {
        for(int i=0;i<3;++i) {
            start();
            negotiated_speed=i==1 ? TUSB_SPEED_FULL : TUSB_SPEED_HIGH;
            eject();
            assert(usb_storage_service_stop()==ESP_OK);
            assert(usb_storage_service_last_speed_mbps()==(i==1 ? 12U : 480U));
            assert(usb_storage_service_blocks_normal_runtime());
            usb_storage_service_finish_runtime_return(true);
            normal();
        }
    } else if(test=="renegotiate") {
        start();
        tinyusb_event_t event{TINYUSB_EVENT_ATTACHED};
        device_cb(&event,nullptr);
        assert(usb_storage_service_connected_speed_mbps()==480U);
        event.id=TINYUSB_EVENT_DETACHED;
        device_cb(&event,nullptr);
        assert(usb_storage_service_connected_speed_mbps()==0U);
        assert(usb_storage_service_last_speed_mbps()==480U);
        negotiated_speed=TUSB_SPEED_FULL;
        eject();
        assert(usb_storage_service_stop()==ESP_OK);
        assert(usb_storage_service_last_speed_mbps()==12U);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="no_host") {
        start();
        assert(!usb_storage_service_begin_runtime_return(false));
        vTaskDelay(1500);
        assert(!usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        assert(usb_storage_service_stop()==ESP_OK);
        assert(usb_storage_service_last_speed_mbps()==0U);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="boot_service") {
        assert(usb_storage_service_start()==ESP_OK);
        assert(sel==1 && raw && lun);
        eject(); assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="delete_busy") {
        start(); eject(); fail_delete=true;
        assert(usb_storage_service_stop()!=ESP_OK && sel==1 && raw && lun && driver);
        usb_storage_service_cancel_runtime_return();
        assert(usb_storage_service_is_active());
        fail_delete=false;
        assert(usb_storage_service_begin_runtime_return(true));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="uninstall_failure") {
        start(); eject(); fail_uninstall=true;
        assert(usb_storage_service_stop()==ESP_OK && sel==0 && !raw && !lun && driver);
        usb_storage_service_finish_runtime_return(true);
        assert(!usb_storage_service_blocks_normal_runtime());
        fail_uninstall=false;
        start(); eject(); assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else {
        fail_install=test=="install_failure" || test=="rollback_busy";
        fail_callback=test=="callback_failure";
        fail_disconnect=test=="disconnect_failure";
        fail_connect=test=="connect_failure";
        fail_high=test=="gpio_failure";
        fail_delete=test=="rollback_busy";
        assert(usb_storage_service_begin_runtime_transition());
        assert(usb_storage_service_start()!=ESP_OK);
        usb_storage_service_cancel_runtime_transition();
        if(fail_delete) {
            assert(sel==0 && raw && lun && usb_storage_service_has_raw_owner());
            assert(usb_storage_service_blocks_normal_runtime());
            assert(!usb_storage_service_begin_runtime_transition());
        } else normal();
    }
}
'''
with tempfile.TemporaryDirectory() as td:
    temp = Path(td)
    (temp / "mock.h").write_text(mock)
    for name in ("sdkconfig.h", "esp_err.h", "driver/gpio.h", "driver/sdmmc_host.h", "esp_log.h",
                 "freertos/FreeRTOS.h", "freertos/task.h", "sdmmc_cmd.h", "tinyusb.h",
                 "tinyusb_default_config.h", "tinyusb_msc.h", "tusb.h"):
        path = temp / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "mock.h"\n')
    source = temp / "test.cpp"
    source.write_text(harness)
    target = temp / "usb_route"
    includes = (temp, root / "src/board", root / "src/system")
    subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    *[str(a) for path in includes for a in ("-I", path)],
                    str(source), str(root / "src/system/usb_storage_service.cpp"), "-o", str(target)],
                   check=True)
    for case in ("repeat", "renegotiate", "no_host", "boot_service", "delete_busy", "uninstall_failure",
                 "install_failure", "callback_failure", "disconnect_failure", "connect_failure",
                 "gpio_failure", "rollback_busy"):
        subprocess.run([str(target), case], check=True)
        print(f"PASS: USB {case}")
    # Reject stale/generated CDC, other class, FS-only, or wrong target configs.
    for define, expected in (
        ("CONFIG_TINYUSB_CDC_ENABLED=1", "requires TinyUSB MSC-only"),
        ("CFG_TUD_CDC=1", "requires TinyUSB MSC-only"),
        ("CFG_TUD_VENDOR=1", "requires TinyUSB MSC-only"),
        ("TUD_OPT_HIGH_SPEED=0", "requires ESP32-S31 Native USB High-Speed"),
        ("CONFIG_IDF_TARGET_ESP32S31=0", "requires ESP32-S31 Native USB High-Speed"),
    ):
        result = subprocess.run(
            [os.environ.get("CXX", "g++"), "-std=c++17", "-fsyntax-only", "-D" + define,
             *[str(a) for path in includes for a in ("-I", path)],
             str(root / "src/system/usb_storage_service.cpp")],
            capture_output=True, text=True, check=False,
        )
        assert result.returncode != 0 and expected in result.stderr, result.stderr
        print(f"PASS: USB build guard {define}")
