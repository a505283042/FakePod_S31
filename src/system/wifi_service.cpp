#include "wifi_service.h"

#include <stdio.h>
#include <string.h>

#include "ble_remote_service.h"
#include "device_settings.h"
#include "wifi_remote_service.h"

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "WiFi服务";

namespace {

static constexpr const char *kNvsNamespace = "wifi_cfg";
static constexpr uint16_t kNvsSchema = 1U;
static constexpr TickType_t kBleStopTimeout = pdMS_TO_TICKS(6000);
static constexpr TickType_t kBleRestoreTimeout = pdMS_TO_TICKS(6000);
static constexpr TickType_t kBlePollDelay = pdMS_TO_TICKS(20);
static constexpr TickType_t kProvisionAckGrace = pdMS_TO_TICKS(350);
static constexpr TickType_t kRemoteStartRetryDelay = pdMS_TO_TICKS(200);
static constexpr uint8_t kRemoteStartAttempts = 2U;
static constexpr TickType_t kConnectTimeout = pdMS_TO_TICKS(15000);
static constexpr TickType_t kReconnectTimeout = pdMS_TO_TICKS(10000);
static constexpr uint8_t kMaxConnectAttempts = 5U;
// R47：扫描收口超时。驱动未回 SCAN_DONE 时由服务更新接口按超时收口，避免射频被长期占用。
static constexpr TickType_t kScanDoneTimeout = pdMS_TO_TICKS(20000);
static constexpr uint16_t kScanMaxRecords = 32U;
static constexpr uint16_t kScanActiveMinMs = 60U;
static constexpr uint16_t kScanActiveMaxMs = 200U;
// R46.0.57：FakePod 仅需低带宽遥控/NAS音频，收紧 Wi-Fi burst buffer，保护 FLAC 切歌峰值的 Internal RAM。
static constexpr int kWifiStaticRxBuffers = 6;
static constexpr int kWifiDynamicRxBuffers = 16;
static constexpr int kWifiDynamicTxBuffers = 16;
static constexpr uint32_t kWorkerStackBytes = 6144U;
static constexpr UBaseType_t kWorkerPriority = 2U;
static constexpr BaseType_t kWorkerCore = 1;
static constexpr UBaseType_t kWorkerStackCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
static constexpr EventBits_t kConnectedBit = BIT0;
static constexpr EventBits_t kFailedBit = BIT1;

struct WifiCredentials {
    char ssid[33] = {};
    char password[64] = {};
};

enum class WorkerMode : uint8_t {
    ConnectSaved = 0,
    ConnectSavedBoot,
    Provision,
    Recover,
    Stop,
    Scan,
    ScanFinish,
    ScanCancel,
    // 删除已保存网络：先取消扫描/释放射频，再擦除 NVS 凭据并按 BLE 保存值收口。
    ClearCredentials,
};

static portMUX_TYPE g_lock = portMUX_INITIALIZER_UNLOCKED;
static bool g_ready = false;
static bool g_configured = false;
static bool g_transition_running = false;
static bool g_connected = false;
static bool g_ble_fallback_enabled = true;
static bool g_recovery_requested = false;
static bool g_connecting = false;
static bool g_shutting_down = false;
static uint8_t g_connect_attempts = 0U;
static WifiServiceState g_state = WifiServiceState::Unconfigured;
static esp_err_t g_last_error = ESP_OK;
static WifiCredentials g_saved = {};
static WifiCredentials g_pending = {};
static bool g_pending_valid = false;
static WorkerMode g_worker_mode = WorkerMode::ConnectSaved;

// ---------------- R47：配网扫描状态 ----------------
// g_scan_active：驱动已启动异步扫描、射频仍归 Wi-Fi 所有。
// g_scan_done / g_scan_timeout：由 EVENT 或超时置位，统一交给 wifi_service_update() 收口。
// g_scan_cancel_requested：UI 已离开列表页，收口时不再保留结果。
static bool g_scan_active = false;
// g_clear_pending：“删除已保存网络”已受理但射频收尾未开始（transition/扫描进行中）时置位，
// 由 wifi_service_update() 在收口后转交 Worker，避免在射频活跃时擦写 NVS。
static bool g_clear_pending = false;
static bool g_scan_done = false;
static bool g_scan_timeout = false;
static bool g_scan_cancel_requested = false;
static TickType_t g_scan_armed_tick = 0;
static WifiScanSnapshot g_scan_snapshot = {};

static bool g_netif_initialized = false;
static bool g_event_loop_owned = false;
static bool g_wifi_initialized = false;
static bool g_wifi_started = false;
static esp_netif_t *g_sta_netif = nullptr;
static EventGroupHandle_t g_wifi_events = nullptr;
static esp_event_handler_instance_t g_wifi_handler = nullptr;
static esp_event_handler_instance_t g_ip_handler = nullptr;

static void set_state(WifiServiceState state, esp_err_t error = ESP_OK)
{
    portENTER_CRITICAL(&g_lock);
    g_state = state;
    g_last_error = error;
    portEXIT_CRITICAL(&g_lock);
}

// ---------------- R47：扫描结果整理 ----------------

// 同一 SSID 只保留信号最强的一条，按 RSSI 从强到弱排序，忽略空 SSID。
static void build_scan_snapshot(
    const wifi_ap_record_t *records,
    uint16_t record_count,
    WifiScanSnapshot *out_snapshot)
{
    if (out_snapshot == nullptr) return;
    out_snapshot->count = 0U;
    if (records == nullptr) return;

    for (uint16_t index = 0U; index < record_count; ++index) {
        const wifi_ap_record_t &record = records[index];
        if (record.ssid[0] == '\0') continue;

        char ssid[33] = {};
        memcpy(ssid, record.ssid, sizeof(ssid) - 1U);

        uint16_t slot = out_snapshot->count;
        bool merged = false;
        for (uint16_t existing = 0U; existing < out_snapshot->count; ++existing) {
            if (strncmp(out_snapshot->entries[existing].ssid, ssid, sizeof(ssid)) != 0) continue;
            slot = existing;
            merged = true;
            break;
        }
        if (merged) {
            if (record.rssi <= out_snapshot->entries[slot].rssi) continue;
        } else if (out_snapshot->count < kWifiScanMaxEntries) {
            ++out_snapshot->count;
        } else {
            continue;
        }

        WifiScanEntry &entry = out_snapshot->entries[slot];
        memset(entry.ssid, 0, sizeof(entry.ssid));
        memcpy(entry.ssid, ssid, sizeof(ssid) - 1U);
        entry.rssi = record.rssi;
        // 驱动能区分的加密方式对 UI 没有意义，这里只保留"是否加密"。
        entry.secure = record.authmode != WIFI_AUTH_OPEN;
    }

    // 最多 16 条，插入排序代价可忽略。
    for (uint16_t index = 1U; index < out_snapshot->count; ++index) {
        const WifiScanEntry key = out_snapshot->entries[index];
        uint16_t hole = index;
        while (hole > 0U && out_snapshot->entries[hole - 1U].rssi < key.rssi) {
            out_snapshot->entries[hole] = out_snapshot->entries[hole - 1U];
            --hole;
        }
        out_snapshot->entries[hole] = key;
    }
}

// 从驱动取回结果。调用前必须已收到 SCAN_DONE（或已判定超时）。
// 记录数组按 Internal-RAM 临时申请，条数上限 kScanMaxRecords，用完立即释放。
static esp_err_t collect_scan_results(WifiScanSnapshot *out_snapshot)
{
    if (out_snapshot == nullptr) return ESP_ERR_INVALID_ARG;
    *out_snapshot = {};
    out_snapshot->done = true;

    uint16_t ap_count = 0U;
    esp_err_t ret = esp_wifi_scan_get_ap_num(&ap_count);
    if (ret != ESP_OK) {
        out_snapshot->done = false;
        out_snapshot->last_error = ret;
        return ret;
    }
    if (ap_count == 0U) return ESP_OK;
    if (ap_count > kScanMaxRecords) ap_count = kScanMaxRecords;

    auto *records = static_cast<wifi_ap_record_t *>(heap_caps_malloc(
        sizeof(wifi_ap_record_t) * ap_count, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (records == nullptr) {
        out_snapshot->done = false;
        out_snapshot->last_error = ESP_ERR_NO_MEM;
        return ESP_ERR_NO_MEM;
    }

    uint16_t got = ap_count;
    ret = esp_wifi_scan_get_ap_records(&got, records);
    if (ret == ESP_OK) {
        build_scan_snapshot(records, got, out_snapshot);
        // esp_wifi_scan_get_ap_records 会释放驱动内部列表，这里只归还临时数组。
        ESP_LOGI(TAG, "Wi-Fi扫描结果：raw=%u kept=%u",
            static_cast<unsigned>(got), static_cast<unsigned>(out_snapshot->count));
    } else {
        out_snapshot->done = false;
        out_snapshot->last_error = ret;
    }
    heap_caps_free(records);
    return ret;
}

static void publish_scan_snapshot(const WifiScanSnapshot &snapshot)
{
    portENTER_CRITICAL(&g_lock);
    g_scan_snapshot = snapshot;
    portEXIT_CRITICAL(&g_lock);
}

static void clear_scan_flags()
{
    portENTER_CRITICAL(&g_lock);
    g_scan_active = false;
    g_scan_done = false;
    g_scan_timeout = false;
    g_scan_cancel_requested = false;
    g_scan_snapshot.scanning = false;
    portEXIT_CRITICAL(&g_lock);
}

static bool scan_cancel_requested()
{
    portENTER_CRITICAL(&g_lock);
    const bool requested = g_scan_cancel_requested;
    portEXIT_CRITICAL(&g_lock);
    return requested;
}


static bool credentials_valid(const char *ssid, const char *password)
{
    if (ssid == nullptr || password == nullptr) return false;
    const size_t ssid_len = strlen(ssid);
    const size_t password_len = strlen(password);
    return ssid_len >= 1U && ssid_len <= 32U && password_len <= 63U;
}

static esp_err_t load_credentials(WifiCredentials *out)
{
    if (out == nullptr) return ESP_ERR_INVALID_ARG;
    *out = {};

    nvs_handle_t handle = 0;
    esp_err_t ret = nvs_open(kNvsNamespace, NVS_READONLY, &handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) return ESP_ERR_NOT_FOUND;
    if (ret != ESP_OK) return ret;

    uint16_t schema = 0U;
    ret = nvs_get_u16(handle, "schema", &schema);
    if (ret != ESP_OK || schema != kNvsSchema) {
        nvs_close(handle);
        return ESP_ERR_NOT_FOUND;
    }

    size_t ssid_size = sizeof(out->ssid);
    size_t password_size = sizeof(out->password);
    ret = nvs_get_str(handle, "ssid", out->ssid, &ssid_size);
    if (ret == ESP_OK) ret = nvs_get_str(handle, "pass", out->password, &password_size);
    nvs_close(handle);
    if (ret != ESP_OK) return ret;
    return credentials_valid(out->ssid, out->password) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t save_credentials(const WifiCredentials &credentials)
{
    if (!credentials_valid(credentials.ssid, credentials.password)) return ESP_ERR_INVALID_ARG;

    nvs_handle_t handle = 0;
    esp_err_t ret = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (ret != ESP_OK) return ret;
    ret = nvs_set_u16(handle, "schema", kNvsSchema);
    if (ret == ESP_OK) ret = nvs_set_str(handle, "ssid", credentials.ssid);
    if (ret == ESP_OK) ret = nvs_set_str(handle, "pass", credentials.password);
    if (ret == ESP_OK) ret = nvs_commit(handle);
    nvs_close(handle);
    return ret;
}

// 擦除 NVS 中保存的 SSID/密码，并同步清空 RAM 副本与“已配置”标志。
// 调用前必须保证射频已释放（或从未启动），绝不在 Wi-Fi/扫描活跃时擦写。
// wifi_cfg 命名空间只保存 schema/ssid/pass，整组擦除即为“删除已保存网络”。
static esp_err_t erase_stored_credentials()
{
    nvs_handle_t handle = 0;
    esp_err_t ret = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (ret == ESP_OK) {
        ret = nvs_erase_all(handle);
        if (ret == ESP_OK) ret = nvs_commit(handle);
        nvs_close(handle);
    }

    portENTER_CRITICAL(&g_lock);
    g_saved = WifiCredentials{};
    g_pending = WifiCredentials{};
    g_pending_valid = false;
    g_configured = false;
    g_connected = false;
    g_recovery_requested = false;
    portEXIT_CRITICAL(&g_lock);
    return ret;
}

static bool wait_ble_disabled(TickType_t timeout)
{
    const TickType_t started = xTaskGetTickCount();
    while (static_cast<TickType_t>(xTaskGetTickCount() - started) < timeout) {
        ble_remote_service_update();
        BleRemoteSnapshot ble = {};
        if (ble_remote_service_get_snapshot(&ble) &&
            !ble.stack_initialized && ble.state == BleRemoteState::Disabled) {
            return true;
        }
        vTaskDelay(kBlePollDelay);
    }
    return false;
}

static void restore_ble_fallback()
{
    bool enabled = false;
    portENTER_CRITICAL(&g_lock);
    enabled = g_ble_fallback_enabled;
    g_state = WifiServiceState::RestoringBle;
    portEXIT_CRITICAL(&g_lock);

    DeviceSettingsSnapshot settings = {};
    const DeviceBluetoothMode mode =
        device_settings_get_snapshot(&settings) && enabled
            ? settings.bluetooth_mode : DeviceBluetoothMode::Off;
    ble_remote_service_set_mode(mode);
    ble_remote_service_update();
    if (!enabled) {
        ESP_LOGI(TAG, "Wi-Fi不可用：用户BLE设置=关闭，不启动回退BLE");
        return;
    }

    const TickType_t started = xTaskGetTickCount();
    while (static_cast<TickType_t>(xTaskGetTickCount() - started) < kBleRestoreTimeout) {
        ble_remote_service_update();
        BleRemoteSnapshot ble = {};
        if (ble_remote_service_get_snapshot(&ble) && ble.stack_initialized &&
            (ble.state == BleRemoteState::Advertising ||
             ble.state == BleRemoteState::Connected ||
             ble.state == BleRemoteState::Scanning ||
             ble.state == BleRemoteState::ControllerConnecting ||
             ble.state == BleRemoteState::ControllerConnected)) {
            ESP_LOGI(TAG, "Wi-Fi回退：BLE已恢复 state=%s", ble_remote_service_state_name(ble.state));
            return;
        }
        vTaskDelay(kBlePollDelay);
    }
    ESP_LOGW(TAG, "Wi-Fi回退：BLE恢复仍在后台进行");
}

static void wifi_event_handler(void *, esp_event_base_t base, int32_t event_id, void *event_data)
{
    if (base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE) {
        // 只认"已武装"的扫描，避免上一次扫描的残留事件把新一轮提前收口。
        // 真正的结果抓取与射频释放由 wifi_service_update() 转交 Worker 完成，
        // 避免在事件循环任务里做 cleanup/BLE 恢复这类长耗时动作。
        bool armed = false;
        portENTER_CRITICAL(&g_lock);
        armed = g_scan_active;
        if (armed) g_scan_done = true;
        portEXIT_CRITICAL(&g_lock);
        if (!armed) return;
        const auto *done = static_cast<const wifi_event_sta_scan_done_t *>(event_data);
        ESP_LOGI(TAG, "Wi-Fi扫描SCAN_DONE：status=%u number=%u，等待服务收口",
            static_cast<unsigned>(done != nullptr ? done->status : 0U),
            static_cast<unsigned>(done != nullptr ? done->number : 0U));
        return;
    }

    if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        bool retry = false;
        bool fail = false;
        bool request_recovery = false;
        bool unexpected_disconnect = false;

        portENTER_CRITICAL(&g_lock);
        if (!g_shutting_down) {
            unexpected_disconnect = true;
            if (g_connecting) {
                if (g_connect_attempts < kMaxConnectAttempts) {
                    ++g_connect_attempts;
                    retry = true;
                } else {
                    fail = true;
                }
            } else if (g_connected) {
                g_connected = false;
                g_state = WifiServiceState::Connecting;
                g_recovery_requested = true;
                request_recovery = true;
            }
        }
        portEXIT_CRITICAL(&g_lock);

        if (unexpected_disconnect) {
            const auto *disconnected = static_cast<const wifi_event_sta_disconnected_t *>(event_data);
            ESP_LOGW(TAG, "Wi-Fi STA断线：reason=%u connecting_retry=%d recovery=%d",
                static_cast<unsigned>(disconnected != nullptr ? disconnected->reason : 0U),
                retry ? 1 : 0, request_recovery ? 1 : 0);
        }
        if (retry) {
            (void)esp_wifi_connect();
        } else if (fail && g_wifi_events != nullptr) {
            xEventGroupSetBits(g_wifi_events, kFailedBit);
        } else if (request_recovery) {
            ESP_LOGW(TAG, "Wi-Fi连接已丢失：进入10秒重连窗口，失败后按BLE保存状态收口");
        }
        return;
    }

    if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const auto *event = static_cast<const ip_event_got_ip_t *>(event_data);
        portENTER_CRITICAL(&g_lock);
        // GOT_IP 只表示 STA 已拿到 IP；对业务层仍保持 Connecting。
        // 必须等 Wi-Fi Remote 启动完成并由 wifi_worker() 发布最终 READY。
        g_connected = true;
        g_connecting = false;
        g_last_error = ESP_OK;
        portEXIT_CRITICAL(&g_lock);
        if (event != nullptr) {
            ESP_LOGI(TAG, "Wi-Fi已获取IP：ssid=%s ip=" IPSTR "，等待业务READY",
                g_saved.ssid,
                IP2STR(&event->ip_info.ip));
        } else {
            ESP_LOGI(TAG, "Wi-Fi已获取IP：ssid=%s，等待业务READY", g_saved.ssid);
        }
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi关联信息：BSSID=%02X:%02X:%02X:%02X:%02X:%02X channel=%u RSSI=%ddBm",
                ap.bssid[0], ap.bssid[1], ap.bssid[2],
                ap.bssid[3], ap.bssid[4], ap.bssid[5],
                static_cast<unsigned>(ap.primary), static_cast<int>(ap.rssi));
        }
        if (g_wifi_events != nullptr) xEventGroupSetBits(g_wifi_events, kConnectedBit);
    }
}

