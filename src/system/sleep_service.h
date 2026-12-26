#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

// 睡眠关机：无用户操作达到设定分钟数后，保存现场并通过 AXP2101 关断整机电源。
//
// S31 硬件说明：
// - 电源键接在 AXP2101 PWRON 上，没有独立主控 GPIO；关机后只能按电源键重新开机。
// - PCF85063 的 INT 没有连到主控，硬件上无法做到定时开机（RTC 闹钟唤醒），
//   因此本工程不提供「定时开机」功能，也不需要在关机前武装 RTC Alarm。
// - 与 FakePod_Custom 的 Deep-sleep 方案不同：这里不使用 esp_deep_sleep_start，
//   也不需要 ext1/K1 唤醒配置。关断后整机接近 0 功耗，且无法定时自动开机。
// - 关机前必须把播放现场（选曲/进度/音量/循环）写入 NVS 并落盘，否则开机会丢失现场。
//
// 档位为运行时状态（不存 NVS）：0 = 关闭，其余取值 30/60/90/120 分钟。
// 关机/复位后 RAM 丢失，定时自动失效（一次性）。
// 到点后即使正在播放音乐也会触发睡眠（不被播放状态抑制）；息屏/AOD/锁屏照常生效。

esp_err_t sleep_service_init(void);             // 开机调用：记录状态、启动计时
uint8_t   sleep_service_get_timer_minutes(void);// 当前定时档位（运行时）
bool      sleep_service_set_timer_minutes(uint8_t minutes); // 设置档位并重置计时；非法值返回 false
void      sleep_service_notify_user_activity(void); // 电源键/辅助键/触摸等用户活动时重置计时
void      sleep_service_update(void);           // 系统循环每轮调用：检查是否到点
void      sleep_service_reset_timer(void);      // 重置计时，避免刚启用就触发

// 立即执行一次完整软件关机：显示动画、保存现场、关闭外设，再由 AXP2101 断电。
// 正常不会返回；若 PMU 未断电则返回错误并恢复界面，允许再次发起关机。
esp_err_t sleep_service_power_off_now(void);
