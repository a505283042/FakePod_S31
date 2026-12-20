#!/usr/bin/env python3
"""Host register and AudioTask control-flow mocks (no ESP-IDF needed)."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

def extract(source, start, end):
    i = source.index(start)
    return source[i:source.index(end, i + len(start))]

def run(name, code):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / (name + ".cpp")
        path.write_text('#include "src/audio/dac_clock_policy.h"\n' + code, encoding="utf-8")
        exe = Path(tmp) / (name + ".exe")
        subprocess.run(["g++", "-std=c++11", "-fsanitize=undefined", "-I", str(ROOT),
                        str(path), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)

driver = (ROOT / "src/drivers/audio/cs43131.cpp").read_text(encoding="utf-8")
service = (ROOT / "src/audio/audio_service.cpp").read_text(encoding="utf-8")
regs = "\n".join(line for line in driver.splitlines() if line.startswith("static constexpr uint32_t REG_"))
driver_stub = r'''#include <cassert>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>
#include <utility>
using esp_err_t=int;
constexpr int ESP_OK=0, ESP_FAIL=1, ESP_ERR_INVALID_STATE=2, ESP_ERR_NOT_SUPPORTED=3, ESP_ERR_TIMEOUT=4;
#define ESP_LOGI(...) do{}while(0)
#define ESP_LOGW(...) do{}while(0)
#define ESP_LOGE(...) do{}while(0)
#define APP_DIAG_AUDIO_POP 0
#define pdMS_TO_TICKS(x) (x)
static void vTaskDelay(int){}
static const char *esp_err_to_name(int){return "mock";}
static bool g_ready=true, g_pll_active=false, g_pll_fallback=false;
static void *g_device=(void*)1;
struct AudioRateProfile { uint8_t cs43131_asp_sprate; };
static bool audio_rate_profile_get(uint32_t r, AudioRateProfile *p){
 switch(r){case 32000:p->cs43131_asp_sprate=0;return true;
 case 44100:p->cs43131_asp_sprate=1;return true;
 case 48000:p->cs43131_asp_sprate=2;return true;
 case 88200:p->cs43131_asp_sprate=3;return true;
 case 96000:p->cs43131_asp_sprate=4;return true;
 case 176400:p->cs43131_asp_sprate=5;return true;
 case 192000:p->cs43131_asp_sprate=6;return true;default:return false;}
}
@@REG_CONSTANTS@@
static std::unordered_map<uint32_t,uint8_t> regs;
static std::vector<std::pair<uint32_t,uint8_t>> writes;
static uint8_t sticky=0;
static int pll_outcome=0; // 0 lock, 1 error, 2 timeout
static bool locked_seen=false;
static bool fail_direct=false;
static uint32_t fail_register=0;
static esp_err_t cs43131_read_reg(uint32_t r,uint8_t *v){
 if(r==REG_INTERRUPT_STATUS_1){*v=sticky; sticky=0;if(*v&4)locked_seen=true;}
 else {*v=regs[r];} return ESP_OK;
}
static esp_err_t cs43131_write_reg(uint32_t r,uint8_t v){
 writes.emplace_back(r,v);
 if((fail_direct&&r==REG_SYSTEM_CLOCKING&&v==0)||r==fail_register)return ESP_FAIL;
 if(r==REG_POWER_DOWN && (regs[r]&8) && !(v&8))sticky|=0x10;
 if(r==REG_PLL_START && v==1){assert((regs[REG_POWER_DOWN]&4)==0);assert(regs[REG_SYSTEM_CLOCKING]==6);if(pll_outcome==0)sticky|=4;else if(pll_outcome==1)sticky|=2;}
 if(r==REG_SYSTEM_CLOCKING && v==5)assert(locked_seen);
 if(r==REG_PLL_START && v==0)assert(regs[REG_SYSTEM_CLOCKING]!=5);
 if(r==REG_POWER_DOWN && (v&8))assert((v&4)!=0);
 regs[r]=v;return ESP_OK;
}
static esp_err_t verify_reg(uint32_t r,uint8_t v){uint8_t a=0;auto ret=cs43131_read_reg(r,&a);return ret==ESP_OK&&a==v?ESP_OK:ESP_FAIL;}
static void reset(int outcome=0){regs.clear();regs[REG_POWER_DOWN]=0xFE;regs[REG_SYSTEM_CLOCKING]=6;regs[REG_INTERRUPT_MASK_1]=0xFF;regs[REG_PLL_MODE]=0x13;writes.clear();sticky=0;locked_seen=false;fail_direct=false;fail_register=0;pll_outcome=outcome;g_pll_active=g_pll_fallback=false;}
static int count_write(uint32_t r,uint8_t v){int n=0;for(auto w:writes)if(w.first==r&&w.second==v)++n;return n;}
'''.replace("@@REG_CONSTANTS@@", regs)
driver_main = r'''int main(){
 for(auto r:{32000U,44100U,48000U,88200U,96000U,176400U,192000U}) {
  reset();assert(cs43131_prepare_pcm_playback_32bit(r,false)==ESP_OK);
  assert(!cs43131_is_pll_active()&&!cs43131_is_pll_fallback());
  assert(regs[REG_SYSTEM_CLOCKING]==0&&count_write(REG_PLL_START,1)==0);
  assert(cs43131_finish_pcm_playback()==ESP_OK);
  reset();assert(cs43131_prepare_pcm_playback_32bit(r,true)==ESP_OK);
  const bool expect=(r==44100||r==88200||r==176400);
  assert(cs43131_is_pll_active()==expect);
  assert(!cs43131_is_pll_fallback());
  assert(regs[REG_SYSTEM_CLOCKING]==(expect?5:0));
  if(expect){
    assert(regs[0x040002]==3&&regs[0x030008]==10&&regs[0x030002]==0&&regs[0x030003]==0&&regs[0x030004]==0x80&&regs[0x030005]==0x49&&regs[0x03000A]==118&&(regs[0x03001B]&2));
    assert(!(regs[REG_INTERRUPT_MASK_1]&6)&&count_write(REG_PLL_START,1)==1);
  }
  assert(cs43131_finish_pcm_playback()==ESP_OK);
  assert(regs[REG_SYSTEM_CLOCKING]==6&&(regs[REG_POWER_DOWN]&0x0C)==0x0C&&!cs43131_is_pll_active());
 }
 for(int outcome:{1,2}) {
  reset(outcome);assert(cs43131_prepare_pcm_playback_32bit(44100,true)==ESP_OK);
  assert(!cs43131_is_pll_active()&&cs43131_is_pll_fallback());
  assert(regs[REG_SYSTEM_CLOCKING]==0&&(regs[REG_POWER_DOWN]&4)&&count_write(REG_SYSTEM_CLOCKING,5)==0);
  assert(cs43131_finish_pcm_playback()==ESP_OK);
 }
 reset(2);fail_direct=true;assert(cs43131_prepare_pcm_playback_32bit(44100,true)!=ESP_OK);
 reset();fail_register=0x030004;assert(cs43131_prepare_pcm_playback_32bit(44100,true)==ESP_OK&&cs43131_is_pll_fallback());
 reset();regs[REG_POWER_DOWN]&=~0x10;assert(cs43131_prepare_pcm_playback_32bit(44100,true)==ESP_ERR_INVALID_STATE);
 puts("PASS DAC clock driver: direct all rates, PLL auto family, register values, error + timeout fallback, unsafe power state, PLL shutdown");
}
'''
driver_code = (driver_stub + extract(driver, "static esp_err_t cs43131_start_pll_22m5792()", "esp_err_t cs43131_enable_asp_input()")
               + extract(driver, "esp_err_t cs43131_finish_pcm_playback()", "bool cs43131_is_ready()")
               + driver_main)
run("dac-clock-driver", driver_code)

service_stub = r'''#include <cassert>
#include <cstdio>
#include <cstdint>
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_FAIL=1;
#define ESP_LOGI(...) do{}while(0)
#define ESP_LOGW(...) do{}while(0)
#define ESP_LOGE(...) do{}while(0)
#define pdMS_TO_TICKS(x) (x)
struct AudioRequest{uint32_t request_id=10;bool dac_pll_auto=false;};
enum class AudioPlaybackState{Playing,Paused,Prepared,Ready};
static AudioPlaybackState g_task_state=AudioPlaybackState::Playing;
static uint32_t g_task_last_request_id=0,g_bt_sink_output_rate=0,g_bt_sink_retry_due=0,g_task_playback_revision=7;
static uint64_t g_bt_sink_fft_frames=0;
static uint16_t g_task_bits_per_sample=24,g_task_channels=2;
static bool g_task_dac_pll_auto=false,g_pipeline_i2s_started=true,g_pipeline_headphone_enabled=true,g_video_mp3_active=false,g_nsf_active=false,g_bt_sink_output_active=false,g_music_bt_only=false;
static uint32_t rate_hz=44100; static bool pll=false,decoder_open=true;
static int g_decoder=0,stops=0,starts=0,shutdown_rc=0,fail_start_count=0,fail_streams=0,published=0;
static bool completed=false,success=false,arm=false,bt_profile=false;
static uint64_t play_frame=45000;
static const char *esp_err_to_name(int){return "mock";}
static uint32_t i2s_output_sample_rate_hz(){return rate_hz;}
static bool cs43131_is_pll_active(){return pll;}
static bool pcm_decoder_is_open(int*){return decoder_open;}
static void audio_request_complete(AudioRequest*,bool ok,esp_err_t){completed=true;success=ok;}
static void audio_task_publish_snapshot(){published++;}
static esp_err_t audio_task_shutdown_output_hardware(uint32_t,const char*){stops++;g_pipeline_headphone_enabled=false;g_pipeline_i2s_started=false;pll=false;return shutdown_rc;}
static esp_err_t audio_task_start_output_hardware(uint32_t r,uint16_t,uint16_t,const char*,const AudioRequest*,bool run,const char*,bool,bool,bool sink){
 starts++;if(fail_start_count>0){fail_start_count--;return ESP_FAIL;}
 g_pipeline_headphone_enabled=g_pipeline_i2s_started=true;pll=dac_clock::uses_pll(g_task_dac_pll_auto,r);arm=run;bt_profile=sink;return ESP_OK;
}
static void audio_task_fail_stream(esp_err_t,const char*){fail_streams++;}
static size_t bt_audio_sink_trim_latency(uint32_t){return 0;}
static void audio_spectrum_snapshot_reset(uint32_t,uint32_t,uint32_t){}
static uint32_t xTaskGetTickCount(){return 10;}
static void reset(uint32_t r=44100){g_task_state=AudioPlaybackState::Playing;g_task_dac_pll_auto=false;g_pipeline_i2s_started=true;g_pipeline_headphone_enabled=true;g_video_mp3_active=g_nsf_active=g_bt_sink_output_active=g_music_bt_only=false;rate_hz=r;pll=false;decoder_open=true;stops=starts=shutdown_rc=fail_start_count=fail_streams=published=0;completed=success=arm=bt_profile=false;}
'''
service_main = r'''int main(){
 AudioRequest req;req.dac_pll_auto=true;
 reset();audio_task_handle_set_dac_pll_auto(&req);assert(success&&pll&&stops==1&&starts==1&&arm&&play_frame==45000&&g_task_playback_revision==7);
 reset(96000);audio_task_handle_set_dac_pll_auto(&req);assert(success&&g_task_dac_pll_auto&&!pll&&stops==0&&starts==0);
 reset();g_task_state=AudioPlaybackState::Paused;audio_task_handle_set_dac_pll_auto(&req);assert(success&&pll&&!arm&&g_task_state==AudioPlaybackState::Paused);
 reset();g_pipeline_headphone_enabled=false;audio_task_handle_set_dac_pll_auto(&req);assert(success&&g_task_dac_pll_auto&&starts==0);
 reset();g_video_mp3_active=true;audio_task_handle_set_dac_pll_auto(&req);assert(success&&g_task_dac_pll_auto&&starts==0);
 reset();g_bt_sink_output_active=true;audio_task_handle_set_dac_pll_auto(&req);assert(success&&pll&&bt_profile&&arm);
 reset();fail_start_count=1;audio_task_handle_set_dac_pll_auto(&req);assert(completed&&!success&&!g_task_dac_pll_auto&&!pll&&starts==2&&fail_streams==0);
 reset();shutdown_rc=ESP_FAIL;audio_task_handle_set_dac_pll_auto(&req);assert(completed&&!success&&starts==0&&fail_streams==1);
 reset();g_task_dac_pll_auto=true;pll=true;req.dac_pll_auto=false;audio_task_handle_set_dac_pll_auto(&req);assert(success&&!pll&&stops==1&&starts==1);
 puts("PASS DAC clock AudioTask: live/local, pause, other family, idle, video deferred, sink, rollback and hardware error");
}
'''
service_code = (service_stub + extract(service, "static void audio_task_handle_set_dac_pll_auto(", "static void audio_task_handle_set_mute(")
                + service_main)
run("dac-clock-service", service_code)

wrapper_stub = r'''#include <cassert>
#include <cstdint>
#include <cstdio>
using esp_err_t=int;
constexpr int ESP_OK=0, ESP_FAIL=1, ESP_ERR_INVALID_STATE=2;
#define ESP_LOGW(...) do{}while(0)
struct AudioRequest {};
static bool g_dac_clock_asp_fallback=false, g_task_dac_pll_auto=true;
static bool superseded=false, timing_error=false;
static int first_rc=ESP_OK, second_rc=ESP_OK, starts=0, snapshots=0;
static bool last_auto=false;
static void audio_task_publish_snapshot(){++snapshots;}
static bool audio_task_transport_request_superseded(const AudioRequest*,const char*){return superseded;}
static esp_err_t audio_task_start_output_hardware_once(uint32_t,uint16_t,uint16_t,const char*,const AudioRequest*,bool,const char*,bool,bool,bool,bool mode,bool *retry){
 last_auto=mode; ++starts; *retry=starts==1&&timing_error&&mode; return starts==1?first_rc:second_rc;
}
static void reset(){superseded=timing_error=false;first_rc=second_rc=ESP_OK;starts=snapshots=0;}
'''
wrapper_main = r'''int main(){
 AudioRequest req;
 #define START() audio_task_start_output_hardware(44100,24,2,"mock",&req,true,"mock")
 reset();assert(START()==ESP_OK&&starts==1&&last_auto&&snapshots==1&&!g_dac_clock_asp_fallback);
 reset();first_rc=ESP_FAIL;timing_error=true;assert(START()==ESP_OK&&starts==2&&!last_auto&&snapshots==1&&g_dac_clock_asp_fallback);
 reset();first_rc=ESP_FAIL;assert(START()==ESP_FAIL&&starts==1&&snapshots==0&&!g_dac_clock_asp_fallback);
 reset();first_rc=second_rc=ESP_FAIL;timing_error=true;assert(START()==ESP_FAIL&&starts==2&&snapshots==0&&!g_dac_clock_asp_fallback);
 reset();first_rc=ESP_FAIL;timing_error=superseded=true;assert(START()==ESP_ERR_INVALID_STATE&&starts==1&&snapshots==0&&!g_dac_clock_asp_fallback);
 puts("PASS DAC clock bounded ASP retry: success, unrelated failure, retry failure, superseded request");
}
'''
run("dac-clock-wrapper", wrapper_stub + extract(service, "static esp_err_t audio_task_start_output_hardware(", "static bool nas_mp3_index_allows_cbr_seek") + wrapper_main)