static void cleanup_wifi()
{
    set_state(WifiServiceState::CleaningUp);
    wifi_remote_service_stop();
    portENTER_CRITICAL(&g_lock);
    // 释放射频前先记住是否还有未完成的扫描，用于显式 stop。
    const bool was_scanning = g_scan_active;
    g_shutting_down = true;
    g_connecting = false;
    g_connected = false;
    g_recovery_requested = false;
    // 射频一旦释放，扫描状态必须同步失效，避免 UI 以为还在扫。
    g_scan_active = false;
    g_scan_done = false;
    g_scan_timeout = false;
    g_scan_cancel_requested = false;
    g_scan_snapshot.scanning = false;
    portEXIT_CRITICAL(&g_lock);

    if (g_wifi_started && was_scanning) {
        // 扫描未完成就被要求释放射频：先显式停止扫描，再关闭驱动。
        (void)esp_wifi_scan_stop();
    }
    if (g_wifi_started) {
        (void)esp_wifi_stop();
        g_wifi_started = false;
    }
    if (g_wifi_handler != nullptr) {
        (void)esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, g_wifi_handler);
        g_wifi_handler = nullptr;
    }
    if (g_ip_handler != nullptr) {
        (void)esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, g_ip_handler);
        g_ip_handler = nullptr;
    }
    if (g_wifi_initialized) {
        (void)esp_wifi_deinit();
        g_wifi_initialized = false;
    }
    if (g_sta_netif != nullptr) {
        esp_netif_destroy_default_wifi(g_sta_netif);
        g_sta_netif = nullptr;
    }
    if (g_wifi_events != nullptr) {
        vEventGroupDelete(g_wifi_events);
        g_wifi_events = nullptr;
    }
    if (g_event_loop_owned) {
        (void)esp_event_loop_delete_default();
        g_event_loop_owned = false;
    }
    // ESP-IDF 5.5 的 esp_netif_deinit() 尚不支持；TCP/IP 栈按应用生命周期只初始化一次。
    // 这里仅释放本轮 STA netif / event loop / Wi-Fi Driver，后续重连继续复用 esp-netif。

    portENTER_CRITICAL(&g_lock);
    g_shutting_down = false;
    portEXIT_CRITICAL(&g_lock);
}

