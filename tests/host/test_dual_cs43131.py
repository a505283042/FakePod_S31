"""Compile the actual group DAC driver against a fault-injecting I2C mock.
This validates control logic, NOT electrical configuration or ESP-IDF timing.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
headers = {
    "esp_err.h": """#pragma once
using esp_err_t = int;
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE,
       ESP_ERR_NOT_FOUND, ESP_ERR_NOT_SUPPORTED, ESP_ERR_TIMEOUT };
inline const char *esp_err_to_name(int) { return "mock"; }
""",
    "driver/gpio.h": """#pragma once
#include <stdint.h>
#include "esp_err.h"
using gpio_num_t = int;
enum { GPIO_MODE_OUTPUT = 1 };
struct gpio_config_t { uint64_t pin_bit_mask; int mode; };
esp_err_t gpio_config(const gpio_config_t *);
esp_err_t gpio_set_level(gpio_num_t, int);
""",
    "driver/i2c_master.h": """#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
struct MockDac;
using i2c_master_dev_handle_t = MockDac *;
esp_err_t i2c_master_transmit(MockDac *, const uint8_t *, size_t, int);
esp_err_t i2c_master_receive(MockDac *, uint8_t *, size_t, int);
""",
    "esp_log.h": """#pragma once
template<class... T> void mock_log(T...) {}
#define ESP_LOGI(...) mock_log(__VA_ARGS__)
#define ESP_LOGW(...) mock_log(__VA_ARGS__)
#define ESP_LOGE(...) mock_log(__VA_ARGS__)
""",
    "esp_rom_sys.h": """#pragma once
void esp_rom_delay_us(unsigned);
""",
    "freertos/FreeRTOS.h": """#pragma once
#include <stdint.h>
using TickType_t = uint32_t;
#define portTICK_PERIOD_MS 10U
#define pdMS_TO_TICKS(ms) ((ms)/portTICK_PERIOD_MS)
""",
    "freertos/task.h": """#pragma once
