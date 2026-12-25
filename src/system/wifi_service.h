#pragma once

#include <stdint.h>

#include "esp_err.h"

// R46.0.55：Wi-Fi STA 生命周期服务。
// 无线策略固定为互斥：启动 Wi-Fi 前必须完整停止 BLE；关闭 Wi-Fi 后是否恢复 BLE 由已保存的 BLE 开关决定。
enum class WifiServiceState : uint8_t {
    Unconfigured = 0,
    ConfiguredIdle,
    WaitingBleOff,
    SavingCredentials,
    WifiInit,
    Connecting,
    Connected,
    CleaningUp,
    RestoringBle,
    Failed,
    // R47：配网扫描期间射频仍归 Wi-Fi 所有，状态必须显式可见。
    Scanning,
};

struct WifiServiceSnapshot {
    bool ready = false;
    bool configured = false;
    bool transition_running = false;
    // 只有 STA 已拿到 IP，且 Wi-Fi runtime/Remote 启动完整收口后才为 true。
    bool connected = false;
    bool ble_fallback_enabled = false;
    WifiServiceState state = WifiServiceState::Unconfigured;
    esp_err_t last_error = ESP_OK;
    char ssid[33] = {};
};

esp_err_t wifi_service_init();
void wifi_service_update();

// Device Settings 的 BLE 开关决定 Wi-Fi 收尾后是否恢复 BLE。
void wifi_service_set_ble_fallback_enabled(bool enabled);

// 已保存 Wi-Fi 开关为 ON 时调用；启动前会完整停止 BLE。
// boot_restore=true 只用于区分开机/手动启动的日志，不会二次连接。
// GOT_IP 后启动并确认 UDP/TCP 遥控 Socket，READY 只在启动完成后发布。
esp_err_t wifi_service_connect_saved(bool boot_restore = false);

// 异步关闭 Wi-Fi Remote + STA/driver/netif。若 BLE 保存状态为 ON，清理完成后再恢复 BLE。
esp_err_t wifi_service_stop();

// 由 BLE 配网收包完成后提交。函数只复制到 RAM 并创建 Internal-RAM Worker；
// NVS 写入、BLE 关闭和 Wi-Fi 初始化都不在 NimBLE HostTask 上执行。
esp_err_t wifi_service_submit_credentials(const char *ssid, const char *password);

// 删除已保存的 Wi-Fi：先按现有流程安全收尾（射频活跃时取消扫描并完整停止 Wi-Fi），
// 再擦除 NVS 中保存的 SSID/密码并清空 RAM 副本，同时把无线开关保存为“Wi-Fi 关闭”
// （BLE 参数沿用当前保存值，已保存为开则清理完成后恢复 BLE）。
// 无已保存凭据返回 ESP_ERR_NOT_FOUND；服务未就绪返回 ESP_ERR_INVALID_STATE。
// 返回 ESP_OK 表示删除请求已受理（凭据已从 RAM 摘除，NVS 擦除在 Worker 内完成）。
esp_err_t wifi_service_clear_credentials();

bool wifi_service_has_credentials();
bool wifi_service_owns_radio();
bool wifi_service_get_snapshot(WifiServiceSnapshot *out_snapshot);
const char *wifi_service_state_name(WifiServiceState state);

// ---------------- R47：配网扫描 ----------------
// UI 只能通过快照读取扫描结果，不直接接触 esp_wifi 驱动。

static constexpr uint8_t kWifiScanMaxEntries = 16U;

struct WifiScanEntry {
    char ssid[33] = {};
    int8_t rssi = 0;
    // 加密方式无法细分时统一按“加密”显示，开放网络为 false。
    bool secure = false;
};

struct WifiScanSnapshot {
    bool scanning = false;
    bool done = false;
    esp_err_t last_error = ESP_OK;
    uint16_t count = 0U;
    WifiScanEntry entries[kWifiScanMaxEntries] = {};
};

// 开始一次异步扫描：沿用互斥规则先完整停止 BLE，再启动 STA 并扫描。
// 结果由 wifi_service_update() 收口进快照；收口后立即释放 Wi-Fi 射频，
// 并按已保存的 BLE 开关恢复 BLE，绝不把设备留在“Wi-Fi 开着但无凭据”的状态。
esp_err_t wifi_service_scan_start();
bool wifi_service_get_scan_snapshot(WifiScanSnapshot *out_snapshot);
// 离开 Wi-Fi 列表页且未提交凭据时调用：停止扫描并释放射频。
// 已有保存凭据则回到已保存网络的连接流程，否则按 BLE 保存开关恢复 BLE。
esp_err_t wifi_service_scan_cancel();