// connect_with_saved=false 用于配网扫描：STA 不写入已保存凭据，启动后不会自动连接，
// 只用来发起一次 esp_wifi_scan_start()。
static esp_err_t init_wifi_stack(bool connect_with_saved = true)
{
    esp_err_t ret = ESP_OK;
    if (!g_netif_initialized) {
        ret = esp_netif_init();
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) return ret;
        g_netif_initialized = true;
    }

    ret = esp_event_loop_create_default();
    if (ret == ESP_OK) {
        g_event_loop_owned = true;
    } else if (ret != ESP_ERR_INVALID_STATE) {
        return ret;
    }

    g_sta_netif = esp_netif_create_default_wifi_sta();
    if (g_sta_netif == nullptr) return ESP_ERR_NO_MEM;

    g_wifi_events = xEventGroupCreate();
    if (g_wifi_events == nullptr) return ESP_ERR_NO_MEM;

    ret = esp_event_handler_instance_register(
        WIFI_EVENT,
        ESP_EVENT_ANY_ID,
        &wifi_event_handler,
        nullptr,
        &g_wifi_handler);
    if (ret != ESP_OK) return ret;
    ret = esp_event_handler_instance_register(
        IP_EVENT,
        IP_EVENT_STA_GOT_IP,
        &wifi_event_handler,
        nullptr,
        &g_ip_handler);
    if (ret != ESP_OK) return ret;
    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    init_config.static_rx_buf_num = kWifiStaticRxBuffers;
    init_config.dynamic_rx_buf_num = kWifiDynamicRxBuffers;
    init_config.dynamic_tx_buf_num = kWifiDynamicTxBuffers;
    ESP_LOGD(TAG,
        "Wi-Fi Low RAM档：static_rx=%d dynamic_rx=%d dynamic_tx=%d rx_ba_win=%d",
        init_config.static_rx_buf_num,
        init_config.dynamic_rx_buf_num,
        init_config.dynamic_tx_buf_num,
        init_config.rx_ba_win);
    ret = esp_wifi_init(&init_config);
    if (ret != ESP_OK) return ret;
    g_wifi_initialized = true;

    ret = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (ret != ESP_OK) return ret;
    ret = esp_wifi_set_mode(WIFI_MODE_STA);
    if (ret != ESP_OK) return ret;

    wifi_config_t station = {};
    if (connect_with_saved) {
        const size_t ssid_len = strlen(g_saved.ssid);
        const size_t password_len = strlen(g_saved.password);
        memcpy(station.sta.ssid, g_saved.ssid, ssid_len);
        if (password_len > 0U) memcpy(station.sta.password, g_saved.password, password_len);
    }
    station.sta.threshold.authmode = WIFI_AUTH_OPEN;
    station.sta.pmf_cfg.capable = true;
    station.sta.pmf_cfg.required = false;
    ret = esp_wifi_set_config(WIFI_IF_STA, &station);
    if (ret != ESP_OK) return ret;

    ret = esp_wifi_start();
    if (ret != ESP_OK) return ret;
    g_wifi_started = true;

    // 该板 Wi-Fi 射频峰值电流会拉低 3V3，触发 BROWNOUT 复位（复位原因=9），
    // 表现为开机约 8 秒后不断重启。必须开启 Modem Sleep 并限制最大发射功率，
    // 把峰值电流压到电源能承受的范围内。
    ret = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi省电模式配置失败：%s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "Wi-Fi功耗抑制：Modem Sleep=ON");
    }
    int8_t max_tx_power = 0;
    if (esp_wifi_get_max_tx_power(&max_tx_power) == ESP_OK) {
        // 单位 0.25dBm；52=13dBm。默认 20dBm 的发射峰值是复位主因。
        if (max_tx_power > 52) {
            const esp_err_t tx_ret = esp_wifi_set_max_tx_power(52);
            ESP_LOGI(TAG, "Wi-Fi功耗抑制：最大发射功率 %d→52（0.25dBm单位）ret=%s",
                static_cast<int>(max_tx_power), esp_err_to_name(tx_ret));
        }
    }
    return ESP_OK;
}

