"""Compile the actual USB storage service against SDMMC/TinyUSB fault mocks.

Checks HS MSC-only configuration, negotiated-speed reporting, direct OTG attach ordering and TF ownership,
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
assert "sdkconfig_path = sdkconfig.fakepod_s31_bt_native_hs_msc" in (root / "platformio.ini").read_text(encoding="utf-8")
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
static bool driver=false, raw=false, lun=false, pullup=false, configured=false;
static bool fail_install=false, fail_callback=false, fail_delete=false, fail_uninstall=false;
static bool fail_disconnect=false, reconnect_during_close=false;
static bool no_host=false, early_eject=false;
static tusb_speed_t negotiated_speed=TUSB_SPEED_HIGH;
static unsigned ticks=1, detach_tick=0;
static device_cb_t device_cb=nullptr;
static storage_cb_t storage_cb=nullptr;
static void emit_device(int id) {
    configured=id==TINYUSB_EVENT_ATTACHED;
    tinyusb_event_t event{id};
    device_cb(&event,nullptr);
}
static void emit_owner(int id, int owner) {
    tinyusb_msc_event_t event{id,owner};
    storage_cb(reinterpret_cast<void *>(1),&event,nullptr);
}
TickType_t xTaskGetTickCount() { return ticks; }
void vTaskDelay(TickType_t n) { ticks+=n; }
esp_err_t init_host() { assert(!driver && !raw); raw=true; return ESP_OK; }
esp_err_t deinit_host() { assert(raw && !lun); raw=false; return ESP_OK; }
sdmmc_host_t make_host() { return {0,0,0,init_host,nullptr,deinit_host}; }
esp_err_t sdmmc_host_init_slot(int,sdmmc_slot_config_t *) { return ESP_OK; }
esp_err_t sdmmc_card_init(sdmmc_host_t *,sdmmc_card_t *c) { c->csd={2000,512}; return ESP_OK; }
esp_err_t tinyusb_msc_new_storage_sdmmc(tinyusb_msc_storage_config_t *cfg,tinyusb_msc_storage_handle_t *h) {
    assert(!driver && raw && cfg->medium.card && !lun);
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
    assert(raw && lun && !driver && cfg->high_speed && storage_cb);
    if(fail_install) return ESP_FAIL;
    driver=true; pullup=true; device_cb=cfg->cb;
    assert(usb_storage_service_is_active());
    if(!no_host) {
        emit_device(TINYUSB_EVENT_ATTACHED);
        if(early_eject) {
            emit_owner(TINYUSB_MSC_EVENT_MOUNT_COMPLETE,TINYUSB_MSC_STORAGE_MOUNT_APP);
        }
    }
    return ESP_OK;
}
esp_err_t tinyusb_driver_uninstall() {
    assert(driver && !lun && !pullup);
    if(fail_uninstall) return ESP_FAIL;
    driver=false; return ESP_OK;
}
tusb_speed_t tud_speed_get() { assert(driver && pullup); return negotiated_speed; }
bool tud_mounted() { return configured; }
bool tud_disconnect() {
    assert(driver);
    if(fail_disconnect) return false;
    if(reconnect_during_close) {
        reconnect_during_close=false;
        emit_device(TINYUSB_EVENT_ATTACHED);
        emit_device(TINYUSB_EVENT_DETACHED);
    }
    configured=false;
    pullup=false; detach_tick=ticks; return true;
}
static void normal() {
    assert(!raw && !lun && !driver && !pullup);
    if(detach_tick) assert(ticks-detach_tick>=120);
    assert(!usb_storage_service_has_raw_owner() && !usb_storage_service_is_active());
    assert(!usb_storage_service_blocks_normal_runtime());
    assert(usb_storage_service_connected_speed_mbps()==0U);
}
static void start() {
    assert(usb_storage_service_begin_runtime_transition());
    assert(usb_storage_service_blocks_normal_runtime());
    assert(usb_storage_service_start()==ESP_OK);
    usb_storage_service_finish_runtime_transition();
    assert(driver && lun && raw && pullup && usb_storage_service_is_active());
    assert(!usb_storage_service_begin_runtime_transition());
    const unsigned expected=no_host ? 0U : negotiated_speed==TUSB_SPEED_HIGH ? 480U :
        negotiated_speed==TUSB_SPEED_FULL ? 12U : 0U;
    assert(usb_storage_service_connected_speed_mbps()==(early_eject ? 0U : expected));
    assert(usb_storage_service_last_speed_mbps()==expected);
}
static void eject() {
    emit_device(TINYUSB_EVENT_ATTACHED);
    const unsigned expected=negotiated_speed==TUSB_SPEED_HIGH ? 480U :
        negotiated_speed==TUSB_SPEED_FULL ? 12U : 0U;
    assert(usb_storage_service_connected_speed_mbps()==expected);
    assert(usb_storage_service_last_speed_mbps()==expected);
    emit_device(TINYUSB_EVENT_DETACHED);
    assert(usb_storage_service_connected_speed_mbps()==0U);
    assert(usb_storage_service_last_speed_mbps()==expected);
    assert(!usb_storage_service_auto_return_requested());
    assert(!usb_storage_service_begin_runtime_return(false));
    emit_owner(TINYUSB_MSC_EVENT_MOUNT_COMPLETE,TINYUSB_MSC_STORAGE_MOUNT_APP);
    assert(!usb_storage_service_auto_return_requested());
    assert(!usb_storage_service_begin_runtime_return(false));
    vTaskDelay(250);
    assert(usb_storage_service_auto_return_requested());
    assert(usb_storage_service_begin_runtime_return(false));
}
int main(int argc,char **argv) {
    assert(argc==2);
    std::string test=argv[1];
    normal();
    if(test=="repeat") {
        for(int i=0;i<3;++i) {
            negotiated_speed=i==1 ? TUSB_SPEED_FULL : TUSB_SPEED_HIGH;
            start();
            eject();
            assert(usb_storage_service_stop()==ESP_OK);
            assert(usb_storage_service_last_speed_mbps()==(i==1 ? 12U : 480U));
            assert(usb_storage_service_blocks_normal_runtime());
            usb_storage_service_finish_runtime_return(true);
            normal();
        }
    } else if(test=="renegotiate") {
        start();
        emit_device(TINYUSB_EVENT_ATTACHED);
        assert(usb_storage_service_connected_speed_mbps()==480U);
        emit_device(TINYUSB_EVENT_DETACHED);
        assert(usb_storage_service_connected_speed_mbps()==0U);
        assert(usb_storage_service_last_speed_mbps()==480U);
        negotiated_speed=TUSB_SPEED_FULL;
        eject();
        assert(usb_storage_service_stop()==ESP_OK);
        assert(usb_storage_service_last_speed_mbps()==12U);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="early_eject") {
        early_eject=true;
        start();
        assert(!usb_storage_service_auto_return_requested());
        assert(!usb_storage_service_begin_runtime_return(false));
        vTaskDelay(250);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="no_host") {
        no_host=true;
        start();
        assert(!usb_storage_service_begin_runtime_return(false));
        vTaskDelay(1500);
        assert(!usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        assert(usb_storage_service_stop()==ESP_OK);
        assert(usb_storage_service_last_speed_mbps()==0U);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="detached_only") {
        start();
        emit_device(TINYUSB_EVENT_DETACHED);
        vTaskDelay(2999);
        assert(!usb_storage_service_auto_return_requested());
        assert(!usb_storage_service_begin_runtime_return(false));
        // A duplicate notification must not reset the debounce.
        emit_device(TINYUSB_EVENT_DETACHED);
        vTaskDelay(1);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="initial_detach") {
        no_host=true;
        start();
        emit_device(TINYUSB_EVENT_DETACHED);
        vTaskDelay(4000);
        assert(!usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(true));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="detach_reconnect") {
        start();
        emit_device(TINYUSB_EVENT_DETACHED);
        vTaskDelay(1500);
        emit_device(TINYUSB_EVENT_ATTACHED);
        vTaskDelay(3000);
        assert(!usb_storage_service_auto_return_requested());
        assert(!usb_storage_service_begin_runtime_return(false));
        emit_device(TINYUSB_EVENT_DETACHED);
        vTaskDelay(3000);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        // A reconnect after the UI queued the worker also cancels the stop.
        emit_device(TINYUSB_EVENT_ATTACHED);
        assert(usb_storage_service_stop()!=ESP_OK && raw && lun && pullup);
        usb_storage_service_cancel_runtime_return();
        vTaskDelay(1000);
        assert(!usb_storage_service_auto_return_requested());
        eject(); assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="stale_detach") {
        start();
        emit_device(TINYUSB_EVENT_DETACHED);
        // TinyUSB reports configuration recovered before delivering ATTACHED.
        configured=true;
        vTaskDelay(100);
        assert(!usb_storage_service_auto_return_requested());
        assert(!usb_storage_service_begin_runtime_return(false));
        configured=false; // no fresh release event: stale one must stay revoked
        vTaskDelay(3000);
        assert(!usb_storage_service_auto_return_requested());
        assert(!usb_storage_service_begin_runtime_return(false));
        emit_device(TINYUSB_EVENT_ATTACHED);
        eject(); assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="owner_reclaim") {
        start();
        emit_owner(TINYUSB_MSC_EVENT_MOUNT_COMPLETE,TINYUSB_MSC_STORAGE_MOUNT_APP);
        vTaskDelay(250);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        emit_owner(TINYUSB_MSC_EVENT_MOUNT_START,TINYUSB_MSC_STORAGE_MOUNT_USB);
        assert(usb_storage_service_stop()!=ESP_OK && raw && lun && pullup);
        usb_storage_service_cancel_runtime_return();
        emit_owner(TINYUSB_MSC_EVENT_MOUNT_COMPLETE,TINYUSB_MSC_STORAGE_MOUNT_USB);
        vTaskDelay(4000);
        assert(!usb_storage_service_auto_return_requested());
        eject(); assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="task_create_retry") {
        start();
        emit_owner(TINYUSB_MSC_EVENT_MOUNT_COMPLETE,TINYUSB_MSC_STORAGE_MOUNT_APP);
        vTaskDelay(250);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        // settings_app cancels the transition when xTaskCreate() fails.
        usb_storage_service_cancel_runtime_return();
        assert(!usb_storage_service_auto_return_requested() && raw && lun && pullup);
        vTaskDelay(999);
        assert(!usb_storage_service_auto_return_requested());
        vTaskDelay(1);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="automatic_delete_retry") {
        start();
        emit_device(TINYUSB_EVENT_DETACHED);
        vTaskDelay(3000);
        assert(usb_storage_service_begin_runtime_return(false));
        fail_delete=true;
        assert(usb_storage_service_stop()!=ESP_OK && raw && lun && driver && !pullup);
        usb_storage_service_cancel_runtime_return();
        assert(!usb_storage_service_auto_return_requested());
        fail_delete=false;
        vTaskDelay(1000);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="disconnect_failure") {
        start();
        emit_device(TINYUSB_EVENT_DETACHED);
        vTaskDelay(3000);
        assert(usb_storage_service_begin_runtime_return(false));
        fail_disconnect=true;
        assert(usb_storage_service_stop()!=ESP_OK && raw && lun && driver && pullup);
        usb_storage_service_cancel_runtime_return();
        fail_disconnect=false;
        vTaskDelay(1000);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="reconnect_during_close") {
        start();
        emit_device(TINYUSB_EVENT_DETACHED);
        vTaskDelay(3000);
        assert(usb_storage_service_begin_runtime_return(false));
        reconnect_during_close=true;
        assert(usb_storage_service_stop()!=ESP_OK && raw && lun && driver);
        usb_storage_service_cancel_runtime_return();
        vTaskDelay(2999);
        assert(!usb_storage_service_auto_return_requested());
        vTaskDelay(1);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="tick_wrap") {
        start();
        ticks=UINT32_MAX-100;
        emit_device(TINYUSB_EVENT_DETACHED);
        vTaskDelay(2999);
        assert(!usb_storage_service_auto_return_requested());
        vTaskDelay(1);
        assert(usb_storage_service_auto_return_requested());
        assert(usb_storage_service_begin_runtime_return(false));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="boot_service") {
        assert(usb_storage_service_start()==ESP_OK);
        assert(raw && lun);
        eject(); assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="delete_busy") {
        start(); eject(); fail_delete=true;
        assert(usb_storage_service_stop()!=ESP_OK && raw && lun && driver);
        usb_storage_service_cancel_runtime_return();
        assert(usb_storage_service_is_active());
        fail_delete=false;
        assert(usb_storage_service_begin_runtime_return(true));
        assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else if(test=="uninstall_failure") {
        start(); eject(); fail_uninstall=true;
        assert(usb_storage_service_stop()==ESP_OK && !raw && !lun && driver);
        usb_storage_service_finish_runtime_return(true);
        assert(!usb_storage_service_blocks_normal_runtime());
        fail_uninstall=false;
        start(); eject(); assert(usb_storage_service_stop()==ESP_OK);
        usb_storage_service_finish_runtime_return(true); normal();
    } else {
        fail_install=test=="install_failure" || test=="rollback_busy";
        fail_callback=test=="callback_failure";
        fail_delete=test=="rollback_busy";
        assert(usb_storage_service_begin_runtime_transition());
        assert(usb_storage_service_start()!=ESP_OK);
        usb_storage_service_cancel_runtime_transition();
        if(fail_delete) {
            assert(raw && lun && usb_storage_service_has_raw_owner());
            assert(usb_storage_service_blocks_normal_runtime());
            assert(!usb_storage_service_begin_runtime_transition());
        } else normal();
    }
}
'''
with tempfile.TemporaryDirectory() as td:
    temp = Path(td)
    (temp / "mock.h").write_text(mock)
    for name in ("sdkconfig.h", "esp_err.h", "driver/sdmmc_host.h", "esp_log.h",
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
                 "install_failure", "callback_failure", "early_eject", "rollback_busy",
                 "detached_only", "initial_detach", "detach_reconnect", "stale_detach",
                 "owner_reclaim", "task_create_retry", "automatic_delete_retry",
                 "disconnect_failure", "reconnect_during_close", "tick_wrap"):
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
