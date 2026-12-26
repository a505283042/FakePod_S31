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

// 注册并启动 RTC；通信正常即返回成功，时间是否有效由读取接口单独报告。
esp_err_t pcf85063_init();
bool pcf85063_is_ready();

// 连续读取秒至年寄存器。valid=false 表示振荡停止或日期时间字段无效。
esp_err_t pcf85063_get_datetime(Pcf85063DateTime *out_time, bool *out_valid);

// 设置 RTC 日期时间并清除振荡停止标志，成功后立即恢复走时。
esp_err_t pcf85063_set_datetime(const Pcf85063DateTime *time);