static esp_err_t wait_for_connection(TickType_t timeout)
{
    if (g_wifi_events == nullptr) return ESP_ERR_INVALID_STATE;
    xEventGroupClearBits(g_wifi_events, kConnectedBit | kFailedBit);
    portENTER_CRITICAL(&g_lock);
    g_connecting = true;
    g_connect_attempts = 1U;
    g_state = WifiServiceState::Connecting;
    portEXIT_CRITICAL(&g_lock);

    esp_err_t ret = esp_wifi_connect();
    if (ret != ESP_OK) {
        portENTER_CRITICAL(&g_lock);
        g_connecting = false;
        portEXIT_CRITICAL(&g_lock);
        return ret;
    }

    const EventBits_t bits = xEventGroupWaitBits(
        g_wifi_events,
        kConnectedBit | kFailedBit,
        pdTRUE,
        pdFALSE,
        timeout);

    portENTER_CRITICAL(&g_lock);
    g_connecting = false;
    portEXIT_CRITICAL(&g_lock);

    if ((bits & kConnectedBit) != 0U) return ESP_OK;
    return (bits & kFailedBit) != 0U ? ESP_FAIL : ESP_ERR_TIMEOUT;
}

static void worker_finish(bool connected, esp_err_t error)
{
    portENTER_CRITICAL(&g_lock);
    g_connected = connected;
    g_last_error = error;
    g_state = connected ? WifiServiceState::Connected : WifiServiceState::Failed;
    g_transition_running = false;
    portEXIT_CRITICAL(&g_lock);
}

static void worker_finish_idle(esp_err_t error = ESP_OK)
{
    portENTER_CRITICAL(&g_lock);
    g_connected = false;
    g_last_error = error;
    g_state = g_configured ? WifiServiceState::ConfiguredIdle : WifiServiceState::Unconfigured;
    g_transition_running = false;
    portEXIT_CRITICAL(&g_lock);
}

// Only retry application sockets here. A successful GOT_IP must not trigger
// another Wi-Fi driver/netif initialization just to bring up the remote service.
static esp_err_t start_remote_with_retry()
{
    esp_err_t ret = ESP_FAIL;
    for (uint8_t attempt = 0; attempt < kRemoteStartAttempts; ++attempt) {
        ret = wifi_remote_service_start();
        if (ret == ESP_OK) return ESP_OK;

        ESP_LOGW(TAG, "遥控Socket初始化失败：attempt=%u/%u error=%s；仅重试业务Socket",
            static_cast<unsigned>(attempt + 1U),
            static_cast<unsigned>(kRemoteStartAttempts), esp_err_to_name(ret));
        wifi_remote_service_stop();
        if (attempt + 1U < kRemoteStartAttempts) vTaskDelay(kRemoteStartRetryDelay);
    }
    return ret;
}

// 扫描启动阶段的失败收口：释放已拿到的资源、把错误写进快照、再恢复 BLE。
static void finish_scan_failed(esp_err_t error)
{
    if (g_wifi_initialized || g_wifi_started || g_sta_netif != nullptr ||
        g_wifi_events != nullptr || wifi_remote_service_is_running()) {
        cleanup_wifi();
    }
    WifiScanSnapshot snapshot = {};
    snapshot.done = false;
    snapshot.last_error = error;
    publish_scan_snapshot(snapshot);
    restore_ble_fallback();
    worker_finish_idle(error);
}

