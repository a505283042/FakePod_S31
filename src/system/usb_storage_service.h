#pragma once

#include <stdint.h>
#include "esp_err.h"

// A failed MSC startup must not remount the VFS while a raw owner remains.
bool usb_storage_service_has_raw_owner();

// TF 卡 USB MSC 服务：既支持一次性重启维护模式，也支持正常系统运行时安全热接管/热归还。
// 两条路径都必须保证应用侧 VFS 与 TinyUSB raw block device 不并存。
esp_err_t usb_storage_service_start();
esp_err_t usb_storage_service_stop();

// 服务是否仍处于 MSC 生命周期；成功 stop 后变为 false。
bool usb_storage_service_is_active();

// Host-negotiated speed (480 HS, 12 FS, 0 not connected/unknown).
uint32_t usb_storage_service_connected_speed_mbps();
// Last completed enumeration in this MSC session; survives stop for return logs.
uint32_t usb_storage_service_last_speed_mbps();

// owner=APP 稳定250ms优先；已成功枚举的Host稳定断开且未重新配置3s也可归还。
// 未枚举Host时只允许手动归还，不触发自动恢复。
bool usb_storage_service_host_safe_to_return();

// 仅在安全释放证据稳定且未处于切换/重试等待时请求自动归还。
// 初始枚举抖动、Host重新连接、USB重新接管LUN均不得触发过期归还。
bool usb_storage_service_auto_return_requested();

// 正常系统热切换时先发布 transition gate，让 system_loop 停止 Player/Artwork/Lyrics 等业务调度。
bool usb_storage_service_begin_runtime_transition();
void usb_storage_service_cancel_runtime_transition();
void usb_storage_service_finish_runtime_transition();

// 从 MSC 热归还 FakePod。优先 owner=APP，稳定断开作为后备；
// user_confirmed_eject=true 的手动按钮仅作为异常/兼容兜底。return transition 在
// HS MSC 停止和 /sdcard 重挂载完成前持续阻断正常业务。
bool usb_storage_service_begin_runtime_return(bool user_confirmed_eject);
void usb_storage_service_cancel_runtime_return();
void usb_storage_service_finish_runtime_return(bool app_storage_ready);

bool usb_storage_service_blocks_normal_runtime();