#include "FreeRTOS.h"
TickType_t xTaskGetTickCount();
void vTaskDelay(TickType_t);
""",
}
harness = r'''
#include <cassert>
#include <cstring>
#include <map>
#include "cs43131.h"
#include "i2c_bus.h"
#include "driver/gpio.h"
#include "freertos/task.h"

struct MockDac {
    std::map<unsigned, unsigned> reg;
    unsigned cursor=0;
    unsigned pdn_ticks=0;
    unsigned done_reads=0;
    unsigned own_delay=1;
    bool pending=false;
};
static MockDac l, r;
static unsigned ticks=0, reset_level=0, clock_delay=0;
static bool missing_right=false, right_write_fault=false, right_never_done=false;

esp_err_t gpio_config(const gpio_config_t *) { return ESP_OK; }
esp_err_t gpio_set_level(gpio_num_t pin, int state) { assert(pin==53); reset_level=state; return ESP_OK; }
TickType_t xTaskGetTickCount() { return ticks; }
void vTaskDelay(TickType_t n) { ticks+=n; }
void esp_rom_delay_us(unsigned us) { clock_delay=us; }

esp_err_t i2c_bus_init_secondary() { return ESP_OK; }
esp_err_t i2c_bus_probe_address_secondary(uint8_t a, int) {
    assert(a==0x30 || a==0x31);
    return a==0x31 && missing_right ? ESP_ERR_NOT_FOUND : ESP_OK;
}
esp_err_t i2c_bus_add_device_secondary(uint8_t a, MockDac **p) {
    *p=a==0x30 ? &l : &r; return ESP_OK;
}
esp_err_t i2c_master_transmit(MockDac *d, const uint8_t *b, size_t n, int) {
    assert(n==4 || n==5); assert(b[3]==0);
    unsigned a=(unsigned(b[0])<<16)|(unsigned(b[1])<<8)|b[2];
    d->cursor=a;
    if(n==5) {
        if(d==&r && right_write_fault && a==0x090001) return ESP_FAIL;
        if(a==0x020000 && (d->reg[a]&0x10)==0 && (b[4]&0x10)!=0) {
            d->pending=true; d->pdn_ticks=ticks+d->own_delay;
        }
        d->reg[a]=b[4];
    }
    return ESP_OK;
}
esp_err_t i2c_master_receive(MockDac *d, uint8_t *b, size_t n, int) {
    assert(n==1);
    if(d->cursor==0x0F0000) {
        bool done=d->pending && ticks>=d->pdn_ticks && !(d==&r && right_never_done);
        *b=done ? 1 : 0;
        if(done) { d->pending=false; ++d->done_reads; }
    } else {
        *b=d->reg[d->cursor];
        if(d->cursor==0x0F0001) d->reg[d->cursor]=0;
    }
    return ESP_OK;
}
static void init(MockDac &d) {
    d.reg={{0x010000,0x43},{0x010001,0x13},{0x010002,0x10},{0x020000,0xFE}};
}
static void start(unsigned rate) {
    assert(cs43131_prepare_pcm_playback_32bit(rate)==ESP_OK);
    assert(clock_delay>=150);
    assert(cs43131_enable_asp_input()==ESP_OK);
    assert(cs43131_prepare_headphone_playback(Cs43131OutputProfile::NormalHeadphones)==ESP_OK);
}
int main(int argc,char **argv) {
    assert(argc==2); init(l); init(r); r.own_delay=3;
    missing_right=strcmp(argv[1],"missing")==0;
    if(missing_right) {
        assert(cs43131_init()!=ESP_OK && !cs43131_is_ready() && reset_level==0);
        assert(cs43131_init()!=ESP_OK);
        return 0;
    }
    assert(cs43131_init()==ESP_OK && cs43131_is_ready() && reset_level==1);
    start(44100);
    assert(l.reg[0x05000A]==7 && l.reg[0x05000B]==7);
    assert(r.reg[0x05000A]==15 && r.reg[0x05000B]==15);
    for(auto d:{&l,&r}) {
        assert(d->reg[0x010006]==0 && (d->reg[0x020000]&8)!=0);
        assert(d->reg[0x01000B]==1 && d->reg[0x180009]==0x2F && d->reg[0x180040]==0xFE);
        assert(d->reg[0x080000]==0 && d->reg[0x0B0000]==0x1C);
    }
    if(strcmp(argv[1],"write_fault")==0) {
        right_write_fault=true;
        assert(cs43131_set_pcm_volume_attenuation(30)!=ESP_OK);
        assert(reset_level==0 && !cs43131_is_ready());
        assert(cs43131_set_pcm_mute(false)!=ESP_OK);
        return 0;
    }
    if(strcmp(argv[1],"pdn_timeout")==0) {
        right_never_done=true;
        assert(cs43131_power_down_headphone_playback()!=ESP_OK);
        assert(l.done_reads==1 && r.done_reads==0 && reset_level==0);
        return 0;
    }
    l.reg[0x0F0001]=0x08; r.reg[0x0F0001]=0x10;
    uint8_t status=0;
    assert(cs43131_read_asp_status(&status)==ESP_OK && status==0x18);
    assert(cs43131_set_pcm_volume_attenuation(80)==ESP_OK);
    assert(l.reg[0x090002]==80 && r.reg[0x090002]==80);
    assert(cs43131_switch_headphone_output_profile(Cs43131OutputProfile::HighImpedance)==ESP_OK);
    assert(l.done_reads==1 && r.done_reads==1);
    assert(l.reg[0x080000]==16 && r.reg[0x080000]==16);
    assert(cs43131_set_pcm_mute(false)==ESP_OK);
    assert(cs43131_switch_headphone_output_profile(Cs43131OutputProfile::NormalHeadphones)!=ESP_OK);
    assert(cs43131_set_pcm_mute(true)==ESP_OK);
    assert(cs43131_power_down_headphone_playback()==ESP_OK);
    assert(l.done_reads==2 && r.done_reads==2);
    assert(cs43131_finish_pcm_playback()==ESP_OK);
    assert(l.reg[0x010006]==6 && r.reg[0x010006]==6);
    start(96000);
    assert(l.reg[0x01000B]==4 && r.reg[0x01000B]==4);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as td:
    temp = Path(td)
    for path, body in headers.items():
        file = temp / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(body)
    source = temp / "mock.cpp"
    source.write_text(harness)
    target = temp / "dual_dac"
    include_dirs = [temp, root / "src/board", root / "src/drivers/i2c", root / "src/drivers/audio"]
    subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    *[str(a) for d in include_dirs for a in ("-I", d)],
                    str(source), str(root / "src/drivers/audio/cs43131.cpp"), "-o", str(target)], check=True)
    for case in ("normal", "missing", "write_fault", "pdn_timeout"):
        subprocess.run([str(target), case], check=True)
        print(f"PASS: dual DAC {case}")