static void wifi_worker(void *)
{
    WorkerMode mode = WorkerMode::ConnectSaved;
    portENTER_CRITICAL(&g_lock);
    mode = g_worker_mode;
    portEXIT_CRITICAL(&g_lock);

    esp_err_t ret = ESP_OK;
    if (mode == WorkerMode::Provision) {
        // 让最后一个加密 GATT Write Response 有时间离开发送队列，再终止 BLE。
        vTaskDelay(kProvisionAckGrace);
    }

    if (mode == WorkerMode::Stop) {
        ESP_LOGI(TAG, "Wi-Fi用户意图：关闭；释放Remote/STA后按BLE保存状态收口");
        if (g_wifi_initialized || g_wifi_started || g_sta_netif != nullptr ||
            g_wifi_events != nullptr || wifi_remote_service_is_running()) {
            cleanup_wifi();
        }
        // Wi-Fi/NAS browsing is no longer a valid source after the radio is stopped.
        // Persist Local as the next browsing source; active NAS playback context is
        // retained separately until the player transport releases its catalog.
        const esp_err_t source_ret = device_settings_set_music_library_source(
            DeviceMusicLibrarySource::Local);
        if (source_ret != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi关闭后切回本地曲库来源失败：%s", esp_err_to_name(source_ret));
        } else {
            ESP_LOGI(TAG, "Wi-Fi已关闭：曲库浏览来源切回本地");
        }
        restore_ble_fallback();
        worker_finish_idle();
        vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
        return;
    }

    // ---------------- 删除已保存的 Wi-Fi ----------------
    if (mode == WorkerMode::ClearCredentials) {
        ESP_LOGI(TAG, "Wi-Fi删除已保存网络：先取消扫描/释放Remote与STA，再擦除NVS凭据");
        // cleanup_wifi() 内部会先 esp_wifi_scan_stop() 再关闭驱动，
        // 因此扫描/连接/已连接三种射频活跃状态都能安全收尾。
        if (g_wifi_initialized || g_wifi_started || g_sta_netif != nullptr ||
            g_wifi_events != nullptr || wifi_remote_service_is_running()) {
            cleanup_wifi();
        }
        const esp_err_t erase_ret = erase_stored_credentials();
        if (erase_ret != ESP_OK) {
            ESP_LOGE(TAG, "擦除已保存Wi-Fi凭据失败：%s", esp_err_to_name(erase_ret));
        } else {
            // 日志只描述结果，绝不打印 SSID/密码内容。
            ESP_LOGI(TAG, "已保存Wi-Fi凭据已从NVS擦除，RAM副本已清空");
        }
        // 射频已归还，曲库浏览来源与关闭 Wi-Fi 时保持一致。
        const esp_err_t source_ret = device_settings_set_music_library_source(
            DeviceMusicLibrarySource::Local);
        if (source_ret != ESP_OK) {
            ESP_LOGW(TAG, "删除Wi-Fi后切回本地曲库来源失败：%s", esp_err_to_name(source_ret));
        }
        // 无线开关（Wi-Fi=关、BLE 沿用保存值）已由调用方立即落盘，这里只负责恢复 BLE。
        restore_ble_fallback();
        worker_finish_idle(erase_ret);
        vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
        return;
    }

    // ---------------- R47：配网扫描启动 ----------------
    if (mode == WorkerMode::Scan) {
        ESP_LOGI(TAG, "Wi-Fi扫描：先完整停止BLE，再启动STA扫描");
        set_state(WifiServiceState::WaitingBleOff);
        ble_remote_service_set_enabled(false);
        ble_remote_service_update();
        if (!wait_ble_disabled(kBleStopTimeout)) {
            ESP_LOGE(TAG, "BLE在6秒内未完整停止，取消Wi-Fi扫描");
            finish_scan_failed(ESP_ERR_TIMEOUT);
            vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
            return;
        }
        if (scan_cancel_requested()) {
            // 还没碰到射频就已被取消：直接按 BLE 保存开关回退，不做 Wi-Fi 初始化。
            ESP_LOGI(TAG, "Wi-Fi扫描已取消：BLE离线阶段中止");
            clear_scan_flags();
            restore_ble_fallback();
            worker_finish_idle();
            vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
            return;
        }

        set_state(WifiServiceState::Scanning);
        // 扫描不写入已保存凭据，STA 启动后不会自动连接。
        ret = init_wifi_stack(false);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Wi-Fi扫描初始化失败：%s", esp_err_to_name(ret));
            finish_scan_failed(ret);
            vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
            return;
        }

        wifi_scan_config_t scan_config = {};
        scan_config.ssid = nullptr;
        scan_config.bssid = nullptr;
        scan_config.channel = 0U;
        scan_config.show_hidden = false;
        scan_config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
        scan_config.scan_time.active.min = kScanActiveMinMs;
        scan_config.scan_time.active.max = kScanActiveMaxMs;
        // 先置位"已武装"，再启动驱动扫描：SCAN_DONE 只认这个标志，
        // 从而不会把上一次扫描残留的事件当成新一轮结果。
        portENTER_CRITICAL(&g_lock);
        g_scan_active = true;
        g_scan_done = false;
        g_scan_timeout = false;
        g_scan_armed_tick = xTaskGetTickCount();
        g_scan_snapshot.scanning = true;
        portEXIT_CRITICAL(&g_lock);

        ret = esp_wifi_scan_start(&scan_config, false);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Wi-Fi扫描启动失败：%s", esp_err_to_name(ret));
            finish_scan_failed(ret);
            vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
            return;
        }

        // 扫描已异步启动：射频仍归 Wi-Fi 所有，但本次 transition 结束，
        // 让 wifi_service_update()/wifi_service_stop() 可以随时接管收口。
        portENTER_CRITICAL(&g_lock);
        g_transition_running = false;
        portEXIT_CRITICAL(&g_lock);
        ESP_LOGI(TAG, "Wi-Fi扫描已启动：等待驱动SCAN_DONE");
        vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
        return;
    }

    // ---------------- R47：扫描收口（结果 / 取消） ----------------
    if (mode == WorkerMode::ScanFinish || mode == WorkerMode::ScanCancel) {
        const bool cancel = mode == WorkerMode::ScanCancel;
        bool timed_out = false;
        portENTER_CRITICAL(&g_lock);
        timed_out = g_scan_timeout;
        portEXIT_CRITICAL(&g_lock);

        WifiScanSnapshot snapshot = {};
        esp_err_t result = ESP_OK;
        if (!cancel) {
            if (timed_out) {
                snapshot.last_error = ESP_ERR_TIMEOUT;
                result = ESP_ERR_TIMEOUT;
            } else {
                result = collect_scan_results(&snapshot);
            }
        }

        // 无论成功/失败/取消，都立刻释放 Wi-Fi 射频，
        // 绝不把设备留在"Wi-Fi 开着但无凭据"的状态。
        cleanup_wifi();

        if (cancel) {
            bool configured = false;
            portENTER_CRITICAL(&g_lock);
            configured = g_configured;
            portEXIT_CRITICAL(&g_lock);
            ESP_LOGI(TAG, "Wi-Fi扫描已取消：射频已释放");
            bool reconnecting = false;
            if (configured) {
                // 已有保存凭据：回到已保存网络的连接流程，而不是停在无网状态。
                // 先收口本次 transition（transition_running=false），新 Worker 才能启动。
                worker_finish_idle();
                reconnecting = wifi_service_connect_saved() == ESP_OK;
                if (!reconnecting) {
                    ESP_LOGW(TAG, "Wi-Fi扫描取消后恢复已保存网络失败，按BLE保存状态回退");
                }
            }
            if (!reconnecting) {
                restore_ble_fallback();
                worker_finish_idle();
            }
            vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
            return;
        }

        publish_scan_snapshot(snapshot);
        restore_ble_fallback();
        worker_finish_idle(result);
        ESP_LOGI(TAG, "Wi-Fi扫描完成：发现%u个网络 last_error=%s，射频已释放",
            static_cast<unsigned>(snapshot.count), esp_err_to_name(result));
        vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
        return;
    }

    if (mode != WorkerMode::Recover) {
        set_state(WifiServiceState::WaitingBleOff);
        const char *reason = mode == WorkerMode::Provision
            ? "手机配网"
            : (mode == WorkerMode::ConnectSavedBoot ? "开机Wi-Fi恢复" : "Wi-Fi开关恢复");
        ESP_LOGI(TAG, "%s：先完整停止BLE，再启动Wi-Fi", reason);
        ble_remote_service_set_enabled(false);
        ble_remote_service_update();
        if (!wait_ble_disabled(kBleStopTimeout)) {
            ESP_LOGE(TAG, "BLE在6秒内未完整停止，取消Wi-Fi启动");
            ret = ESP_ERR_TIMEOUT;
            goto failed;
        }
    }

    if (mode == WorkerMode::Provision) {
        WifiCredentials pending = {};
        portENTER_CRITICAL(&g_lock);
        pending = g_pending;
        portEXIT_CRITICAL(&g_lock);

        set_state(WifiServiceState::SavingCredentials);
        ret = save_credentials(pending);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "保存Wi-Fi配置失败：%s", esp_err_to_name(ret));
            goto failed;
        }
        portENTER_CRITICAL(&g_lock);
        g_saved = pending;
        g_configured = true;
        g_pending_valid = false;
        portEXIT_CRITICAL(&g_lock);
        ESP_LOGI(TAG, "Wi-Fi配置已保存：ssid=%s password=%uB",
            g_saved.ssid,
            static_cast<unsigned>(strlen(g_saved.password)));
    }

    if (mode == WorkerMode::Recover) {
        // A real disconnect invalidates TCP/UDP sockets; release them before
        // reconnecting the existing STA driver, without reinitializing Wi-Fi.
        wifi_remote_service_stop();
        ESP_LOGI(TAG, "Wi-Fi掉线：尝试在10秒内恢复现有STA连接");
        ret = wait_for_connection(kReconnectTimeout);
        if (ret == ESP_OK) {
            ret = start_remote_with_retry();
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Wi-Fi已恢复但遥控服务启动失败：%s", esp_err_to_name(ret));
                cleanup_wifi();
                restore_ble_fallback();
                worker_finish(false, ret);
                vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
                return;
            }
            worker_finish(true, ESP_OK);
            vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
            return;
        }
        ESP_LOGW(TAG, "Wi-Fi重连失败：%s；释放Wi-Fi后按BLE保存状态收口", esp_err_to_name(ret));
        cleanup_wifi();
        restore_ble_fallback();
        worker_finish(false, ret);
        vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
        return;
    }

    set_state(WifiServiceState::WifiInit);
    ret = init_wifi_stack();
    if (ret != ESP_OK) goto failed;

    ret = wait_for_connection(kConnectTimeout);
    if (ret != ESP_OK) goto failed;

    // Boot and manual activation now share a single STA connect. IP_EVENT_STA_GOT_IP
    // gates remote socket startup; do not intentionally disconnect/rebind on boot.
    ret = start_remote_with_retry();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi已连接但遥控服务启动失败：%s", esp_err_to_name(ret));
        goto failed;
    }

    // If STA dropped while sockets were starting, never report a false READY.
    {
        bool sta_has_ip = false;
        portENTER_CRITICAL(&g_lock);
        sta_has_ip = g_connected;
        portEXIT_CRITICAL(&g_lock);
        if (!sta_has_ip) {
            ESP_LOGW(TAG, "遥控Socket就绪时STA已掉线，取消READY");
            ret = ESP_ERR_INVALID_STATE;
            goto failed;
        }
    }

    if (mode == WorkerMode::Provision) {
        // BLE 配网只有在 Wi-Fi + Remote 真正 Ready 后才提交无线开关，失败时仍可按旧 BLE 偏好回退。
        const esp_err_t persist_ret = device_settings_set_wireless_enabled(false, true);
        if (persist_ret == ESP_OK) {
            portENTER_CRITICAL(&g_lock);
            g_ble_fallback_enabled = false;
            portEXIT_CRITICAL(&g_lock);
        } else {
            ESP_LOGW(TAG, "Wi-Fi已接管但保存无线开关失败：%s", esp_err_to_name(persist_ret));
        }
    }
    worker_finish(true, ESP_OK);
    ESP_LOGI(TAG, "Wi-Fi接管成功：ssid=%s；BLE保持关闭；Wi-Fi遥控=READY", g_saved.ssid);
    vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
    return;

