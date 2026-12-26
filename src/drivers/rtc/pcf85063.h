#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

struct Pcf85063DateTime
{
    uint16_t year;   // 2000~2099
    uint8_t month;   // 1~12
    uint8_t day;     // 1~31
    uint8_t hour;    // 0~23
    uint8_t minute;  // 0~59
    uint8_t second;  // 0~59
    uint8_t weekday; // 0=星期日，6=星期六；写入时由日期自动重算
};

struct Pcf85063AlarmStatus
{
    uint8_t control2 = 0U;
    bool enabled = false;
    bool flagged = false;
};

// 注册并启动 RTC；通信正常即返回成功，时间是否有效由读取接口单独报告。
esp_err_t pcf85063_init();
bool pcf85063_is_ready();

// 连续读取秒至年寄存器。valid=false 表示振荡停止或日期时间字段无效。
esp_err_t pcf85063_get_datetime(Pcf85063DateTime *out_time, bool *out_valid);

// 设置 RTC 日期时间并清除振荡停止标志，成功后立即恢复走时。
esp_err_t pcf85063_set_datetime(const Pcf85063DateTime *time);

// 按秒/分/时/日精确设置 Alarm，星期字段禁用；写入后回读寄存器与 AIE 验证。
esp_err_t pcf85063_set_alarm(const Pcf85063DateTime *time);
// 读取已武装的 Alarm 目标（秒/分/时/日）；星期字段恒为禁用，年月由调用方补齐。
esp_err_t pcf85063_get_alarm_time(Pcf85063DateTime *out_time);
// 关闭 Alarm 中断并清除 AF，释放与 AXP2101 共用的 IRQ 线。
esp_err_t pcf85063_disable_alarm();
esp_err_t pcf85063_get_alarm_status(Pcf85063AlarmStatus *out_status);
