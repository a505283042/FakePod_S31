#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "pcf85063.h"

// bit0=星期日，bit1=星期一，…，bit6=星期六。
static constexpr uint8_t CLOCK_WEEKDAY_MASK_MON_FRI = 0x3EU;
static constexpr size_t CLOCK_NTP_SERVER_MAX = 64U;

enum class ClockWakeMode : uint8_t {
    Disabled = 0,
    Once,
    Weekdays,
    Custom,
};

struct ClockWakeSettings {
    ClockWakeMode mode = ClockWakeMode::Disabled;
    uint8_t hour = 7U;
    uint8_t minute = 0U;
    uint8_t second = 0U;
    uint8_t week_mask = CLOCK_WEEKDAY_MASK_MON_FRI;
    // 由 RTC 定时开机唤醒后是否自动开始播放。
    bool auto_play = false;
};

enum class ClockNtpState : uint8_t {
    Idle = 0,
    Syncing,
    Success,
    Failed,
};

struct ClockNtpSnapshot {
    ClockNtpState state = ClockNtpState::Idle;
    esp_err_t last_error = ESP_OK;
    char server[CLOCK_NTP_SERVER_MAX] = {};
};

// 启动时加载 NVS，并先消费 RTC Alarm 唤醒证据再释放共享 IRQ。
esp_err_t clock_service_init();
void clock_service_update();

// 所有界面均通过该接口直接读取 PCF85063，不使用 ESP32 软件时间维持显示。
esp_err_t clock_service_get_datetime(Pcf85063DateTime *out_time, bool *out_valid);
esp_err_t clock_service_set_datetime(const Pcf85063DateTime *time);
// 把 RTC 日期时间换算为本地时间秒计数；仅用于计算相对时长（如低功耗睡眠剩余秒数）。
int64_t clock_service_seconds_from_datetime(const Pcf85063DateTime &time);
uint8_t clock_service_weekday_for_date(uint16_t year, uint8_t month, uint8_t day);
const char *clock_service_weekday_name(uint8_t weekday);

void clock_service_get_wake_settings(ClockWakeSettings *out_settings);
esp_err_t clock_service_set_wake_settings(const ClockWakeSettings &settings);
// 根据当前 RTC 时间预览下一次唤醒；未启用时返回 ESP_ERR_INVALID_STATE。
esp_err_t clock_service_get_next_wake(Pcf85063DateTime *out_time);
// 从已武装的 Alarm 寄存器还原完整目标时间与秒计数：Alarm 只保存“日/时/分/秒”，
// 年月按当前 RTC 时间补齐，日期已过则顺延一个月。用于低功耗睡眠分段唤醒校对。
esp_err_t clock_service_get_armed_alarm_target(Pcf85063DateTime *out_target, int64_t *out_epoch);
// 仅当本次开机确实由定时唤醒（PCF85063 Alarm 或低功耗睡眠的 SoC 定时器）且
// 设置里开启了自动启播时返回 true；结果只返回一次，
// 调用方（运行期）据此决定是否在 READY 后开始播放。
bool clock_service_consume_alarm_autoplay();

// 共用软件关机在 PMIC 断电或进入低功耗睡眠前调用。失败时调用方必须中止关机。
esp_err_t clock_service_prepare_power_off();
// PMU 未真正断电时撤销本次 Alarm，避免设备运行期间残留唤醒源。
void clock_service_abort_power_off();
const char *clock_service_wake_mode_name(ClockWakeMode mode);

// 首次 Wi-Fi 联网自动对时，也可由时钟 APP 手动发起。服务器可为公网域名或路由器 IP。
esp_err_t clock_service_request_ntp_sync();
esp_err_t clock_service_set_ntp_server(const char *server);
void clock_service_get_ntp_snapshot(ClockNtpSnapshot *out_snapshot);
const char *clock_service_ntp_state_name(ClockNtpState state);