failed:
    if (g_wifi_initialized || g_wifi_started || g_sta_netif != nullptr || g_wifi_events != nullptr) {
        cleanup_wifi();
    }
    ESP_LOGE(TAG, "Wi-Fi启动/连接失败：%s；按BLE保存状态收口", esp_err_to_name(ret));
    restore_ble_fallback();
    worker_finish(false, ret);
    vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
}

static esp_err_t start_worker(WorkerMode mode)
{
    portENTER_CRITICAL(&g_lock);
    if (!g_ready || g_transition_running) {
        portEXIT_CRITICAL(&g_lock);
        return ESP_ERR_INVALID_STATE;
    }
    // 只有连接已保存网络需要凭据；扫描/取消/关闭都不需要。
    const bool needs_credentials =
        mode == WorkerMode::ConnectSaved || mode == WorkerMode::ConnectSavedBoot;
    if (needs_credentials && !g_configured) {
        portEXIT_CRITICAL(&g_lock);
        return ESP_ERR_NOT_FOUND;
    }
    // 扫描期间 Wi-Fi 驱动与 netif 已经初始化，此时不允许再叠加连接流程。
    // 删除已保存网络需要接管扫描收口（先取消扫描再擦除 NVS），因此与关闭流程同等放行。
    if (g_scan_active && mode != WorkerMode::ScanFinish &&
        mode != WorkerMode::ScanCancel && mode != WorkerMode::Stop &&
        mode != WorkerMode::ClearCredentials) {
        portEXIT_CRITICAL(&g_lock);
        return ESP_ERR_INVALID_STATE;
    }
    g_transition_running = true;
    g_worker_mode = mode;
    g_last_error = ESP_OK;
    portEXIT_CRITICAL(&g_lock);

    const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
        wifi_worker,
        "wifi_ctl",
        kWorkerStackBytes,
        nullptr,
        kWorkerPriority,
        nullptr,
        kWorkerCore,
        kWorkerStackCaps);
    if (created == pdPASS) return ESP_OK;

    portENTER_CRITICAL(&g_lock);
    g_transition_running = false;
    g_last_error = ESP_ERR_NO_MEM;
    g_state = WifiServiceState::Failed;
    portEXIT_CRITICAL(&g_lock);
    return ESP_ERR_NO_MEM;
}

