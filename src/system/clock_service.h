#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "pcf85063.h"

static constexpr size_t CLOCK_NTP_SERVER_MAX = 64U;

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

// 启动时加载 NVS 中保存的 NTP 服务器配置。
esp_err_t clock_service_init();
void clock_service_update();

// 所有界面均通过该接口直接读取 PCF85063，不使用 ESP32 软件时间维持显示。
esp_err_t clock_service_get_datetime(Pcf85063DateTime *out_time, bool *out_valid);
esp_err_t clock_service_set_datetime(const Pcf85063DateTime *time);
uint8_t clock_service_weekday_for_date(uint16_t year, uint8_t month, uint8_t day);
const char *clock_service_weekday_name(uint8_t weekday);

// 首次 Wi-Fi 联网自动对时，也可由时钟 APP 手动发起。服务器可为公网域名或路由器 IP。
esp_err_t clock_service_request_ntp_sync();
esp_err_t clock_service_set_ntp_server(const char *server);
void clock_service_get_ntp_snapshot(ClockNtpSnapshot *out_snapshot);
const char *clock_service_ntp_state_name(ClockNtpState state);
