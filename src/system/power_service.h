#pragma once

#include "esp_err.h"

// ESP32-S31 硬件：上方电源键直接接 AXP2101 PWRKEY，主控无独立 GPIO。
// 短按/2.5 秒长按事件通过 I2C0 读取 AXP2101 中断状态获得。
// 长按后由软件完成音频、网络和 NVS 收尾，再命令 PMU 断电；6 秒硬断电仍作为硬件兜底。
// 不在 ISR 中访问 NVS。
esp_err_t power_service_init();

// READY 后每轮调用；内部限频 50ms 轮询 AXP2101 电源键中断。
void power_service_update();