// “删除已保存网络”受理入口：射频空闲时立即转交 Worker；
// transition/扫描进行中时保留 pending，由 wifi_service_update() 在收口后接手。
static esp_err_t maybe_start_clear_worker()
{
    bool pending = false;
    portENTER_CRITICAL(&g_lock);
    pending = g_ready && g_clear_pending && !g_transition_running;
    portEXIT_CRITICAL(&g_lock);
    if (!pending) return ESP_OK;

    const esp_err_t ret = start_worker(WorkerMode::ClearCredentials);
    if (ret == ESP_OK) {
        portENTER_CRITICAL(&g_lock);
        g_clear_pending = false;
        portEXIT_CRITICAL(&g_lock);
    }
    return ret;
}

} // namespace

esp_err_t wifi_service_init()
{
    portENTER_CRITICAL(&g_lock);
    if (g_ready) {
        portEXIT_CRITICAL(&g_lock);
        return ESP_OK;
    }
    g_ready = true;
    g_configured = false;
    g_transition_running = false;
    g_connected = false;
    g_recovery_requested = false;
    g_clear_pending = false;
    g_last_error = ESP_OK;
    g_state = WifiServiceState::Unconfigured;
    portEXIT_CRITICAL(&g_lock);

    WifiCredentials loaded = {};
    const esp_err_t ret = load_credentials(&loaded);
    if (ret == ESP_OK) {
        portENTER_CRITICAL(&g_lock);
        g_saved = loaded;
        g_configured = true;
        g_state = WifiServiceState::ConfiguredIdle;
        portEXIT_CRITICAL(&g_lock);
        ESP_LOGD(TAG, "Wi-Fi配置已加载：ssid=%s", loaded.ssid);
        return ESP_OK;
    }
    if (ret == ESP_ERR_NOT_FOUND || ret == ESP_ERR_INVALID_STATE) {
        ESP_LOGI(TAG, "Wi-Fi尚未配置：等待手机通过BLE下发SSID/密码");
        return ESP_OK;
    }
    ESP_LOGW(TAG, "读取Wi-Fi配置失败：%s；无线启动按设备保存状态处理", esp_err_to_name(ret));
    return ret;
}

void wifi_service_update()
{
    bool request_recovery = false;
    bool request_scan_finish = false;
    bool request_scan_cancel = false;
    const TickType_t now_tick = xTaskGetTickCount();

    portENTER_CRITICAL(&g_lock);
    // 删除已保存网络优先于扫描/重连收口：Worker 会先取消扫描、释放射频，再擦除 NVS 凭据。
    // 这里在取用 recovery 请求之前就返回，保证重连请求仍在 g_recovery_requested 中等待。
    if (g_ready && g_clear_pending && !g_transition_running) {
        portEXIT_CRITICAL(&g_lock);
        (void)maybe_start_clear_worker();
        return;
    }
    if (g_ready && g_recovery_requested && !g_transition_running) {
        g_recovery_requested = false;
        request_recovery = true;
    }
    // 扫描状态机：SCAN_DONE / 超时 / 取消都只在这里转交给 Worker 收口，
    // 保证释放射频与恢复 BLE 的动作永远不在 UI 或事件循环任务上执行。
    if (g_ready && g_scan_active && !g_transition_running) {
        if (g_scan_cancel_requested) {
            request_scan_cancel = true;
        } else if (g_scan_done) {
            request_scan_finish = true;
        } else if ((now_tick - g_scan_armed_tick) > kScanDoneTimeout) {
            g_scan_timeout = true;
            request_scan_finish = true;
        }
    }
    portEXIT_CRITICAL(&g_lock);

    if (request_scan_cancel) {
        // 失败时保持标志位，下一个服务周期继续尝试。
        (void)start_worker(WorkerMode::ScanCancel);
    } else if (request_scan_finish) {
        (void)start_worker(WorkerMode::ScanFinish);
    }

    if (request_recovery) {
        const esp_err_t ret = start_worker(WorkerMode::Recover);
        if (ret != ESP_OK) {
            portENTER_CRITICAL(&g_lock);
            g_recovery_requested = true;
            portEXIT_CRITICAL(&g_lock);
        }
    }
}

void wifi_service_set_ble_fallback_enabled(bool enabled)
{
    portENTER_CRITICAL(&g_lock);
    g_ble_fallback_enabled = enabled;
    portEXIT_CRITICAL(&g_lock);
}

esp_err_t wifi_service_connect_saved(bool boot_restore)
{
    portENTER_CRITICAL(&g_lock);
    const bool configured = g_ready && g_configured;
    portEXIT_CRITICAL(&g_lock);
    if (!configured) return ESP_ERR_NOT_FOUND;
    return start_worker(boot_restore
        ? WorkerMode::ConnectSavedBoot
        : WorkerMode::ConnectSaved);
}

esp_err_t wifi_service_stop()
{
    bool active = false;
    portENTER_CRITICAL(&g_lock);
    if (!g_ready || g_transition_running) {
        portEXIT_CRITICAL(&g_lock);
        return ESP_ERR_INVALID_STATE;
    }
    active = g_connected || g_recovery_requested || g_scan_active || g_wifi_initialized ||
        g_wifi_started || g_sta_netif != nullptr || g_wifi_events != nullptr ||
        wifi_remote_service_is_running();
    if (!active) {
        g_recovery_requested = false;
        g_last_error = ESP_OK;
        g_state = g_configured ? WifiServiceState::ConfiguredIdle : WifiServiceState::Unconfigured;
        portEXIT_CRITICAL(&g_lock);
        // Also normalize the browse source when Wi-Fi was already down.
        const esp_err_t source_ret = device_settings_set_music_library_source(
            DeviceMusicLibrarySource::Local);
        if (source_ret != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi已关闭但切回本地曲库来源失败：%s", esp_err_to_name(source_ret));
        }
        return source_ret;
    }
    portEXIT_CRITICAL(&g_lock);
    return start_worker(WorkerMode::Stop);
}

esp_err_t wifi_service_submit_credentials(const char *ssid, const char *password)
{
    if (!credentials_valid(ssid, password)) return ESP_ERR_INVALID_ARG;

    const size_t ssid_len = strlen(ssid);
    const size_t password_len = strlen(password);
    portENTER_CRITICAL(&g_lock);
    // g_clear_pending 期间拒绝新凭据，避免“删除收尾”随后把刚提交的配置一起擦掉。
    if (!g_ready || g_transition_running || g_connected || g_clear_pending) {
        portEXIT_CRITICAL(&g_lock);
        return ESP_ERR_INVALID_STATE;
    }
    // Reset the credential value object before writing a new SSID/password.
    // Value-initialization clears both arrays without GCC class-memaccess warnings.
    g_pending = WifiCredentials{};
    memcpy(g_pending.ssid, ssid, ssid_len);
    if (password_len > 0U) memcpy(g_pending.password, password, password_len);
    g_pending_valid = true;
    portEXIT_CRITICAL(&g_lock);

    const esp_err_t ret = start_worker(WorkerMode::Provision);
    if (ret != ESP_OK) {
        portENTER_CRITICAL(&g_lock);
        g_pending_valid = false;
        portEXIT_CRITICAL(&g_lock);
    }
    return ret;
}

