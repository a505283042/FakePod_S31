#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

// 睡眠关机：无用户操作达到设定分钟数后，保存现场并进入关机流程。
// 关机方式由“是否设置定时开机”自动选择：
// - 未设置定时开机：AXP2101 关断整机电源，按电源键重新开机（整机接近 0 功耗）。
// - 已设置定时开机：PMIC 保持供电，SoC 进入 deep sleep，由内部 RTC 定时器在
//   闹钟时刻唤醒。本板没有 PCF85063 INT 到主控，因此不依赖 RTC 中断引脚。
//
// S31 硬件说明：
// - 电源键接在 AXP2101 PWRON 上，没有独立主控 GPIO；deep sleep 期间主控无法
//   感知按键（GPIO49 不是 RTC IO，不能做 ext1 唤醒），长按 6 秒仍由 PMU 硬断电。
// - 内部 RTC 定时器来自 RC 慢时钟，长时间睡眠会累积温漂；因此低功耗睡眠采用
//   “分段入睡”：每段最多 5 分钟，醒来先读 PCF85063 核对剩余时间，未到点继续睡。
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

// 立即执行一次完整软件关机：显示动画、保存现场、关闭外设，
// 再按是否设置定时开机选择 deep sleep（PMIC 保持供电）或 AXP2101 断电。
// 正常不会返回；若两条路径都失败则返回错误并恢复界面，允许再次发起关机。
esp_err_t sleep_service_power_off_now(void);

// 低功耗睡眠分段唤醒的早期处理，必须在 app_main 进入完整开机流程之前调用。
// 未到闹钟时间时直接重新入睡（不会返回）；到点则记录定时唤醒证据并返回 false，
// 让开机流程继续。非定时器唤醒（冷启动/PMU 断电后按键开机）立即返回 false。
bool sleep_service_handle_deep_sleep_resume(void);

// 本次开机是否由低功耗睡眠的定时器唤醒且已到闹钟时间；供 clock_service
// 在 PCF85063 AF 未及时置位时判定自动启播，只返回一次。
bool sleep_service_take_timer_wake_evidence(void);
