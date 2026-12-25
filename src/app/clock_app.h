#pragma once

#include "esp_err.h"

// 时钟 APP：RTC 显示、手动校时、定时开机与 NTP 网络对时。
esp_err_t clock_app_register();