bool wifi_service_has_credentials()
{
    portENTER_CRITICAL(&g_lock);
    const bool configured = g_ready && g_configured;
    portEXIT_CRITICAL(&g_lock);
    return configured;
}

esp_err_t wifi_service_clear_credentials()
{
    portENTER_CRITICAL(&g_lock);
    if (!g_ready) {
        portEXIT_CRITICAL(&g_lock);
        return ESP_ERR_INVALID_STATE;
    }
    // 已受理过一次删除：重复点击直接返回受理成功，避免误报“没有已保存的 Wi-Fi”。
    if (g_clear_pending) {
        portEXIT_CRITICAL(&g_lock);
        return ESP_OK;
    }
    if (!g_configured) {
        portEXIT_CRITICAL(&g_lock);
        return ESP_ERR_NOT_FOUND;
    }
    // 立即从 RAM 摘除凭据：UI 重建页面时马上显示“无已保存网络”，
    // NVS 擦除与射频收尾统一交给 Worker，绝不在射频活跃时擦写。
    g_saved = WifiCredentials{};
    g_pending = WifiCredentials{};
    g_pending_valid = false;
    g_configured = false;
    g_clear_pending = true;
    portEXIT_CRITICAL(&g_lock);

    // 无线开关落盘：Wi-Fi 置为关闭，BLE 沿用当前保存值，避免下次开机去连已删除的网络。
    DeviceSettingsSnapshot settings = {};
    const bool ble_saved = device_settings_get_snapshot(&settings) ? settings.ble_enabled : true;
    const esp_err_t persist_ret = device_settings_set_wireless_enabled(ble_saved, false);
    if (persist_ret != ESP_OK) {
        ESP_LOGW(TAG, "删除Wi-Fi时保存无线开关失败：%s", esp_err_to_name(persist_ret));
    }
    // 收尾阶段按该值决定是否恢复 BLE（与开关关闭流程一致）。
    wifi_service_set_ble_fallback_enabled(ble_saved);
    ESP_LOGI(TAG, "Wi-Fi删除已保存网络：无线开关=Wi-Fi关/BLE%s", ble_saved ? "开" : "关");

    // 射频空闲时立即受理；连接/扫描/收尾进行中时保留 pending，由 wifi_service_update() 接手。
    const esp_err_t start_ret = maybe_start_clear_worker();
    if (start_ret != ESP_OK) {
        // 同一刻有其它 transition 正在启动时会走到这里；pending 已置位，服务周期会继续重试。
        ESP_LOGW(TAG, "Wi-Fi删除凭据请求延后处理：%s", esp_err_to_name(start_ret));
    }
    return ESP_OK;
}

bool wifi_service_owns_radio()
{
    portENTER_CRITICAL(&g_lock);
    const bool owns = g_transition_running || g_connected || g_recovery_requested || g_scan_active ||
        g_state == WifiServiceState::WifiInit || g_state == WifiServiceState::Connecting ||
        g_state == WifiServiceState::Scanning ||
        g_state == WifiServiceState::CleaningUp || g_state == WifiServiceState::RestoringBle;
    portEXIT_CRITICAL(&g_lock);
    return owns;
}

bool wifi_service_get_snapshot(WifiServiceSnapshot *out_snapshot)
{
    if (out_snapshot == nullptr) return false;
    portENTER_CRITICAL(&g_lock);
    out_snapshot->ready = g_ready;
    out_snapshot->configured = g_configured;
    out_snapshot->transition_running = g_transition_running;
    // 对业务层的 connected 表示完整 Wi-Fi 服务 READY，而不是仅仅 GOT_IP。
    out_snapshot->connected = g_connected && !g_transition_running &&
        g_state == WifiServiceState::Connected;
    out_snapshot->ble_fallback_enabled = g_ble_fallback_enabled;
    out_snapshot->state = g_state;
    out_snapshot->last_error = g_last_error;
    memcpy(out_snapshot->ssid, g_saved.ssid, sizeof(out_snapshot->ssid));
    portEXIT_CRITICAL(&g_lock);
    return out_snapshot->ready;
}

const char *wifi_service_state_name(WifiServiceState state)
{
    switch (state) {
        case WifiServiceState::Unconfigured: return "未配置";
        case WifiServiceState::ConfiguredIdle: return "已保存";
        case WifiServiceState::WaitingBleOff: return "关闭蓝牙";
        case WifiServiceState::SavingCredentials: return "保存配置";
        case WifiServiceState::WifiInit: return "初始化";
        case WifiServiceState::Connecting: return "连接中";
        case WifiServiceState::Connected: return "已连接";
        case WifiServiceState::CleaningUp: return "清理中";
        case WifiServiceState::RestoringBle: return "恢复蓝牙";
        case WifiServiceState::Failed: return "连接失败";
        case WifiServiceState::Scanning: return "扫描中";
        default: return "未知";
    }
}

// ---------------- R47：配网扫描对外接口 ----------------

esp_err_t wifi_service_scan_start()
{
    bool ready = false;
    bool busy = false;
    portENTER_CRITICAL(&g_lock);
    ready = g_ready;
    busy = g_transition_running || g_scan_active || g_connected || g_recovery_requested;
    if (ready && !busy) {
        // 每次扫描都从空白快照开始，UI 才能区分"新一轮扫描"和上一次结果。
        g_scan_snapshot = {};
        g_scan_snapshot.scanning = true;
        g_scan_done = false;
        g_scan_timeout = false;
        g_scan_cancel_requested = false;
    }
    portEXIT_CRITICAL(&g_lock);
    if (!ready) return ESP_ERR_INVALID_STATE;
    if (busy) return ESP_ERR_INVALID_STATE;

    const esp_err_t ret = start_worker(WorkerMode::Scan);
    if (ret != ESP_OK) {
        portENTER_CRITICAL(&g_lock);
        g_scan_snapshot = {};
        g_scan_snapshot.done = true;
        g_scan_snapshot.last_error = ret;
        portEXIT_CRITICAL(&g_lock);
        ESP_LOGW(TAG, "Wi-Fi扫描未能启动：%s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "Wi-Fi扫描已受理：先停BLE再启动STA扫描");
    return ESP_OK;
}

bool wifi_service_get_scan_snapshot(WifiScanSnapshot *out_snapshot)
{
    if (out_snapshot == nullptr) return false;
    portENTER_CRITICAL(&g_lock);
    *out_snapshot = g_scan_snapshot;
    const bool ready = g_ready;
    portEXIT_CRITICAL(&g_lock);
    return ready;
}

esp_err_t wifi_service_scan_cancel()
{
    bool ready = false;
    portENTER_CRITICAL(&g_lock);
    ready = g_ready;
    if (g_scan_active || g_scan_snapshot.scanning) {
        // 只置位，不直接动射频：真正的释放与 BLE 恢复由 wifi_service_update() 转交 Worker。
        g_scan_cancel_requested = true;
    }
    portEXIT_CRITICAL(&g_lock);
    if (!ready) return ESP_ERR_INVALID_STATE;
    return ESP_OK;
}
