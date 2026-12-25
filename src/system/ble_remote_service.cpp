#include "ble_remote_service.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "audio_service.h"
#include "bt_audio_source.h"
#include "bt_audio_sink.h"
#include "bt_audio_avrc.h"
#include "app/app_manager.h"
#include "battery_service.h"
#include "clock_service.h"
#include "media_catalog_v2.h"
#include "player_control.h"
#include "remote_music_seek.h"
#include "ui/screens/library_view.h"
#include "ui/screens/player_home.h"
#include "screen_lock_simple.h"
#include "player_state.h"
#include "wifi_service.h"
#include "app/video_app.h"
#include "app/visual_music_app.h"
#include "sleep_service.h"
#include "device_settings.h"
#if defined(CONFIG_BT_BLUEDROID_ENABLED) && CONFIG_BT_BLUEDROID_ENABLED && \
    defined(CONFIG_BT_BLE_ENABLED) && CONFIG_BT_BLE_ENABLED && \
    defined(CONFIG_BT_GATTS_ENABLE) && CONFIG_BT_GATTS_ENABLE && \
    defined(CONFIG_BT_BLE_42_FEATURES_SUPPORTED) && CONFIG_BT_BLE_42_FEATURES_SUPPORTED
#define FAKEPOD_BLE_FOUNDATION_ENABLED 1
#else
#define FAKEPOD_BLE_FOUNDATION_ENABLED 0
#endif

// 第一阶段迁移到 Bluedroid：手柄 HID Host（esp_hidh + GATTC）整体关闭，
// 第二阶段接入 A2DP Source 时再恢复。
#define FAKEPOD_BLE_HID_HOST_ENABLED 0

#if FAKEPOD_BLE_HID_HOST_ENABLED
#include "gamepad_input_service.h"
#include "esp_hidh.h"
#endif

#if FAKEPOD_BLE_FOUNDATION_ENABLED
#include "esp_bt.h"
#include "esp_bt_main.h"
#if CONFIG_BT_CLASSIC_ENABLED
#include "esp_gap_bt_api.h"
#endif
#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#endif

static const char *TAG = "BLE服务";

namespace {

static constexpr const char *kDeviceName = "FakePod";
static constexpr TickType_t kRetryDelay = pdMS_TO_TICKS(2000);
// Dual-mode Controller + A2DP + encrypted GATT may need more than 5 seconds on a busy device.
static constexpr TickType_t kStartTimeout = pdMS_TO_TICKS(15000);
static constexpr uint32_t kTransitionTaskStackBytes = 4096U;
static constexpr UBaseType_t kTransitionTaskPriority = 2U;
static constexpr BaseType_t kTransitionTaskCore = 1;

static portMUX_TYPE g_lock = portMUX_INITIALIZER_UNLOCKED;
static bool g_ready = false;
static bool g_desired_enabled = false;
static DeviceBluetoothMode g_mode = DeviceBluetoothMode::PhoneRemote;
static DeviceBluetoothMode g_active_mode = DeviceBluetoothMode::Off;
static bool g_stack_initialized = false;
static bool g_connected = false;
static bool g_transition_running = false;
// Classic A2DP role is mutually exclusive but BLE GATT stays active.
static DeviceBluetoothAudioRole g_audio_role_target = DeviceBluetoothAudioRole::Transmit;
static DeviceBluetoothAudioRole g_audio_role_active = DeviceBluetoothAudioRole::Transmit;
static bool g_audio_role_switching = false;
static esp_err_t g_audio_role_last_error = ESP_OK;

static const char *audio_role_name(DeviceBluetoothAudioRole role)
{
    switch (role) {
        case DeviceBluetoothAudioRole::Receive: return "RECEIVE";
        case DeviceBluetoothAudioRole::Transmit: return "TRANSMIT";
        case DeviceBluetoothAudioRole::Off: return "REMOTE_ONLY";
    }
    return "UNKNOWN";
}
static BleRemoteState g_state = BleRemoteState::Disabled;
static esp_err_t g_last_error = ESP_OK;
static TickType_t g_retry_due_tick = 0;
static TickType_t g_state_since_tick = 0;
static uint8_t g_startup_stage = 0; // Updated under g_lock, shown on the connection settings page.

#if FAKEPOD_BLE_FOUNDATION_ENABLED
// 协议层沿用原 NimBLE 的 ATT 错误码命名，这里映射到 Bluedroid 等价状态码。
#define BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN ESP_GATT_INVALID_ATTR_LEN
#define BLE_ATT_ERR_UNLIKELY ESP_GATT_ERR_UNLIKELY

// Bluedroid GATT Server 属性表布局：0=服务声明，1=Command 声明，2=Command 值，
// 3=Event 声明，4=Event 值，5=CCCD(0x2902)。
static constexpr uint8_t kControlAttrCount = 6U;
static constexpr uint8_t kIdxService = 0U;
static constexpr uint8_t kIdxCommandDecl = 1U;
static constexpr uint8_t kIdxCommandValue = 2U;
static constexpr uint8_t kIdxEventDecl = 3U;
static constexpr uint8_t kIdxEventValue = 4U;
static constexpr uint8_t kIdxEventCccd = 5U;
static constexpr uint16_t kControlAppId = 0U;
static constexpr size_t kAdvRawSize = 30U;

#if FAKEPOD_BLE_HID_HOST_ENABLED
// BLE HID Host state. Only one radio connection is allowed by sdkconfig; phone and
// controller modes are mutually exclusive and share the same Bluedroid host lifecycle.
static constexpr uint16_t kHidServiceUuid16 = 0x1812U;
static constexpr uint16_t kGamepadAppearance = 0x03C4U;
static constexpr uint16_t kJoystickAppearance = 0x03C3U;
static constexpr uint32_t kControllerScanDurationMs = 8000U;
static constexpr TickType_t kControllerScanRetryDelay = pdMS_TO_TICKS(1000);
static constexpr TickType_t kControllerCloseTimeout = pdMS_TO_TICKS(12000);
static constexpr uint32_t kControllerConnectTaskStackBytes = 6144U;
static constexpr UBaseType_t kControllerConnectTaskPriority = 2U;
static constexpr BaseType_t kControllerConnectTaskCore = 1;
static constexpr size_t kControllerNameBytes = 48U;

struct ControllerCandidate {
    uint8_t address[6] = {};
    uint8_t address_type = 0U;
    int8_t rssi = 0;
    uint16_t appearance = 0U;
    char name[kControllerNameBytes] = {};
};

static bool g_hidh_initialized = false;
static bool g_controller_scan_active = false;
static bool g_controller_stop_scan_requested = false;
static bool g_controller_candidate_ready = false;
static bool g_controller_connect_task_running = false;
static TickType_t g_controller_scan_due_tick = 0;
static ControllerCandidate g_controller_candidate = {};
static esp_hidh_dev_t *g_controller_dev = nullptr;
// 扫描诊断：每轮统计收到的广播条数，并只打印前若干条明细，避免刷屏。
static uint16_t g_controller_scan_report_count = 0;
static uint8_t g_controller_scan_log_budget = 0;
#endif

// Bluedroid GATT Server / GAP 运行期状态。
static esp_gatt_if_t g_gatts_if = ESP_GATT_IF_NONE;
static uint16_t g_control_handles[kControlAttrCount] = {};
static uint16_t g_conn_id = 0U;
static esp_bd_addr_t g_peer_bda = {};
static bool g_encrypted = false;
static bool g_bond_retry_done = false;
static bool g_service_started = false;
static bool g_adv_starting = false;
static bool g_app_registered = false;
static bool g_app_unregistered = false;

// create_attr_tab 使用的属性表定义。
static uint16_t g_primary_service_uuid = ESP_GATT_UUID_PRI_SERVICE;
static uint16_t g_char_declare_uuid = ESP_GATT_UUID_CHAR_DECLARE;
static uint16_t g_cccd_uuid = ESP_GATT_UUID_CHAR_CLIENT_CONFIG;
static uint8_t g_char_prop_command = ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_WRITE_NR;
static uint8_t g_char_prop_event = ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_NOTIFY;
static uint8_t g_cccd_value[2] = {};
static esp_gatts_attr_db_t g_control_attr_db[kControlAttrCount] = {};
static uint8_t g_adv_raw[kAdvRawSize] = {};
static esp_ble_adv_params_t g_adv_params = {};

// R46.0.12：保留手机写命令，并增加 FakePod -> 手机状态 Notify。
// Command/Event UUID 固定；Event 使用 20B Status + <=20B Metadata Chunk，默认 MTU=23 也可工作。
static constexpr uint16_t kMediaPlayerAppearance = 0x0280U;
static constexpr uint8_t kPhoneEventProtocolVersion = 1U;
static constexpr size_t kStatusPacketSize = 20U;
static constexpr size_t kMetadataChunkDataBytes = 14U;
static constexpr size_t kMetadataMaxBytes = 196U;
static constexpr TickType_t kStatusResyncInterval = pdMS_TO_TICKS(15000);
static constexpr TickType_t kStatusEventPollInterval = pdMS_TO_TICKS(250);
// R46.0.52：Notify无确认；每轮元数据完整发送后延迟重放一次，补首连窗口的丢包。
static constexpr TickType_t kMetadataReplayDelay = pdMS_TO_TICKS(750);
// R46.0.55：复用现有加密 Command Characteristic 分片下发 Wi-Fi 凭据，避免新增GATT句柄触发Android缓存。
static constexpr uint8_t kWifiProvisionCommand = 0x20U;
static constexpr size_t kWifiProvisionMaxBytes = 96U; // SSID<=32 + NUL + password<=63
// RTC对时Command：0x1C + 小端年份 + 月/日/时/分/秒，共8B。
// 完成Event：0x0B + 协议版本 + 结果 + 原日期时间 + 星期，共11B；0=成功，非0=失败。
static constexpr uint8_t kRtcSyncCommand = 0x1CU;
static constexpr uint8_t kRtcSyncEvent = 0x0BU;
static constexpr size_t kRtcSyncCommandBytes = 8U;
static constexpr size_t kRtcSyncEventBytes = 11U;
// 128 位 UUID 保持原字节序（小端存 LSB），与手机端协议一致。
static const uint8_t kControlServiceUuid[16] = {
    0x64, 0x6F, 0x50, 0x46, 0x6D, 0x0E, 0x3A, 0x8F,
    0x68, 0x4B, 0x4F, 0x2B, 0x10, 0x9C, 0x7A, 0x7D};
static const uint8_t kControlCommandUuid[16] = {
    0x64, 0x6F, 0x50, 0x46, 0x6D, 0x0E, 0x3A, 0x8F,
    0x68, 0x4B, 0x4F, 0x2B, 0x11, 0x9C, 0x7A, 0x7D};
static const uint8_t kControlEventUuid[16] = {
    0x64, 0x6F, 0x50, 0x46, 0x6D, 0x0E, 0x3A, 0x8F,
    0x68, 0x4B, 0x4F, 0x2B, 0x12, 0x9C, 0x7A, 0x7D};

static bool g_control_event_notify_enabled = false;
static bool g_force_status_notify = false;
static Pcf85063DateTime g_rtc_sync_request = {};
static bool g_rtc_sync_request_pending = false;
static uint8_t g_rtc_sync_notify_packet[kRtcSyncEventBytes] = {};
static bool g_rtc_sync_notify_pending = false;
// The host only assembles bounded command bytes. The runtime pump owns replies.
static uint8_t g_ble_library_request[32] = {};
static uint8_t g_ble_library_received = 0;
static bool g_ble_library_request_ready = false;
static uint32_t g_ble_library_epoch = 0;
static bool g_ble_library_pumping = false;
static bool g_force_metadata_refresh = false;
static TickType_t g_status_notify_due_tick = 0;
static TickType_t g_status_event_poll_due_tick = 0;
static uint8_t g_last_status_packet[kStatusPacketSize] = {};
static uint32_t g_last_status_playback_revision = 0U;
static uint32_t g_last_status_seek_revision = 0U;

enum class PhoneMediaContext : uint8_t
{
    Music = 0U,
    Video,
    Nsf,
};

static bool g_metadata_source_initialized = false;
static PhoneMediaContext g_metadata_context = PhoneMediaContext::Music;
static uint32_t g_metadata_track_index = UINT32_MAX;
static uint32_t g_metadata_catalog_generation = 0U;
static uint32_t g_metadata_source_revision = 0U;
static uint16_t g_metadata_sequence = 0U;
static char g_metadata_payload[kMetadataMaxBytes + 1U] = {};
static size_t g_metadata_size = 0U;
static uint8_t g_metadata_chunk_index = 0U;
static uint8_t g_metadata_chunk_count = 0U;
static uint8_t g_metadata_send_pass = 0U; // 0=首发，1=可靠性补发
static TickType_t g_metadata_replay_due_tick = 0;

// Companion BLE cover chunks (0x40..0x42) are intentionally unsupported.
// Only native AVRCP 1.6 Cover Art transfers album artwork. Preserve 20-byte
// remote-control GATT commands and Wi-Fi provisioning behavior.
static constexpr size_t kRemoteCommandMaxPacketBytes = 20U;

static bool g_wifi_provision_active = false;
static uint8_t g_wifi_provision_transaction = 0U;
static uint8_t g_wifi_provision_total = 0U;
static uint8_t g_wifi_provision_next_offset = 0U;
static uint8_t g_wifi_provision_payload[kWifiProvisionMaxBytes] = {};
#endif

static bool tick_due(TickType_t now, TickType_t due)
{
    return static_cast<int32_t>(now - due) >= 0;
}

static void set_state_locked(BleRemoteState state, esp_err_t error = ESP_OK)
{
    g_state = state;
    g_last_error = error;
    g_state_since_tick = xTaskGetTickCount();
}

// Stage markers are intentionally independent of g_state: GATT registers asynchronously.
// This makes a stuck 'Starting' screen diagnosable without requiring a serial terminal.
static void set_startup_stage(uint8_t stage, const char *description)
{
    portENTER_CRITICAL(&g_lock);
    g_startup_stage = stage;
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGI(TAG, "BLE_START step=%u %s", static_cast<unsigned>(stage), description);
}

static bool desired_enabled()
{
    portENTER_CRITICAL(&g_lock);
    const bool enabled = g_desired_enabled;
    portEXIT_CRITICAL(&g_lock);
    return enabled;
}

#if FAKEPOD_BLE_FOUNDATION_ENABLED

static const char *control_command_name(uint8_t command)
{
    switch (command) {
        case 0x01U: return "播放/暂停";
        case 0x02U: return "下一曲";
        case 0x03U: return "上一曲";
        case 0x04U: return "音量+";
        case 0x05U: return "音量-";
        case 0x06U: return "音量设置";
        case 0x10U: return "循环模式";
        case 0x11U: return "音乐视图";
        case 0x12U: return "唤醒解锁";
        case 0x13U: return "锁屏";
        case 0x14U: return "AOD";
        case 0x15U: return "息屏";
        case 0x16U: return "磁带封面位置";
        case 0x17U: return "频谱样式";
        case 0x19U: return "睡眠关机定时";
        case 0x1AU: return "屏幕亮度";
        case 0x1BU: return "音频输出模式";
        case 0x1CU: return "RTC对时";
        default: return "未知";
    }
}

static bool music_remote_ui_available()
{
    return app_manager_foreground() == AppId::Music &&
        !visual_music_app_remote_control_active() && !video_app_remote_control_active();
}

// DeviceAudioOutputMode 与 AudioOutputMode 枚举顺序不同，必须显式映射。
static AudioOutputMode audio_mode_from_device(DeviceAudioOutputMode mode)
{
    switch (mode) {
        case DeviceAudioOutputMode::MediumHeadphones:
            return AudioOutputMode::MediumHeadphones;
        case DeviceAudioOutputMode::LineDirect:
            return AudioOutputMode::LineDirect;
        case DeviceAudioOutputMode::HighImpedanceHeadphones:
            return AudioOutputMode::HighImpedanceHeadphones;
        case DeviceAudioOutputMode::LineOut:
            return AudioOutputMode::LineOut;
        case DeviceAudioOutputMode::NormalHeadphones:
        default:
            return AudioOutputMode::NormalHeadphones;
    }
}

// 远程设置屏幕亮度：持久化 + 立即应用（screen_lock 内部仅置 pending，线程安全）。
static bool remote_set_brightness(uint8_t level)
{
    if (level < 5U || level > 100U) return false;
    const esp_err_t persist = device_settings_set_brightness_level(level);
    if (persist == ESP_OK) (void)screen_lock_simple_set_normal_brightness(level);
    return persist == ESP_OK;
}

// 远程设置音频输出模式：先切硬件，成功后持久化；持久化失败回滚硬件，保证三者一致。
static bool remote_set_audio_output_mode(uint8_t raw)
{
    if (raw > static_cast<uint8_t>(DeviceAudioOutputMode::MediumHeadphones)) return false;
    const DeviceAudioOutputMode requested = static_cast<DeviceAudioOutputMode>(raw);
    DeviceSettingsSnapshot before = {};
    (void)device_settings_get_snapshot(&before);
    if (before.audio_output_mode == requested) return true;

    const bool audio_ok = audio_service_set_output_mode(audio_mode_from_device(requested), true);
    esp_err_t persist_ret = ESP_FAIL;
    if (audio_ok) {
        persist_ret = device_settings_set_audio_output_mode(requested);
        if (persist_ret != ESP_OK) {
            (void)audio_service_set_output_mode(audio_mode_from_device(before.audio_output_mode), true);
        }
    }
    return audio_ok && persist_ret == ESP_OK;
}

static bool execute_control_command(uint8_t command, uint8_t value = 0U)
{
    // Phone A2DP Sink is the current media owner. BLE Remote's playback
    // and master-volume commands must bypass legacy NSF/Video dispatch even
    // when their app state remains loaded in the background.
    if (bt_audio_avrc_is_sink_mode()) {
        switch (command) {
            case 0x01U: return player_control_toggle_play_pause();
            case 0x02U: return player_control_next();
            case 0x03U: return player_control_previous();
            case 0x04U: return player_control_volume_up(1U);
            case 0x05U: return player_control_volume_down(1U);
            case 0x06U: return value <= 100U && player_control_set_volume(value);
            default: break;
        }
    }
    if (command >= 0x01U && command <= 0x03U && visual_music_app_remote_control_active()) {
        const NsfRemoteCommand nsf_command = command == 0x01U
            ? NsfRemoteCommand::TogglePlayPause
            : (command == 0x02U ? NsfRemoteCommand::Next : NsfRemoteCommand::Previous);
        return visual_music_app_remote_submit(nsf_command);
    }
    if (command >= 0x01U && command <= 0x03U && video_app_remote_control_active()) {
        const VideoRemoteCommand video_command = command == 0x01U
            ? VideoRemoteCommand::TogglePlayPause
            : (command == 0x02U ? VideoRemoteCommand::Next : VideoRemoteCommand::Previous);
        return video_app_remote_submit(video_command);
    }

    switch (command) {
        case 0x01U: return player_control_toggle_play_pause();
        case 0x02U: return player_control_next();
        case 0x03U: return player_control_previous();
        case 0x04U: return player_control_volume_up(1U);
        case 0x05U: return player_control_volume_down(1U);
        case 0x06U: return value <= 100U && player_control_set_volume(value);
        case 0x10U: return value <= 3U && music_remote_ui_available() &&
            player_control_set_loop_mode(static_cast<PlayerLoopMode>(value));
        case 0x11U: return value <= 3U && music_remote_ui_available() && player_home_remote_request_view(value);
        case 0x12U: return music_remote_ui_available() && screen_lock_simple_remote_request(1U);
        case 0x13U: return music_remote_ui_available() && screen_lock_simple_remote_request(2U);
        case 0x14U: return music_remote_ui_available() && screen_lock_simple_remote_request(3U);
        case 0x15U: return music_remote_ui_available() && screen_lock_simple_remote_request(4U);
        case 0x16U: return value <= 1U && music_remote_ui_available() && player_home_remote_request_cover_shift(value);
        case 0x17U: return value <= 2U && music_remote_ui_available() && player_home_remote_request_spectrum_style(value);
        case 0x19U: return sleep_service_set_timer_minutes(value);  // 系统设置，不要求音乐前台
        case 0x1AU: return remote_set_brightness(value);            // 系统设置：屏幕亮度
        case 0x1BU: return remote_set_audio_output_mode(value);     // 系统设置：音频输出模式
        default: return false;
    }
}

static void write_u16_le(uint8_t *dst, uint16_t value)
{
    dst[0] = static_cast<uint8_t>(value & 0xFFU);
    dst[1] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
}

static void write_u32_le(uint8_t *dst, uint32_t value)
{
    dst[0] = static_cast<uint8_t>(value & 0xFFU);
    dst[1] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
    dst[2] = static_cast<uint8_t>((value >> 16U) & 0xFFU);
    dst[3] = static_cast<uint8_t>((value >> 24U) & 0xFFU);
}

static uint32_t clamp_u64_to_u32(uint64_t value)
{
    return value > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(value);
}

static size_t trim_truncated_utf8_tail(char *text, size_t size)
{
    // 只有 snprintf 真的发生截断时才调用；宁可丢掉最后一个完整多字节字符，
    // 也不把半个 UTF-8 字符发给手机。
    while (size > 0U && (static_cast<uint8_t>(text[size - 1U]) & 0xC0U) == 0x80U) {
        --size;
    }
    if (size > 0U && (static_cast<uint8_t>(text[size - 1U]) & 0x80U) != 0U) {
        --size;
    }
    text[size] = '\0';
    return size;
}

static void queue_metadata_text(
    const char *title,
    const char *artist,
    uint32_t track_index,
    uint32_t catalog_generation,
    PhoneMediaContext context,
    uint32_t source_revision)
{
    const int written = snprintf(
        g_metadata_payload,
        sizeof(g_metadata_payload),
        "%s\n%s",
        title != nullptr ? title : "",
        artist != nullptr ? artist : "");

    if (written < 0) {
        g_metadata_payload[0] = '\0';
        g_metadata_size = 0U;
    } else if (static_cast<size_t>(written) >= sizeof(g_metadata_payload)) {
        g_metadata_size = trim_truncated_utf8_tail(g_metadata_payload, kMetadataMaxBytes);
    } else {
        g_metadata_size = static_cast<size_t>(written);
    }

    ++g_metadata_sequence;
    g_metadata_track_index = track_index;
    g_metadata_catalog_generation = catalog_generation;
    g_metadata_context = context;
    g_metadata_source_revision = source_revision;
    g_metadata_source_initialized = true;
    g_metadata_chunk_index = 0U;
    g_metadata_chunk_count = static_cast<uint8_t>(
        (g_metadata_size + kMetadataChunkDataBytes - 1U) / kMetadataChunkDataBytes);
    if (g_metadata_chunk_count == 0U) g_metadata_chunk_count = 1U;
    g_metadata_send_pass = 0U;
    g_metadata_replay_due_tick = 0;
}

static void queue_metadata(uint32_t track_index, uint32_t catalog_generation)
{
    const char *title = "";
    const char *artist = "";
    MediaTrackViewV2 view = {};
    if (track_index != UINT32_MAX && player_state_is_ready() &&
        player_state_get_index() == track_index && player_state_get_track_view(&view)) {
        if (view.title != nullptr) title = view.title;
        if (view.artist != nullptr) artist = view.artist;
        catalog_generation = view.generation;
    }
    queue_metadata_text(
        title, artist, track_index, catalog_generation, PhoneMediaContext::Music, 0U);
}

static void ensure_metadata_for_track(uint32_t track_index)
{
    uint32_t generation = 0U;
    if (track_index != UINT32_MAX) {
        MediaTrackViewV2 view = {};
        if (player_state_is_ready() && player_state_get_index() == track_index &&
            player_state_get_track_view(&view)) generation = view.generation;
    }

    if (!g_metadata_source_initialized || g_metadata_context != PhoneMediaContext::Music ||
        track_index != g_metadata_track_index ||
        generation != g_metadata_catalog_generation ||
        g_metadata_source_revision != 0U) {
        // Clear former AVRCP phone media when returning to Local/NAS.
        queue_metadata(track_index, generation);
    }
}

static void ensure_metadata_for_video(const VideoRemoteSnapshot &video)
{
    if (!g_metadata_source_initialized || g_metadata_context != PhoneMediaContext::Video ||
        video.item_index != g_metadata_track_index ||
        video.metadata_revision != g_metadata_source_revision) {
        queue_metadata_text(
            video.title, "视频", video.item_index, 0U,
            PhoneMediaContext::Video, video.metadata_revision);
    }
}

static void ensure_metadata_for_nsf(const NsfRemoteSnapshot &nsf)
{
    if (!g_metadata_source_initialized || g_metadata_context != PhoneMediaContext::Nsf ||
        nsf.track_index != g_metadata_track_index ||
        nsf.metadata_revision != g_metadata_source_revision) {
        queue_metadata_text(
            nsf.title, nsf.artist, nsf.track_index, 0U,
            PhoneMediaContext::Nsf, nsf.metadata_revision);
    }
}

static void build_status_packet(
    uint8_t *packet,
    uint32_t *out_playback_revision = nullptr,
    uint32_t *out_seek_revision = nullptr)
{
    memset(packet, 0, kStatusPacketSize);
    packet[0] = 0x01U; // Status packet
    packet[1] = kPhoneEventProtocolVersion;

    AudioStateSnapshot audio = {};
    const bool audio_valid = audio_service_get_snapshot(&audio) && audio.ready;
    NsfRemoteSnapshot nsf = {};
    const bool nsf_valid = visual_music_app_get_remote_snapshot(&nsf) && nsf.active;
    VideoRemoteSnapshot video = {};
    const bool video_valid = !nsf_valid && video_app_get_remote_snapshot(&video) && video.active;
    const bool phone_mode = bt_audio_avrc_is_sink_mode();
    BtAudioAvrcSnapshot phone = {};
    BtAudioSinkSnapshot phone_stream = {};
    if (phone_mode) {
        (void)bt_audio_avrc_get_snapshot(&phone);
        (void)bt_audio_sink_get_snapshot(&phone_stream);
    }
    const uint32_t track_index = phone_mode ? UINT32_MAX : (nsf_valid
        ? nsf.track_index
        : (video_valid ? video.item_index : (audio_valid ? audio.track_index : UINT32_MAX)));
    if (out_playback_revision != nullptr) {
        *out_playback_revision = phone_mode ? phone.playback_revision : (nsf_valid
            ? nsf.playback_revision
            : (video_valid ? video.playback_revision : (audio_valid ? audio.playback_revision : 0U)));
    }
    if (out_seek_revision != nullptr) {
        *out_seek_revision = phone_mode ? 0U :
            ((nsf_valid || video_valid) ? 0U : (audio_valid ? audio.seek_revision : 0U));
    }
    if (phone_mode) {
        if (!g_metadata_source_initialized ||
            g_metadata_context != PhoneMediaContext::Music ||
            g_metadata_source_revision != phone.metadata_revision ||
            g_metadata_track_index != UINT32_MAX) {
            // Same existing BLE Remote metadata packet/chunk format, but the
            // source is phone AVRCP rather than the FakePod local catalog.
            queue_metadata_text(
                phone.title, phone.artist, UINT32_MAX, 0U,
                PhoneMediaContext::Music, phone.metadata_revision);
        }
    } else if (nsf_valid) ensure_metadata_for_nsf(nsf);
    else if (video_valid) ensure_metadata_for_video(video);
    else ensure_metadata_for_track(track_index);

    packet[2] = phone_mode
        ? static_cast<uint8_t>(phone.playback_known
            ? (phone.playing ? AudioPlaybackState::Playing : AudioPlaybackState::Paused)
            : (phone_stream.streaming ? AudioPlaybackState::Playing : AudioPlaybackState::Stopped))
        : (nsf_valid
        ? static_cast<uint8_t>(nsf.paused
            ? AudioPlaybackState::Paused
            : (nsf.playing ? AudioPlaybackState::Playing : AudioPlaybackState::Preparing))
        : (video_valid
            ? static_cast<uint8_t>(video.paused
                ? AudioPlaybackState::Paused
                : (video.playing ? AudioPlaybackState::Playing : AudioPlaybackState::Preparing))
            : (audio_valid ? static_cast<uint8_t>(audio.state) : 0xFFU)));
    packet[3] = audio_valid ? audio.volume_percent : 0U;

    BatterySnapshot battery = {};
    const bool battery_valid = battery_service_get_snapshot(&battery) && battery.valid;
    packet[4] = battery_valid ? battery.percent : 0xFFU;

    uint8_t flags = 0U;
    if (audio_valid && audio.user_muted) flags |= 0x01U;
    if (battery_valid) flags |= 0x02U;
    if (track_index != UINT32_MAX) flags |= 0x04U;
    if (!phone_mode && video_valid) flags |= 0x08U; // media context = VIDEO
    if (!phone_mode && nsf_valid) flags |= 0x10U;   // R46.0.50: media context = NSF
    if (music_remote_ui_available()) flags |= 0x20U; // Music APP foreground
    if (!phone_mode && (player_state_get_source() == PlayerMediaSource::Nas ||
        (audio_valid && audio.source == AudioPlaybackSource::NasHttp))) flags |= 0x40U;
    if (!phone_mode && !nsf_valid && !video_valid && music_remote_ui_available() && audio_valid &&
        player_control_local_seek_available(audio)) flags |= 0x80U;
    packet[5] = flags;

    write_u32_le(&packet[6], track_index);
    write_u32_le(&packet[10], phone_mode ? phone.position_ms : (nsf_valid
        ? nsf.position_ms
        : (video_valid
            ? video.position_ms
            : (audio_valid ? clamp_u64_to_u32(audio.position_ms) : 0U))));

    uint64_t duration_ms = phone_mode ? phone.duration_ms :
        (nsf_valid ? nsf.duration_ms : (video_valid ? video.duration_ms : 0ULL));
    if (!phone_mode && !nsf_valid && !video_valid && audio_valid &&
        audio.sample_rate_hz > 0U && audio.total_frames > 0ULL) {
        duration_ms = (audio.total_frames * 1000ULL) / audio.sample_rate_hz;
    }
    write_u32_le(&packet[14], clamp_u64_to_u32(duration_ms));
    write_u16_le(&packet[18], g_metadata_sequence);
}

static bool connection_is_encrypted()
{
    portENTER_CRITICAL(&g_lock);
    const bool encrypted = g_encrypted;
    portEXIT_CRITICAL(&g_lock);
    return encrypted;
}

static int notify_phone_event(uint16_t conn_id, const void *data, size_t size)
{
    if (data == nullptr || size == 0U || size > kStatusPacketSize) {
        return ESP_GATT_INVALID_ATTR_LEN;
    }
    if (g_gatts_if == ESP_GATT_IF_NONE || g_control_handles[kIdxEventValue] == 0U) {
        return ESP_GATT_INVALID_HANDLE;
    }
    const esp_err_t err = esp_ble_gatts_send_indicate(
        g_gatts_if, conn_id, g_control_handles[kIdxEventValue],
        static_cast<uint16_t>(size),
        const_cast<uint8_t *>(static_cast<const uint8_t *>(data)), false);
    return err == ESP_OK ? 0 : static_cast<int>(err);
}

// A 255-byte existing library frame is wrapped in <=20-byte BLE values.
// Keep the current fragment on notify backpressure; never advance on ENOMEM.
static void update_phone_library_notify()
{
    uint16_t conn;
    uint32_t epoch;
    portENTER_CRITICAL(&g_lock);
    const bool usable = g_connected && g_control_event_notify_enabled && !g_ble_library_pumping;
    conn = g_conn_id; epoch = g_ble_library_epoch;
    if (usable) g_ble_library_pumping = true;
    portEXIT_CRITICAL(&g_lock);
    if (!usable) return;
    static uint32_t seen_epoch = UINT32_MAX;
    static uint8_t frame[255];
    static size_t frame_size = 0, offset = 0;
    if (seen_epoch != epoch) {
        seen_epoch = epoch; frame_size = offset = 0;
        library_view_remote_reset();
    }
    portENTER_CRITICAL(&g_lock);
    const bool request_waiting = g_ble_library_request_ready;
    portEXIT_CRITICAL(&g_lock);
    if (!request_waiting && frame_size == 0 && !library_view_remote_pending()) {
        portENTER_CRITICAL(&g_lock);g_ble_library_pumping = false;portEXIT_CRITICAL(&g_lock);
        return;
    }
    if (connection_is_encrypted()) {
        uint8_t request[32]; bool queued;
        portENTER_CRITICAL(&g_lock);
        queued = g_ble_library_request_ready;
        if (queued) memcpy(request, g_ble_library_request, sizeof(request));
        portEXIT_CRITICAL(&g_lock);
        if (queued && frame_size == 0 && library_view_remote_submit(request, sizeof(request))) {
            portENTER_CRITICAL(&g_lock);
            if (epoch == g_ble_library_epoch) g_ble_library_request_ready = false;
            portEXIT_CRITICAL(&g_lock);
        }
        for (unsigned burst = 0; burst < 8; ++burst) {
            portENTER_CRITICAL(&g_lock);
            const bool current = epoch == g_ble_library_epoch && conn == g_conn_id && g_control_event_notify_enabled;
            portEXIT_CRITICAL(&g_lock);
            if (!current) break;
            if (!frame_size) {
                if (!library_view_remote_take_frame(frame, &frame_size)) break;
                offset = 0;
            }
            size_t n = frame_size - offset;
            if (n > 17) n = 17;
            uint8_t packet[20] = {7, uint8_t(offset), uint8_t(frame_size)};
            memcpy(packet + 3, frame + offset, n);
            if (notify_phone_event(conn, packet, n + 3) != 0) break;
            offset += n;
            if (offset == frame_size) frame_size = offset = 0;
        }
    }
    portENTER_CRITICAL(&g_lock);g_ble_library_pumping = false;portEXIT_CRITICAL(&g_lock);
}

static int handle_library_fragment(const uint8_t *payload, size_t size)
{
    if (size != 18 || (payload[1] != 0 && payload[1] != 16)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    int result = 0;
    portENTER_CRITICAL(&g_lock);
    if (g_ble_library_request_ready) result = BLE_ATT_ERR_UNLIKELY;
    else {
        const uint8_t offset = payload[1];
        if (offset == 0) g_ble_library_received = 0;
        if (offset != g_ble_library_received) {g_ble_library_received = 0;result = BLE_ATT_ERR_UNLIKELY;}
        else {
            memcpy(g_ble_library_request + offset, payload + 2, 16);
            g_ble_library_received += 16;
            if (g_ble_library_received == 32) {
                // BLE may never export NAS data, even after a device-side source change.
                if (g_ble_library_request[0] != 0x30 || g_ble_library_request[1] != 1 ||
                    (g_ble_library_request[3] != 0 && g_ble_library_request[3] != 255)) result = BLE_ATT_ERR_UNLIKELY;
                else {g_ble_library_request[3] = 0;g_ble_library_request_ready = true;}
                g_ble_library_received = 0;
            }
        }
    }
    portEXIT_CRITICAL(&g_lock);
    return result;
}

static bool status_semantic_changed(const uint8_t *packet)
{
    // position_ms(10..13) 由手机本地单调时钟推进，不参与事件变化判断。
    // battery_percent(4) 与 battery_valid 标志位(5.bit1) 只随 15 秒校时或其它事件顺带同步，
    // 避免电量 ADC 在百分比边界附近抖动时单独触发 BLE Notify。
    const uint8_t flags_changed = static_cast<uint8_t>(
        (packet[5] ^ g_last_status_packet[5]) & static_cast<uint8_t>(~0x02U));
    return packet[2] != g_last_status_packet[2] ||
        packet[3] != g_last_status_packet[3] ||
        flags_changed != 0U ||
        memcmp(&packet[6], &g_last_status_packet[6], 4U) != 0 ||
        memcmp(&packet[14], &g_last_status_packet[14], 6U) != 0;
}

static bool send_next_metadata_chunk(uint16_t conn_handle)
{
    if (g_metadata_chunk_index >= g_metadata_chunk_count) return false;

    uint8_t packet[6U + kMetadataChunkDataBytes] = {};
    packet[0] = 0x02U; // Metadata chunk
    packet[1] = kPhoneEventProtocolVersion;
    write_u16_le(&packet[2], g_metadata_sequence);
    packet[4] = g_metadata_chunk_index;
    packet[5] = g_metadata_chunk_count;

    const size_t offset = static_cast<size_t>(g_metadata_chunk_index) * kMetadataChunkDataBytes;
    const size_t remaining = offset < g_metadata_size ? g_metadata_size - offset : 0U;
    const size_t chunk_size = remaining > kMetadataChunkDataBytes
        ? kMetadataChunkDataBytes
        : remaining;
    if (chunk_size > 0U) memcpy(&packet[6], &g_metadata_payload[offset], chunk_size);

    const int rc = notify_phone_event(conn_handle, packet, 6U + chunk_size);
    if (rc != 0) return true;

    ++g_metadata_chunk_index;
    if (g_metadata_chunk_index >= g_metadata_chunk_count && g_metadata_send_pass == 0U) {
        g_metadata_replay_due_tick = xTaskGetTickCount() + kMetadataReplayDelay;
    }
    return g_metadata_chunk_index < g_metadata_chunk_count;
}

static uint8_t g_last_remote_ui_status[6] = {0xFFU, 0, 0, 0, 0, 0};
static TickType_t g_remote_ui_resend_due = 0;
static uint8_t g_last_visual_status[4] = {0xFFU, 0, 0, 0};
static TickType_t g_visual_resend_due = 0;
static uint8_t g_last_seek_status[19] = {0xFFU};
static TickType_t g_seek_resend_due = 0;
static uint8_t g_last_sleep_timer_status[3] = {0xFFU, 0, 0};
static TickType_t g_sleep_timer_resend_due = 0;
static uint8_t g_last_brightness_status[3] = {0xFFU, 0, 0};
static TickType_t g_brightness_resend_due = 0;
static uint8_t g_last_output_mode_status[3] = {0xFFU, 0, 0};
static TickType_t g_output_mode_resend_due = 0;
static TickType_t g_aux_check_due = 0;

static void build_remote_ui_status(uint8_t packet[6])
{
    packet[0] = 0x03U; packet[1] = kPhoneEventProtocolVersion;
    packet[2] = static_cast<uint8_t>(player_control_get_loop_mode());
    packet[3] = player_home_remote_get_view();
    packet[4] = static_cast<uint8_t>(screen_lock_simple_get_power());
    packet[5] = static_cast<uint8_t>(screen_lock_simple_get_lock());
}

static void update_phone_state_notify(TickType_t now)
{
    uint16_t conn_handle = 0U;
    bool notify_enabled = false;
    bool force_status = false;
    bool force_metadata_refresh = false;
    TickType_t resync_due_tick = 0;
    TickType_t poll_due_tick = 0;

    portENTER_CRITICAL(&g_lock);
    conn_handle = g_conn_id;
    notify_enabled = g_control_event_notify_enabled;
    force_status = g_force_status_notify;
    force_metadata_refresh = g_force_metadata_refresh;
    resync_due_tick = g_status_notify_due_tick;
    poll_due_tick = g_status_event_poll_due_tick;
    portEXIT_CRITICAL(&g_lock);

    if (!notify_enabled || !g_connected || g_control_handles[kIdxEventValue] == 0U) {
        return;
    }

    // RTC对时结果优先于周期状态发送；未订阅或发送失败时保留pending，不影响RTC写入。
    uint8_t rtc_sync_packet[kRtcSyncEventBytes] = {};
    portENTER_CRITICAL(&g_lock);
    const bool rtc_sync_pending = g_rtc_sync_notify_pending;
    if (rtc_sync_pending) {
        memcpy(rtc_sync_packet, g_rtc_sync_notify_packet, sizeof(rtc_sync_packet));
    }
    portEXIT_CRITICAL(&g_lock);
    if (rtc_sync_pending) {
        if (!connection_is_encrypted()) return;
        if (notify_phone_event(conn_handle, rtc_sync_packet, sizeof(rtc_sync_packet)) == 0) {
            portENTER_CRITICAL(&g_lock);
            g_rtc_sync_notify_pending = false;
            portEXIT_CRITICAL(&g_lock);
        }
        return;
    }

    // Sample stable control snapshots at 100ms, but keep metadata fragmentation fast.
    if (!force_status && !force_metadata_refresh && g_aux_check_due != 0 && !tick_due(now, g_aux_check_due)) {
        if (g_metadata_chunk_index < g_metadata_chunk_count && connection_is_encrypted())
            (void)send_next_metadata_chunk(conn_handle);
        return;
    }
    if (!connection_is_encrypted()) return;
    g_aux_check_due = now + pdMS_TO_TICKS(100);
    uint8_t seek_status[19] = {};
    remote_music_seek_build_status(seek_status, music_remote_ui_available());
    if (memcmp(seek_status, g_last_seek_status, sizeof(seek_status)) != 0 ||
        g_seek_resend_due == 0 || tick_due(now, g_seek_resend_due)) {
        if (notify_phone_event(conn_handle, seek_status, sizeof(seek_status)) == 0) {
            memcpy(g_last_seek_status, seek_status, sizeof(seek_status));
            g_seek_resend_due = now + pdMS_TO_TICKS(15000);
        }
        return;
    }

    uint8_t ui_status[6] = {};
    build_remote_ui_status(ui_status);
    if (memcmp(ui_status, g_last_remote_ui_status, sizeof(ui_status)) != 0 ||
        g_remote_ui_resend_due == 0 || tick_due(now, g_remote_ui_resend_due)) {
        if (notify_phone_event(conn_handle, ui_status, sizeof(ui_status)) == 0) {
            memcpy(g_last_remote_ui_status, ui_status, sizeof(ui_status));
            g_remote_ui_resend_due = now + pdMS_TO_TICKS(15000);
        }
        return;
    }

    const uint8_t visual_status[4] = {
        0x04U, kPhoneEventProtocolVersion, 0x03U, player_home_remote_get_spectrum_style()};
    if (memcmp(visual_status, g_last_visual_status, sizeof(visual_status)) != 0 ||
        g_visual_resend_due == 0 || tick_due(now, g_visual_resend_due)) {
        if (notify_phone_event(conn_handle, visual_status, sizeof(visual_status)) == 0) {
            memcpy(g_last_visual_status, visual_status, sizeof(visual_status));
            g_visual_resend_due = now + pdMS_TO_TICKS(15000);
        }
        return;
    }

    // 睡眠关机定时（运行时状态）：变化即推、15s 重发。APP 据此显示当前档位。
    const uint8_t sleep_timer_status[3] = {
        0x08U, kPhoneEventProtocolVersion, sleep_service_get_timer_minutes()};
    if (memcmp(sleep_timer_status, g_last_sleep_timer_status, sizeof(sleep_timer_status)) != 0 ||
        g_sleep_timer_resend_due == 0 || tick_due(now, g_sleep_timer_resend_due)) {
        if (notify_phone_event(conn_handle, sleep_timer_status, sizeof(sleep_timer_status)) == 0) {
            memcpy(g_last_sleep_timer_status, sleep_timer_status, sizeof(sleep_timer_status));
            g_sleep_timer_resend_due = now + pdMS_TO_TICKS(15000);
        }
        return;
    }

    // 屏幕亮度 / 音频输出模式（持久化设置）：变化即推、15s 重发。
    // 设备端设置页手动修改也会同步推送到 APP，保持两端一致。
    DeviceSettingsSnapshot dev_snap = {};
    const bool have_dev_snap = device_settings_get_snapshot(&dev_snap);
    uint8_t brightness_level = 0U;
    uint8_t output_mode_raw = 0U;
    if (have_dev_snap) {
        brightness_level = dev_snap.brightness_level;
        output_mode_raw = static_cast<uint8_t>(dev_snap.audio_output_mode);
    }

    const uint8_t brightness_status[3] = {
        0x09U, kPhoneEventProtocolVersion, brightness_level};
    if (memcmp(brightness_status, g_last_brightness_status, sizeof(brightness_status)) != 0 ||
        g_brightness_resend_due == 0 || tick_due(now, g_brightness_resend_due)) {
        if (notify_phone_event(conn_handle, brightness_status, sizeof(brightness_status)) == 0) {
            memcpy(g_last_brightness_status, brightness_status, sizeof(brightness_status));
            g_brightness_resend_due = now + pdMS_TO_TICKS(15000);
        }
        return;
    }

    const uint8_t output_mode_status[3] = {
        0x0AU, kPhoneEventProtocolVersion, output_mode_raw};
    if (memcmp(output_mode_status, g_last_output_mode_status, sizeof(output_mode_status)) != 0 ||
        g_output_mode_resend_due == 0 || tick_due(now, g_output_mode_resend_due)) {
        if (notify_phone_event(conn_handle, output_mode_status, sizeof(output_mode_status)) == 0) {
            memcpy(g_last_output_mode_status, output_mode_status, sizeof(output_mode_status));
            g_output_mode_resend_due = now + pdMS_TO_TICKS(15000);
        }
        return;
    }

    if (force_metadata_refresh) {
        portENTER_CRITICAL(&g_lock);
        g_force_metadata_refresh = false;
        portEXIT_CRITICAL(&g_lock);
        // Metadata 缓冲只由 system loop 维护，避免 GAP HostTask 与 system loop 并发改写。
        g_metadata_source_initialized = false;
        g_metadata_chunk_index = 0U;
        g_metadata_chunk_count = 0U;
        g_metadata_send_pass = 0U;
        g_metadata_replay_due_tick = 0;
    }

    if (g_metadata_send_pass == 0U && g_metadata_chunk_count > 0U &&
        g_metadata_chunk_index >= g_metadata_chunk_count &&
        g_metadata_replay_due_tick != 0 && tick_due(now, g_metadata_replay_due_tick)) {
        g_metadata_send_pass = 1U;
        g_metadata_chunk_index = 0U;
        g_metadata_replay_due_tick = 0;
        ESP_LOGI(TAG, "BLE元数据可靠性补发：seq=%u chunks=%u",
            static_cast<unsigned>(g_metadata_sequence),
            static_cast<unsigned>(g_metadata_chunk_count));
    }

    const bool resync_due = resync_due_tick == 0 || tick_due(now, resync_due_tick);
    const bool poll_due = poll_due_tick == 0 || tick_due(now, poll_due_tick);
    if (force_status || resync_due || poll_due) {
        uint8_t packet[kStatusPacketSize] = {};
        uint32_t playback_revision = 0U;
        uint32_t seek_revision = 0U;
        build_status_packet(packet, &playback_revision, &seek_revision);
        const bool semantic_changed = status_semantic_changed(packet);
        const bool timeline_changed =
            playback_revision != g_last_status_playback_revision ||
            seek_revision != g_last_status_seek_revision;

        portENTER_CRITICAL(&g_lock);
        g_status_event_poll_due_tick = now + kStatusEventPollInterval;
        portEXIT_CRITICAL(&g_lock);

        // Stable Playing 时 position_ms 不再每 500ms 通过 BLE 推送；手机本地自走。
        // Track/Seek revision 即使跨过短暂 Seeking 状态，也会触发一次准确时间同步。
        if (force_status || resync_due || semantic_changed || timeline_changed) {
            const int rc = notify_phone_event(conn_handle, packet, sizeof(packet));
            if (rc == 0) {
                portENTER_CRITICAL(&g_lock);
                memcpy(g_last_status_packet, packet, sizeof(packet));
                g_last_status_playback_revision = playback_revision;
                g_last_status_seek_revision = seek_revision;
                g_force_status_notify = false;
                g_status_notify_due_tick = now + kStatusResyncInterval;
                portEXIT_CRITICAL(&g_lock);
            }
            return;
        }
    }

    (void)send_next_metadata_chunk(conn_handle);
}

static void reset_wifi_provision_assembly()
{
    g_wifi_provision_active = false;
    g_wifi_provision_transaction = 0U;
    g_wifi_provision_total = 0U;
    g_wifi_provision_next_offset = 0U;
    memset(g_wifi_provision_payload, 0, sizeof(g_wifi_provision_payload));
}

static int handle_wifi_provision_fragment(const uint8_t *payload, size_t payload_len)
{
    // Packet: 0x20, transaction, total_bytes, offset, <=16B payload.
    if (payload == nullptr || payload_len < 5U || payload_len > 20U) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    const uint8_t transaction = payload[1];
    const uint8_t total = payload[2];
    const uint8_t offset = payload[3];
    const size_t chunk_size = payload_len - 4U;
    if (total < 2U || total > kWifiProvisionMaxBytes ||
        offset >= total || static_cast<size_t>(offset) + chunk_size > total) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    if (offset == 0U) {
        reset_wifi_provision_assembly();
        g_wifi_provision_active = true;
        g_wifi_provision_transaction = transaction;
        g_wifi_provision_total = total;
    } else if (!g_wifi_provision_active ||
        transaction != g_wifi_provision_transaction ||
        total != g_wifi_provision_total ||
        offset != g_wifi_provision_next_offset) {
        ESP_LOGW(TAG, "BLE Wi-Fi配网分片乱序：tx=%u total=%u offset=%u expected=%u",
            static_cast<unsigned>(transaction),
            static_cast<unsigned>(total),
            static_cast<unsigned>(offset),
            static_cast<unsigned>(g_wifi_provision_next_offset));
        reset_wifi_provision_assembly();
        return BLE_ATT_ERR_UNLIKELY;
    }

    memcpy(&g_wifi_provision_payload[offset], &payload[4], chunk_size);
    g_wifi_provision_next_offset = static_cast<uint8_t>(offset + chunk_size);
    if (g_wifi_provision_next_offset < g_wifi_provision_total) return 0;

    size_t separator = 0U;
    while (separator < g_wifi_provision_total && g_wifi_provision_payload[separator] != 0U) {
        ++separator;
    }
    if (separator == 0U || separator > 32U || separator >= g_wifi_provision_total) {
        reset_wifi_provision_assembly();
        return BLE_ATT_ERR_UNLIKELY;
    }

    const size_t password_len = static_cast<size_t>(g_wifi_provision_total) - separator - 1U;
    if (password_len > 63U) {
        reset_wifi_provision_assembly();
        return BLE_ATT_ERR_UNLIKELY;
    }

    char ssid[33] = {};
    char password[64] = {};
    memcpy(ssid, g_wifi_provision_payload, separator);
    if (password_len > 0U) {
        memcpy(password, &g_wifi_provision_payload[separator + 1U], password_len);
    }

    const esp_err_t ret = wifi_service_submit_credentials(ssid, password);
    reset_wifi_provision_assembly();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "BLE Wi-Fi配网提交失败：ssid=%s ret=%s", ssid, esp_err_to_name(ret));
        return BLE_ATT_ERR_UNLIKELY;
    }

    ESP_LOGI(TAG, "BLE Wi-Fi配网接收完成：ssid=%s password=%uB；即将关闭BLE并连接Wi-Fi",
        ssid,
        static_cast<unsigned>(password_len));
    return 0;
}

static int handle_rtc_sync_command(const uint8_t *payload, size_t payload_len)
{
    if (payload_len != kRtcSyncCommandBytes) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;

    const uint16_t year = static_cast<uint16_t>(
        payload[1] | (static_cast<uint16_t>(payload[2]) << 8U));
    if (year < 2000U || year > 2099U ||
        payload[3] < 1U || payload[3] > 12U ||
        payload[4] < 1U || payload[4] > 31U || payload[5] > 23U ||
        payload[6] > 59U || payload[7] > 59U) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    Pcf85063DateTime request = {};
    request.year = year;
    request.month = payload[3];
    request.day = payload[4];
    request.hour = payload[5];
    request.minute = payload[6];
    request.second = payload[7];

    bool queued = false;
    portENTER_CRITICAL(&g_lock);
    if (!g_rtc_sync_request_pending) {
        g_rtc_sync_request = request;
        g_rtc_sync_request_pending = true;
        queued = true;
    }
    portEXIT_CRITICAL(&g_lock);
    return queued ? 0 : BLE_ATT_ERR_UNLIKELY;
}

static void update_rtc_sync_request()
{
    Pcf85063DateTime request = {};
    portENTER_CRITICAL(&g_lock);
    const bool pending = g_rtc_sync_request_pending;
    if (pending) {
        request = g_rtc_sync_request;
        g_rtc_sync_request_pending = false;
    }
    portEXIT_CRITICAL(&g_lock);
    if (!pending) return;

    // GATT回调只排队；PCF85063的I2C访问固定在system-loop上下文执行。
    request.weekday = clock_service_weekday_for_date(request.year, request.month, request.day);
    const esp_err_t ret = clock_service_set_datetime(&request);

    uint8_t packet[kRtcSyncEventBytes] = {};
    packet[0] = kRtcSyncEvent;
    packet[1] = kPhoneEventProtocolVersion;
    packet[2] = ret == ESP_OK ? 0U : 1U;
    write_u16_le(&packet[3], request.year);
    packet[5] = request.month;
    packet[6] = request.day;
    packet[7] = request.hour;
    packet[8] = request.minute;
    packet[9] = request.second;
    packet[10] = request.weekday;
    portENTER_CRITICAL(&g_lock);
    memcpy(g_rtc_sync_notify_packet, packet, sizeof(packet));
    g_rtc_sync_notify_pending = true;
    portEXIT_CRITICAL(&g_lock);

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "BLE RTC对时成功：%04u-%02u-%02u %02u:%02u:%02u weekday=%u",
            request.year, request.month, request.day, request.hour, request.minute,
            request.second, request.weekday);
    } else {
        ESP_LOGE(TAG, "BLE RTC对时失败：%04u-%02u-%02u %02u:%02u:%02u ret=%s",
            request.year, request.month, request.day, request.hour, request.minute,
            request.second, esp_err_to_name(ret));
    }
}

static int execute_control_write(
    uint16_t conn_handle,
    const uint8_t *payload,
    size_t payload_len)
{
    if (payload == nullptr || payload_len < 1U) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    const uint8_t command = payload[0];
    // Reject old app cover transfers immediately, without allocating PSRAM,
    // writing an album-image buffer, or competing with the native OBEX path.
    if (command >= 0x40U && command <= 0x42U)
        return BLE_ATT_ERR_UNLIKELY;
    if (payload_len > kRemoteCommandMaxPacketBytes)
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (command == 0x31U) return handle_library_fragment(payload, payload_len);
    if (command == kWifiProvisionCommand) {
        return handle_wifi_provision_fragment(payload, payload_len);
    }
    if (command == kRtcSyncCommand) {
        return handle_rtc_sync_command(payload, payload_len);
    }

    if (command == 0x18U) {
        if (payload_len != 17U) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        const bool seek_ok = music_remote_ui_available() && remote_music_seek_execute(payload, payload_len);
        ESP_LOGI(TAG, "BLE本地音乐SEEK：result=%s", seek_ok ? "OK" : "REJECTED");
        return seek_ok ? 0 : BLE_ATT_ERR_UNLIKELY;
    }

    if (payload_len != 1U && payload_len != 2U) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    const bool absolute_volume = command == 0x06U;
    if (absolute_volume) {
        if (payload_len != 2U) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        if (payload[1] > 100U) {
            ESP_LOGW(TAG, "BLE手机控制音量越界：%u%%", static_cast<unsigned>(payload[1]));
            return BLE_ATT_ERR_UNLIKELY;
        }
    } else if (command == 0x10U || command == 0x11U) {
        if (payload_len != 2U || payload[1] > 3U) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    } else if (command == 0x16U || command == 0x17U) {
        if (payload_len != 2U || payload[1] > (command == 0x16U ? 1U : 2U)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    } else if (command == 0x19U) {
        if (payload_len != 2U) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        switch (payload[1]) {
            case 0U: case 30U: case 60U: case 90U: case 120U: break;
            default: return BLE_ATT_ERR_UNLIKELY;
        }
    } else if (command == 0x1AU) {
        // 屏幕亮度：5~100%，0 保留给熄屏由 screen_lock 独立控制。
        if (payload_len != 2U) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        if (payload[1] < 5U || payload[1] > 100U) return BLE_ATT_ERR_UNLIKELY;
    } else if (command == 0x1BU) {
        // 音频输出模式：0=普通耳机 1=线路输出 2=高阻耳机。
        if (payload_len != 2U || payload[1] >
            static_cast<uint8_t>(DeviceAudioOutputMode::MediumHeadphones)) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
    } else if (payload_len != 1U ||
        !((command >= 0x01U && command <= 0x05U) ||
          (command >= 0x12U && command <= 0x15U))) {
        ESP_LOGW(TAG, "BLE手机控制未知命令：0x%02X len=%u",
            static_cast<unsigned>(command),
            static_cast<unsigned>(payload_len));
        return BLE_ATT_ERR_UNLIKELY;
    }

    const bool ok = execute_control_command(command, payload[1]);
    if (!ok) {
        ESP_LOGW(TAG, "BLE手机控制执行失败：handle=%u command=0x%02X %s",
            static_cast<unsigned>(conn_handle),
            static_cast<unsigned>(command),
            control_command_name(command));
        return BLE_ATT_ERR_UNLIKELY;
    }

    if (absolute_volume) {
        ESP_LOGI(TAG, "BLE手机控制：handle=%u command=0x06 音量=%u%%",
            static_cast<unsigned>(conn_handle),
            static_cast<unsigned>(payload[1]));
    } else {
        const char *context = "MUSIC";
        if (command <= 0x03U) {
            if (visual_music_app_remote_control_active()) context = "NSF";
            else if (video_app_remote_control_active()) context = "VIDEO";
        }
        ESP_LOGI(TAG, "BLE手机控制：handle=%u command=0x%02X %s context=%s",
            static_cast<unsigned>(conn_handle),
            static_cast<unsigned>(command),
            control_command_name(command),
            context);
    }
    return 0;
}

static void init_control_gatt_defs()
{
    memset(g_control_attr_db, 0, sizeof(g_control_attr_db));

    // 0：128 位主服务声明
    g_control_attr_db[kIdxService].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    g_control_attr_db[kIdxService].att_desc.uuid_length = ESP_UUID_LEN_16;
    g_control_attr_db[kIdxService].att_desc.uuid_p =
        reinterpret_cast<uint8_t *>(&g_primary_service_uuid);
    g_control_attr_db[kIdxService].att_desc.perm = ESP_GATT_PERM_READ;
    g_control_attr_db[kIdxService].att_desc.max_length = ESP_UUID_LEN_128;
    g_control_attr_db[kIdxService].att_desc.length = ESP_UUID_LEN_128;
    g_control_attr_db[kIdxService].att_desc.value =
        const_cast<uint8_t *>(kControlServiceUuid);

    // 1：Command 特征声明（写 + 无响应写）
    g_control_attr_db[kIdxCommandDecl].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    g_control_attr_db[kIdxCommandDecl].att_desc.uuid_length = ESP_UUID_LEN_16;
    g_control_attr_db[kIdxCommandDecl].att_desc.uuid_p =
        reinterpret_cast<uint8_t *>(&g_char_declare_uuid);
    g_control_attr_db[kIdxCommandDecl].att_desc.perm = ESP_GATT_PERM_READ;
    g_control_attr_db[kIdxCommandDecl].att_desc.max_length = 1U;
    g_control_attr_db[kIdxCommandDecl].att_desc.length = 1U;
    g_control_attr_db[kIdxCommandDecl].att_desc.value = &g_char_prop_command;

    // 2：Command 特征值（需要加密；由应用解析并回包）
    g_control_attr_db[kIdxCommandValue].attr_control.auto_rsp = ESP_GATT_RSP_BY_APP;
    g_control_attr_db[kIdxCommandValue].att_desc.uuid_length = ESP_UUID_LEN_128;
    g_control_attr_db[kIdxCommandValue].att_desc.uuid_p =
        const_cast<uint8_t *>(kControlCommandUuid);
    g_control_attr_db[kIdxCommandValue].att_desc.perm = ESP_GATT_PERM_WRITE_ENCRYPTED;
    g_control_attr_db[kIdxCommandValue].att_desc.max_length = kRemoteCommandMaxPacketBytes;
    g_control_attr_db[kIdxCommandValue].att_desc.length = 0U;
    g_control_attr_db[kIdxCommandValue].att_desc.value = nullptr;

    // 3：Event 特征声明（读 + Notify）
    g_control_attr_db[kIdxEventDecl].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    g_control_attr_db[kIdxEventDecl].att_desc.uuid_length = ESP_UUID_LEN_16;
    g_control_attr_db[kIdxEventDecl].att_desc.uuid_p =
        reinterpret_cast<uint8_t *>(&g_char_declare_uuid);
    g_control_attr_db[kIdxEventDecl].att_desc.perm = ESP_GATT_PERM_READ;
    g_control_attr_db[kIdxEventDecl].att_desc.max_length = 1U;
    g_control_attr_db[kIdxEventDecl].att_desc.length = 1U;
    g_control_attr_db[kIdxEventDecl].att_desc.value = &g_char_prop_event;

    // 4：Event 特征值（需要加密；20B Status 包由应用回包）
    g_control_attr_db[kIdxEventValue].attr_control.auto_rsp = ESP_GATT_RSP_BY_APP;
    g_control_attr_db[kIdxEventValue].att_desc.uuid_length = ESP_UUID_LEN_128;
    g_control_attr_db[kIdxEventValue].att_desc.uuid_p =
        const_cast<uint8_t *>(kControlEventUuid);
    g_control_attr_db[kIdxEventValue].att_desc.perm = ESP_GATT_PERM_READ_ENCRYPTED;
    g_control_attr_db[kIdxEventValue].att_desc.max_length = kStatusPacketSize;
    g_control_attr_db[kIdxEventValue].att_desc.length = 0U;
    g_control_attr_db[kIdxEventValue].att_desc.value = nullptr;

    // 5：CCCD（0x2902），由协议栈自动处理写入
    g_control_attr_db[kIdxEventCccd].attr_control.auto_rsp = ESP_GATT_AUTO_RSP;
    g_control_attr_db[kIdxEventCccd].att_desc.uuid_length = ESP_UUID_LEN_16;
    g_control_attr_db[kIdxEventCccd].att_desc.uuid_p =
        reinterpret_cast<uint8_t *>(&g_cccd_uuid);
    g_control_attr_db[kIdxEventCccd].att_desc.perm =
        ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE;
    g_control_attr_db[kIdxEventCccd].att_desc.max_length = 2U;
    g_control_attr_db[kIdxEventCccd].att_desc.length = 2U;
    g_control_attr_db[kIdxEventCccd].att_desc.value = g_cccd_value;
}

static bool should_advertise()
{
    portENTER_CRITICAL(&g_lock);
    const bool allowed = g_desired_enabled &&
        !g_connected &&
        g_state != BleRemoteState::Stopping;
    portEXIT_CRITICAL(&g_lock);
    return allowed;
}


static int start_advertising();

static void retry_advertising_after_failure(const char *reason, int rc)
{
    portENTER_CRITICAL(&g_lock);
    if (g_desired_enabled && g_state != BleRemoteState::Stopping) {
        set_state_locked(BleRemoteState::RetryWait, ESP_FAIL);
        g_retry_due_tick = xTaskGetTickCount() + kRetryDelay;
    }
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGW(TAG, "BLE广播恢复失败：source=%s rc=%d；2秒后完整重试", reason, rc);
}

static void restart_advertising_or_retry(const char *reason)
{
    if (!should_advertise()) return;
    const int rc = start_advertising();
    if (rc != 0) retry_advertising_after_failure(reason, rc);
}


static void ble_gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    if (param == nullptr) return;

    switch (event) {
        case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
            if (param->adv_data_raw_cmpl.status != ESP_BT_STATUS_SUCCESS) {
                retry_advertising_after_failure(
                    "adv_data_raw", static_cast<int>(param->adv_data_raw_cmpl.status));
                return;
            }
            if (esp_ble_gap_start_advertising(&g_adv_params) != ESP_OK) {
                retry_advertising_after_failure("adv_start", -1);
            }
            return;

        case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
            if (param->adv_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
                retry_advertising_after_failure(
                    "adv_start_complete", static_cast<int>(param->adv_start_cmpl.status));
                return;
            }
            portENTER_CRITICAL(&g_lock);
            g_adv_starting = false;
            if (!g_connected && g_desired_enabled && g_state != BleRemoteState::Stopping) {
                // 只有协议栈确认广播已启动才算 Advertising，避免失败后永不重试。
                set_state_locked(BleRemoteState::Advertising);
                g_retry_due_tick = 0;
            }
            portEXIT_CRITICAL(&g_lock);
            set_startup_stage(10U, "ble_advertising_confirmed");
            ESP_LOGI(TAG, "BLE广播已启动：name=%s interval≈500ms", kDeviceName);
            return;

        case ESP_GAP_BLE_SEC_REQ_EVT:
            if (esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true) != ESP_OK) {
                ESP_LOGW(TAG, "BLE安全请求应答失败");
            }
            return;

        case ESP_GAP_BLE_AUTH_CMPL_EVT:
            memcpy(g_peer_bda, param->ble_security.auth_cmpl.bd_addr, sizeof(esp_bd_addr_t));
            if (param->ble_security.auth_cmpl.success) {
                portENTER_CRITICAL(&g_lock);
                g_encrypted = true;
                g_bond_retry_done = false;
                portEXIT_CRITICAL(&g_lock);
                ESP_LOGI(TAG, "BLE认证成功：key_present=%u",
                    static_cast<unsigned>(param->ble_security.auth_cmpl.key_present ? 1U : 0U));
            } else {
                ESP_LOGW(TAG, "BLE认证失败：reason=0x%02X",
                    static_cast<unsigned>(param->ble_security.auth_cmpl.fail_reason));
                // 手机删除配对后仍保留本机旧 Bond 时会认证失败：删除旧 Bond 并重试一次。
                bool retry = false;
                portENTER_CRITICAL(&g_lock);
                if (!g_bond_retry_done) {
                    g_bond_retry_done = true;
                    retry = true;
                }
                portEXIT_CRITICAL(&g_lock);
                if (retry) {
                    esp_ble_remove_bond_device(param->ble_security.auth_cmpl.bd_addr);
                    esp_ble_set_encryption(param->ble_security.auth_cmpl.bd_addr,
                                           ESP_BLE_SEC_ENCRYPT_NO_MITM);
                    ESP_LOGI(TAG, "BLE重新配对：已删除旧Bond并触发一次重新加密");
                }
            }
            return;

        case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
            return;

        default:
            return;
    }
}

static void build_adv_raw()
{
    // 30 字节传统广播：Flags(3) + 完整设备名(9) + 完整 128 位服务 UUID(18)。
    // 已接近 31B 上限，后续新增字段必须移到 scan response。
    size_t index = 0U;
    g_adv_raw[index++] = 0x02U;
    g_adv_raw[index++] = 0x01U;
    g_adv_raw[index++] = 0x06U; // LE General Discoverable + BR/EDR Not Supported
    const size_t name_len = strlen(kDeviceName);
    g_adv_raw[index++] = static_cast<uint8_t>(name_len + 1U);
    g_adv_raw[index++] = 0x09U; // Complete Local Name
    memcpy(&g_adv_raw[index], kDeviceName, name_len);
    index += name_len;
    g_adv_raw[index++] = 0x11U; // 1(type) + 16(UUID)
    g_adv_raw[index++] = 0x07U; // Complete 128-bit Service UUIDs
    memcpy(&g_adv_raw[index], kControlServiceUuid, ESP_UUID_LEN_128);
}

static int start_advertising()
{
    if (!should_advertise()) return 0;
    if (g_gatts_if == ESP_GATT_IF_NONE || !g_service_started) return -1;

    g_adv_params.adv_int_min = 0x0320U; // 800 * 0.625ms = 500ms
    g_adv_params.adv_int_max = 0x0330U; // 816 * 0.625ms = 510ms
    g_adv_params.adv_type = ADV_TYPE_IND;
    g_adv_params.own_addr_type = BLE_ADDR_TYPE_PUBLIC;
    g_adv_params.channel_map = ADV_CHNL_ALL;
    g_adv_params.adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY;

    portENTER_CRITICAL(&g_lock);
    g_adv_starting = true;
    portEXIT_CRITICAL(&g_lock);

    build_adv_raw();
    const esp_err_t err = esp_ble_gap_config_adv_data_raw(
        g_adv_raw, static_cast<uint8_t>(kAdvRawSize));
    if (err != ESP_OK) {
        portENTER_CRITICAL(&g_lock);
        g_adv_starting = false;
        portEXIT_CRITICAL(&g_lock);
        return static_cast<int>(err);
    }
    return 0;
}


#if FAKEPOD_BLE_HID_HOST_ENABLED

static bool contains_ascii_case_insensitive(const char *text, const char *needle)
{
    if (text == nullptr || needle == nullptr || needle[0] == '\0') return false;
    const size_t needle_length = strlen(needle);
    for (const char *p = text; *p != '\0'; ++p) {
        size_t i = 0U;
        while (i < needle_length && p[i] != '\0' &&
               tolower(static_cast<unsigned char>(p[i])) ==
                   tolower(static_cast<unsigned char>(needle[i]))) {
            ++i;
        }
        if (i == needle_length) return true;
    }
    return false;
}

static bool parse_controller_candidate(
    const struct ble_gap_disc_desc *disc,
    ControllerCandidate *out_candidate)
{
    if (disc == nullptr || out_candidate == nullptr) return false;

    struct ble_hs_adv_fields fields = {};
    // 广播包末尾常有零长度填充（0x00），NimBLE 解析到填充会返回错误，
    // 但错误之前的字段已经解析完成并写入 fields，因此这里忽略返回值。
    (void)ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data);

    bool has_hid_service = false;
    for (uint8_t i = 0U; i < fields.num_uuids16; ++i) {
        if (ble_uuid_u16(&fields.uuids16[i].u) == kHidServiceUuid16) {
            has_hid_service = true;
            break;
        }
    }

    ControllerCandidate candidate = {};
    memcpy(candidate.address, disc->addr.val, sizeof(candidate.address));
    candidate.address_type = disc->addr.type;
    candidate.rssi = disc->rssi;
    candidate.appearance = fields.appearance_is_present ? fields.appearance : 0U;

    if (fields.name != nullptr && fields.name_len > 0U) {
        size_t copy_length = fields.name_len;
        if (copy_length >= sizeof(candidate.name)) copy_length = sizeof(candidate.name) - 1U;
        memcpy(candidate.name, fields.name, copy_length);
        candidate.name[copy_length] = '\0';
    }

    // Prefer the standard Gamepad/Joystick appearance. Some controllers omit
    // appearance, so accept common controller names when HID service 0x1812 exists.
    // 很多手柄（Xbox / Switch Pro / 8BitDo）广播里根本不含 0x1812，只按 UUID 过滤会全部漏掉，
    // 因此 HID 服务、手柄外观、名称关键字三者满足其一即视为候选。
    bool gamepad_like = candidate.appearance == kGamepadAppearance ||
        candidate.appearance == kJoystickAppearance;
    if (!gamepad_like) {
        static const char *const kNameHints[] = {
            "gamepad", "game pad", "controller", "joystick", "wireless controller",
            "8bitdo", "gamesir", "ipega", "dualshock", "dualsense", "xbox", "pro controller"
        };
        for (const char *hint : kNameHints) {
            if (contains_ascii_case_insensitive(candidate.name, hint)) {
                gamepad_like = true;
                break;
            }
        }
    }
    if (!gamepad_like && !has_hid_service) return false;

    if (candidate.name[0] == '\0') {
        snprintf(candidate.name, sizeof(candidate.name), "%s", "BLE HID Gamepad");
    }
    *out_candidate = candidate;
    return true;
}

static void log_controller_adv_report(const struct ble_gap_disc_desc *disc)
{
    if (disc == nullptr) return;

    struct ble_hs_adv_fields fields = {};
    // 同上：零长度填充会让解析提前返回错误，但已解析字段仍然有效。
    (void)ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data);

    char name[32] = {};
    uint16_t uuid16 = 0U;
    unsigned appearance = 0U;
    bool has_mfg = false;
    if (fields.name != nullptr && fields.name_len > 0U) {
        size_t copy_length = fields.name_len < sizeof(name) - 1U ? fields.name_len : sizeof(name) - 1U;
        memcpy(name, fields.name, copy_length);
        name[copy_length] = '\0';
    }
    if (fields.num_uuids16 > 0U) uuid16 = ble_uuid_u16(&fields.uuids16[0].u);
    if (fields.appearance_is_present) appearance = fields.appearance;
    has_mfg = fields.mfg_data != nullptr;

    const uint8_t *addr = disc->addr.val;
    char raw[3 * 31 + 1] = {};
    const uint8_t raw_length = disc->length_data < 31U ? disc->length_data : 31U;
    for (uint8_t i = 0U; i < raw_length; ++i) {
        snprintf(raw + i * 3U, 4U, "%02x ", disc->data[i]);
    }
    ESP_LOGI(TAG,
        "扫描广播：%02x:%02x:%02x:%02x:%02x:%02x type=%d rssi=%d name=\"%s\" app=0x%04x uuid16=0x%04x mfg=%s raw=%s",
        addr[5], addr[4], addr[3], addr[2], addr[1], addr[0],
        static_cast<int>(disc->event_type),
        static_cast<int>(disc->rssi),
        name,
        appearance,
        static_cast<unsigned>(uuid16),
        has_mfg ? "yes" : "no",
        raw);
}

static int controller_gap_event_cb(struct ble_gap_event *event, void *)
{
    if (event == nullptr) return 0;

    switch (event->type) {
        case BLE_GAP_EVENT_DISC: {
            // 诊断：统计每轮收到的广播条数，并打印前若干条明细，
            // 用来区分“根本没收到广播”和“收到了但被过滤条件丢掉”。
            bool log_this_report = false;
            portENTER_CRITICAL(&g_lock);
            ++g_controller_scan_report_count;
            if (g_controller_scan_log_budget > 0U) {
                --g_controller_scan_log_budget;
                log_this_report = true;
            }
            portEXIT_CRITICAL(&g_lock);
            if (log_this_report) log_controller_adv_report(&event->disc);

            ControllerCandidate candidate = {};
            if (!parse_controller_candidate(&event->disc, &candidate)) return 0;

            bool accepted = false;
            portENTER_CRITICAL(&g_lock);
            if (g_desired_enabled &&
                g_mode == DeviceBluetoothMode::Controller &&
                g_active_mode == DeviceBluetoothMode::Controller &&
                !g_controller_candidate_ready &&
                !g_controller_connect_task_running &&
                g_state != BleRemoteState::Stopping) {
                g_controller_candidate = candidate;
                g_controller_candidate_ready = true;
                g_controller_scan_due_tick = 0;
                set_state_locked(BleRemoteState::ControllerConnecting);
                accepted = true;
            }
            portEXIT_CRITICAL(&g_lock);

            if (accepted) {
                ESP_LOGI(TAG,
                    "发现BLE手柄候选：name=%s appearance=0x%04x RSSI=%d addr_type=%u",
                    candidate.name,
                    static_cast<unsigned>(candidate.appearance),
                    static_cast<int>(candidate.rssi),
                    static_cast<unsigned>(candidate.address_type));
                // 不在 GAP 回调内直接取消扫描：改为置标志，由 update 在回调外调用
                // ble_gap_disc_cancel()，避免回调内重入导致 DISC_COMPLETE 丢失。
                portENTER_CRITICAL(&g_lock);
                g_controller_stop_scan_requested = true;
                portEXIT_CRITICAL(&g_lock);
            }
            return 0;
        }

        case BLE_GAP_EVENT_DISC_COMPLETE: {
            portENTER_CRITICAL(&g_lock);
            g_controller_scan_active = false;
            const uint16_t report_count = g_controller_scan_report_count;
            if (g_desired_enabled &&
                g_mode == DeviceBluetoothMode::Controller &&
                g_state != BleRemoteState::Stopping &&
                !g_controller_connect_task_running) {
                // A matching candidate is consumed by the runtime pump after scan cancellation completes.
                set_state_locked(BleRemoteState::Scanning);
                g_controller_scan_due_tick = g_controller_candidate_ready
                    ? 0 : xTaskGetTickCount() + kControllerScanRetryDelay;
            }
            portEXIT_CRITICAL(&g_lock);
            ESP_LOGI(TAG, "BLE手柄扫描轮次结束：reason=%d 收到广播=%u",
                event->disc_complete.reason, static_cast<unsigned>(report_count));
            return 0;
        }

        default:
            return 0;
    }
}

static int start_controller_scan()
{
    if (!desired_enabled() || g_active_mode != DeviceBluetoothMode::Controller) {
        return 0;
    }

    struct ble_gap_disc_params params = {};
    params.filter_duplicates = 1;
    params.passive = 0;
    params.itvl = 0x50;
    params.window = 0x30;
    params.filter_policy = 0;
    params.limited = 0;

    portENTER_CRITICAL(&g_lock);
    if (g_controller_scan_active || g_controller_connect_task_running ||
        g_controller_candidate_ready || g_state == BleRemoteState::Stopping) {
        portEXIT_CRITICAL(&g_lock);
        return 0;
    }
    g_controller_scan_active = true;
    g_controller_stop_scan_requested = false;
    g_controller_scan_due_tick = 0;
    g_controller_scan_report_count = 0;
    g_controller_scan_log_budget = 10;
    set_state_locked(BleRemoteState::Scanning);
    portEXIT_CRITICAL(&g_lock);

    const int rc = ble_gap_disc(
        g_own_addr_type,
        kControllerScanDurationMs,
        &params,
        controller_gap_event_cb,
        nullptr);
    if (rc != 0) {
        portENTER_CRITICAL(&g_lock);
        g_controller_scan_active = false;
        if (g_desired_enabled && g_mode == DeviceBluetoothMode::Controller) {
            set_state_locked(BleRemoteState::RetryWait, ESP_FAIL);
            g_retry_due_tick = xTaskGetTickCount() + kRetryDelay;
        }
        portEXIT_CRITICAL(&g_lock);
        ESP_LOGW(TAG, "BLE手柄扫描启动失败：rc=%d", rc);
        return rc;
    }

    ESP_LOGI(TAG, "BLE手柄扫描已启动：窗口=%ums，过滤HID Gamepad/Joystick",
        static_cast<unsigned>(kControllerScanDurationMs));
    return 0;
}

// esp_hidh 的 NimBLE 实现不会主动发起配对，而多数 HID 手柄要求 Report Map 等属性
// 必须加密访问（否则读操作返回 0x05 Insufficient Authentication，设备发现直接中止）。
// 这里在连接建立后立刻主动发起配对，争取在 esp_hidh 读取属性之前完成加密。
static bool controller_find_peer_conn(const ControllerCandidate &candidate,
    struct ble_gap_conn_desc *out_desc)
{
    ble_addr_t peer = {};
    memcpy(peer.val, candidate.address, sizeof(peer.val));
    peer.type = candidate.address_type;
    if (ble_gap_conn_find_by_addr(&peer, out_desc) == 0) return true;

    // 兜底：按连接句柄扫描，避免地址类型/隐私地址导致按地址查表失败。
    for (uint16_t handle = 0; handle < 4; ++handle) {
        struct ble_gap_conn_desc desc = {};
        if (ble_gap_conn_find(handle, &desc) != 0) continue;
        if (memcmp(desc.peer_ota_addr.val, candidate.address, sizeof(peer.val)) != 0 &&
            memcmp(desc.peer_id_addr.val, candidate.address, sizeof(peer.val)) != 0) {
            continue;
        }
        *out_desc = desc;
        return true;
    }
    return false;
}

static void controller_security_task(void *arg)
{
    const ControllerCandidate candidate = *static_cast<ControllerCandidate *>(arg);
    free(arg);

    ESP_LOGI(TAG, "BLE手柄配对监视启动：等待链路建立");

    for (int i = 0; i < 1200; ++i) {
        struct ble_gap_conn_desc desc = {};
        if (controller_find_peer_conn(candidate, &desc)) {
            const int rc = ble_gap_security_initiate(desc.conn_handle);
            ESP_LOGI(TAG, "BLE手柄配对发起：handle=%u rc=%d",
                static_cast<unsigned>(desc.conn_handle), rc);
            vTaskDelete(nullptr);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    ESP_LOGW(TAG, "BLE手柄配对监视超时：未找到已建立的连接");
    vTaskDelete(nullptr);
}

static void controller_connect_task(void *)
{
    ControllerCandidate candidate = {};
    portENTER_CRITICAL(&g_lock);
    candidate = g_controller_candidate;
    portEXIT_CRITICAL(&g_lock);

    ESP_LOGI(TAG, "连接BLE手柄：name=%s RSSI=%d",
        candidate.name, static_cast<int>(candidate.rssi));

    auto *pair_arg = static_cast<ControllerCandidate *>(malloc(sizeof(ControllerCandidate)));
    if (pair_arg != nullptr) {
        *pair_arg = candidate;
        if (xTaskCreatePinnedToCore(
                controller_security_task,
                "ble_hid_pair",
                3072,
                pair_arg,
                kControllerConnectTaskPriority,
                nullptr,
                kControllerConnectTaskCore) != pdPASS) {
            free(pair_arg);
            ESP_LOGW(TAG, "BLE手柄配对监视任务创建失败");
        }
    } else {
        ESP_LOGW(TAG, "BLE手柄配对监视内存不足");
    }

    esp_hidh_dev_t *dev = esp_hidh_dev_open(
        candidate.address,
        ESP_HID_TRANSPORT_BLE,
        candidate.address_type);

    const bool dev_exists = dev != nullptr && esp_hidh_dev_exists(dev);
    portENTER_CRITICAL(&g_lock);
    g_controller_connect_task_running = false;
    if (dev_exists && g_controller_dev == nullptr) {
        // OPEN_EVENT normally stores this first; this is a race-safe fallback.
        g_controller_dev = dev;
    }
    if (!dev_exists &&
        g_desired_enabled &&
        g_mode == DeviceBluetoothMode::Controller &&
        g_state != BleRemoteState::Stopping) {
        g_connected = false;
        set_state_locked(BleRemoteState::Scanning);
        g_controller_scan_due_tick = xTaskGetTickCount() + kControllerScanRetryDelay;
    }
    portEXIT_CRITICAL(&g_lock);

    if (!dev_exists) {
        ESP_LOGW(TAG, "BLE手柄连接失败：稍后重新扫描");
    }
    vTaskDelete(nullptr);
}

static bool start_controller_connect_task()
{
    portENTER_CRITICAL(&g_lock);
    if (!g_controller_candidate_ready ||
        g_controller_scan_active ||
        g_controller_connect_task_running ||
        !g_desired_enabled ||
        g_mode != DeviceBluetoothMode::Controller ||
        g_state == BleRemoteState::Stopping) {
        portEXIT_CRITICAL(&g_lock);
        return false;
    }
    g_controller_candidate_ready = false;
    g_controller_stop_scan_requested = false;
    g_controller_connect_task_running = true;
    set_state_locked(BleRemoteState::ControllerConnecting);
    portEXIT_CRITICAL(&g_lock);

    const BaseType_t created = xTaskCreatePinnedToCore(
        controller_connect_task,
        "ble_hid_open",
        kControllerConnectTaskStackBytes,
        nullptr,
        kControllerConnectTaskPriority,
        nullptr,
        kControllerConnectTaskCore);
    if (created == pdPASS) return true;

    portENTER_CRITICAL(&g_lock);
    g_controller_connect_task_running = false;
    if (g_desired_enabled && g_mode == DeviceBluetoothMode::Controller) {
        set_state_locked(BleRemoteState::Scanning, ESP_ERR_NO_MEM);
        g_controller_scan_due_tick = xTaskGetTickCount() + kControllerScanRetryDelay;
    }
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGW(TAG, "BLE手柄连接任务创建失败：NO_MEM");
    return false;
}

// 手柄面板按键映射：复用手机遥控命令分发，仅在按下沿触发，避免按住重复执行。
// report id=4 布局：B4=十字键(0上/2右/4下/6左/0xFF松开)，B5=ABXY/L1/R1，B6=扳机/Start/Select。
static void controller_handle_gamepad_report(const uint8_t *data, uint16_t length)
{
    if (data == nullptr || length < 7U) return;

    static uint8_t prev_hat = 0xFFU;
    static uint8_t prev_buttons_lo = 0U;
    static uint8_t prev_buttons_hi = 0U;

    const uint8_t hat = data[4];
    const uint8_t buttons_lo = data[5];
    const uint8_t buttons_hi = data[6];

    const auto pressed = [](uint8_t now, uint8_t before, uint8_t mask) {
        return (now & mask) != 0U && (before & mask) == 0U;
    };

    if (pressed(buttons_lo, prev_buttons_lo, 0x01U)) (void)execute_control_command(0x01U);  // A：播放/暂停
    if (pressed(buttons_lo, prev_buttons_lo, 0x08U)) (void)execute_control_command(0x03U);  // X：上一个
    if (pressed(buttons_lo, prev_buttons_lo, 0x10U)) (void)execute_control_command(0x02U);  // Y：下一个
    if (pressed(buttons_lo, prev_buttons_lo, 0x40U)) (void)execute_control_command(0x05U);  // L1：音量-
    if (pressed(buttons_lo, prev_buttons_lo, 0x80U)) (void)execute_control_command(0x04U);  // R1：音量+
    if (pressed(buttons_hi, prev_buttons_hi, 0x08U)) (void)execute_control_command(0x01U);  // Start：播放/暂停

    if (hat != prev_hat && hat <= 7U) {
        switch (hat) {
            case 0U: (void)execute_control_command(0x04U); break;                   // 上：音量+
            case 4U: (void)execute_control_command(0x05U); break;                   // 下：音量-
            case 2U: (void)video_app_remote_seek_relative(10000); break;            // 右：快进10秒
            case 6U: (void)video_app_remote_seek_relative(-10000); break;           // 左：后退10秒
            default: break;
        }
    }

    prev_hat = hat;
    prev_buttons_lo = buttons_lo;
    prev_buttons_hi = buttons_hi;
}

static void gamepad_hidh_event_cb(
    void *,
    esp_event_base_t,
    int32_t event_id,
    void *event_data)
{
    if (event_data == nullptr) return;
    const esp_hidh_event_t event = static_cast<esp_hidh_event_t>(event_id);
    esp_hidh_event_data_t *param = static_cast<esp_hidh_event_data_t *>(event_data);

    switch (event) {
        case ESP_HIDH_OPEN_EVENT: {
            esp_hidh_dev_t *dev = param->open.dev;
            if (param->open.status != ESP_OK || dev == nullptr) {
                portENTER_CRITICAL(&g_lock);
                g_controller_connect_task_running = false;
                if (g_desired_enabled &&
                    g_mode == DeviceBluetoothMode::Controller &&
                    g_state != BleRemoteState::Stopping) {
                    set_state_locked(BleRemoteState::Scanning);
                    g_controller_scan_due_tick = xTaskGetTickCount() + kControllerScanRetryDelay;
                }
                portEXIT_CRITICAL(&g_lock);
                ESP_LOGW(TAG, "BLE HID手柄打开失败：%s", esp_err_to_name(param->open.status));
                break;
            }

            const char *name = esp_hidh_dev_name_get(dev);
            const uint16_t vendor_id = esp_hidh_dev_vendor_id_get(dev);
            const uint16_t product_id = esp_hidh_dev_product_id_get(dev);
            const uint8_t usage = static_cast<uint8_t>(esp_hidh_dev_usage_get(dev));
            size_t map_count = 0U;
            esp_hid_raw_report_map_t *maps = nullptr;
            (void)esp_hidh_dev_report_maps_get(dev, &map_count, &maps);
            const uint8_t *map_data = nullptr;
            size_t map_length = 0U;
            if (maps != nullptr && map_count > 0U) {
                map_data = maps[0].data;
                map_length = maps[0].len;
            }

            portENTER_CRITICAL(&g_lock);
            g_controller_dev = dev;
            g_controller_connect_task_running = false;
            g_connected = true;
            set_state_locked(BleRemoteState::ControllerConnected);
            portEXIT_CRITICAL(&g_lock);

            gamepad_input_service_set_connected(
                name, vendor_id, product_id, usage, map_data, map_length);
            ESP_LOGI(TAG,
                "BLE手柄已连接：name=%s VID=0x%04x PID=0x%04x usage=%u maps=%u map0=%uB",
                name != nullptr ? name : "Unknown",
                static_cast<unsigned>(vendor_id),
                static_cast<unsigned>(product_id),
                static_cast<unsigned>(usage),
                static_cast<unsigned>(map_count),
                static_cast<unsigned>(map_length));
            break;
        }

        case ESP_HIDH_BATTERY_EVENT:
            gamepad_input_service_set_battery(param->battery.level);
            ESP_LOGI(TAG, "BLE手柄电量：%u%%",
                static_cast<unsigned>(param->battery.level));
            break;

        case ESP_HIDH_INPUT_EVENT: {
            // 多媒体键（Consumer Control，report id=3）：直接复用手机遥控的命令分发。
            if (param->input.report_id == 3 && param->input.length >= 2) {
                const uint16_t usage = static_cast<uint16_t>(param->input.data[0]) |
                    (static_cast<uint16_t>(param->input.data[1]) << 8);
                switch (usage) {
                    case 0x00CDU: (void)execute_control_command(0x01U); break;  // 播放/暂停
                    case 0x00B5U: (void)execute_control_command(0x02U); break;  // 下一曲
                    case 0x00B6U: (void)execute_control_command(0x03U); break;  // 上一曲
                    case 0x00E9U: (void)execute_control_command(0x04U); break;  // 音量+
                    case 0x00EAU: (void)execute_control_command(0x05U); break;  // 音量-
                    default: break;
                }
            }

            if (param->input.report_id == 4) {
                controller_handle_gamepad_report(param->input.data, param->input.length);
            }

            gamepad_input_service_submit_report(
                static_cast<uint8_t>(param->input.usage),
                param->input.report_id,
                param->input.map_index,
                param->input.data,
                param->input.length);

            // 诊断：仅在报文变化且距上次打印超过 120ms 时输出，避免摇杆数据刷屏。
            static uint8_t last_report[64] = {};
            static uint8_t last_report_len = 0;
            static uint8_t last_report_id = 0;
            static TickType_t last_log_tick = 0;
            const uint8_t length = param->input.length < sizeof(last_report)
                ? static_cast<uint8_t>(param->input.length)
                : static_cast<uint8_t>(sizeof(last_report));
            const TickType_t now = xTaskGetTickCount();
            const bool changed = last_report_len != static_cast<uint8_t>(param->input.length) ||
                                 last_report_id != param->input.report_id ||
                                 memcmp(last_report, param->input.data, length) != 0;
            if (changed && (last_log_tick == 0 || (now - last_log_tick) >= pdMS_TO_TICKS(120))) {
                last_report_len = static_cast<uint8_t>(param->input.length);
                last_report_id = param->input.report_id;
                memcpy(last_report, param->input.data, length);
                last_log_tick = now;
                char hex[3 * 64 + 1] = {};
                for (uint8_t i = 0; i < length; ++i) {
                    snprintf(hex + i * 3U, 4U, "%02x ", param->input.data[i]);
                }
                ESP_LOGI(TAG, "手柄报文：id=%u usage=%u len=%u %s",
                    static_cast<unsigned>(param->input.report_id),
                    static_cast<unsigned>(param->input.usage),
                    static_cast<unsigned>(length),
                    hex);
            }
            break;
        }

        case ESP_HIDH_CLOSE_EVENT: {
            portENTER_CRITICAL(&g_lock);
            if (g_controller_dev == param->close.dev) {
                g_controller_dev = nullptr;
            }
            g_controller_connect_task_running = false;
            g_connected = false;
            if (g_desired_enabled &&
                g_mode == DeviceBluetoothMode::Controller &&
                g_state != BleRemoteState::Stopping) {
                set_state_locked(BleRemoteState::Scanning);
                g_controller_scan_due_tick = xTaskGetTickCount() + kControllerScanRetryDelay;
            }
            portEXIT_CRITICAL(&g_lock);
            gamepad_input_service_set_disconnected();
            ESP_LOGI(TAG, "BLE手柄已断开：reason=%d", param->close.reason);
            break;
        }

        default:
            break;
    }
}

static esp_err_t init_controller_hid_host()
{
    esp_hidh_config_t config = {};
    config.callback = gamepad_hidh_event_cb;
    config.event_stack_size = 4096U;
    config.callback_arg = nullptr;

    const esp_err_t ret = esp_hidh_init(&config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ESP-IDF HID Host初始化失败：%s", esp_err_to_name(ret));
        return ret;
    }
    g_hidh_initialized = true;

    // esp_hidh_init() installs its own no-op NimBLE sync/reset callbacks.
    // Restore FakePod's callbacks afterwards so phone advertising or controller
    // scanning is started by the same host lifecycle callback.
    ble_hs_cfg.reset_cb = host_reset_cb;
    ble_hs_cfg.sync_cb = host_sync_cb;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ESP_LOGI(TAG, "ESP-IDF NimBLE HID Host已初始化");
    return ESP_OK;
}
#endif  // FAKEPOD_BLE_HID_HOST_ENABLED

static void ble_gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if,
                                    esp_ble_gatts_cb_param_t *param)
{
    switch (event) {
        case ESP_GATTS_REG_EVT:
            if (param->reg.status != ESP_GATT_OK) {
                ESP_LOGE(TAG, "GATT应用注册失败：status=%d", static_cast<int>(param->reg.status));
                retry_advertising_after_failure("gatts_reg", static_cast<int>(param->reg.status));
                return;
            }
            g_gatts_if = gatts_if;
            g_app_registered = true;
            set_startup_stage(7U, "gatts_registered_creating_attributes");
            if (esp_ble_gatts_create_attr_tab(g_control_attr_db, gatts_if,
                                             kControlAttrCount, 0) != ESP_OK) {
                retry_advertising_after_failure("create_attr_tab", -1);
            }
            return;

        case ESP_GATTS_CREAT_ATTR_TAB_EVT:
            if (param->add_attr_tab.status != ESP_GATT_OK ||
                param->add_attr_tab.num_handle != kControlAttrCount) {
                ESP_LOGE(TAG, "GATT属性表创建失败：status=%d num=%u",
                    static_cast<int>(param->add_attr_tab.status),
                    static_cast<unsigned>(param->add_attr_tab.num_handle));
                retry_advertising_after_failure(
                    "attr_tab", static_cast<int>(param->add_attr_tab.status));
                return;
            }
            set_startup_stage(8U, "gatt_attributes_created");
            memcpy(g_control_handles, param->add_attr_tab.handles, sizeof(g_control_handles));
            if (esp_ble_gatts_start_service(g_control_handles[kIdxService]) != ESP_OK) {
                retry_advertising_after_failure("start_service", -1);
            }
            return;

        case ESP_GATTS_START_EVT:
            if (param->start.status != ESP_GATT_OK) {
                retry_advertising_after_failure("start_evt", static_cast<int>(param->start.status));
                return;
            }
            g_service_started = true;
            set_startup_stage(9U, "gatt_service_started_starting_advertising");
            ESP_LOGI(TAG, "BLE服务已启动：handle=%u,%u,%u,%u,%u,%u",
                static_cast<unsigned>(g_control_handles[kIdxService]),
                static_cast<unsigned>(g_control_handles[kIdxCommandDecl]),
                static_cast<unsigned>(g_control_handles[kIdxCommandValue]),
                static_cast<unsigned>(g_control_handles[kIdxEventDecl]),
                static_cast<unsigned>(g_control_handles[kIdxEventValue]),
                static_cast<unsigned>(g_control_handles[kIdxEventCccd]));
            {
                const int adv_rc = start_advertising();
                if (adv_rc != 0) retry_advertising_after_failure("adv_config", adv_rc);
            }
            return;

        case ESP_GATTS_CONNECT_EVT: {
            portENTER_CRITICAL(&g_lock);
            g_connected = true;
            g_conn_id = param->connect.conn_id;
            g_encrypted = false;
            g_bond_retry_done = false;
            ++g_ble_library_epoch;g_ble_library_received = 0;g_ble_library_request_ready = false;
            g_control_event_notify_enabled = false;
            g_force_status_notify = false;
            g_force_metadata_refresh = false;
            g_status_notify_due_tick = 0;
            g_status_event_poll_due_tick = 0;
            g_last_seek_status[0] = 0xFFU;
            g_last_visual_status[0] = 0xFFU;
            g_last_remote_ui_status[0] = 0xFFU; // New BLE session must receive its own UI snapshot.
            g_last_sleep_timer_status[0] = 0xFFU;
            g_sleep_timer_resend_due = 0;
            g_last_brightness_status[0] = 0xFFU;
            g_brightness_resend_due = 0;
            g_last_output_mode_status[0] = 0xFFU;
            g_output_mode_resend_due = 0;
            set_state_locked(BleRemoteState::Connected);
            portEXIT_CRITICAL(&g_lock);
            memcpy(g_peer_bda, param->connect.remote_bda, sizeof(esp_bd_addr_t));
            ESP_LOGI(TAG, "手机已连接：conn_id=%u",
                static_cast<unsigned>(param->connect.conn_id));
            return;
        }

        case ESP_GATTS_DISCONNECT_EVT: {
            portENTER_CRITICAL(&g_lock);
            g_connected = false;
            g_encrypted = false;
            g_bond_retry_done = false;
            ++g_ble_library_epoch;g_ble_library_received = 0;g_ble_library_request_ready = false;
            g_control_event_notify_enabled = false;
            g_force_status_notify = false;
            g_force_metadata_refresh = false;
            g_status_notify_due_tick = 0;
            g_status_event_poll_due_tick = 0;
            g_cccd_value[0] = 0U;
            g_cccd_value[1] = 0U;
            const bool resume_broadcast = g_desired_enabled &&
                g_state != BleRemoteState::Stopping;
            if (resume_broadcast) {
                // 广播成功前不能提前标记 Advertising，否则失败后 update() 会误判。
                set_state_locked(BleRemoteState::Starting);
            }
            portEXIT_CRITICAL(&g_lock);
            ESP_LOGI(TAG, "BLE连接已断开：reason=0x%02X",
                static_cast<unsigned>(param->disconnect.reason));
            if (resume_broadcast) restart_advertising_or_retry("disconnect");
            return;
        }

        case ESP_GATTS_READ_EVT: {
            if (g_control_handles[kIdxEventValue] == 0U ||
                param->read.handle != g_control_handles[kIdxEventValue]) {
                esp_ble_gatts_send_response(gatts_if, param->read.conn_id,
                                            param->read.trans_id,
                                            ESP_GATT_INVALID_HANDLE, nullptr);
                return;
            }
            if (param->read.offset != 0U) {
                esp_ble_gatts_send_response(gatts_if, param->read.conn_id,
                                            param->read.trans_id,
                                            ESP_GATT_INVALID_OFFSET, nullptr);
                return;
            }
            static esp_gatt_rsp_t rsp;
            memset(&rsp, 0, sizeof(rsp));
            rsp.attr_value.handle = param->read.handle;
            rsp.attr_value.len = static_cast<uint16_t>(kStatusPacketSize);
            portENTER_CRITICAL(&g_lock);
            memcpy(rsp.attr_value.value, g_last_status_packet, kStatusPacketSize);
            portEXIT_CRITICAL(&g_lock);
            esp_ble_gatts_send_response(gatts_if, param->read.conn_id,
                                        param->read.trans_id, ESP_GATT_OK, &rsp);
            return;
        }

        case ESP_GATTS_WRITE_EVT: {
            if (g_control_handles[kIdxEventCccd] != 0U &&
                param->write.handle == g_control_handles[kIdxEventCccd]) {
                uint16_t value = 0U;
                if (param->write.len >= 2U) {
                    value = static_cast<uint16_t>(
                        param->write.value[0] | (param->write.value[1] << 8));
                } else if (param->write.len == 1U) {
                    value = param->write.value[0];
                }
                const bool notify = (value & 0x0001U) != 0U;
                portENTER_CRITICAL(&g_lock);
                g_cccd_value[0] = static_cast<uint8_t>(value & 0xFFU);
                g_cccd_value[1] = static_cast<uint8_t>((value >> 8) & 0xFFU);
                g_control_event_notify_enabled = notify;
                g_force_status_notify = notify;
                g_force_metadata_refresh = notify;
                g_status_notify_due_tick = 0;
                g_status_event_poll_due_tick = 0;
                portEXIT_CRITICAL(&g_lock);
                ESP_LOGI(TAG, "BLE状态订阅：notify=%u", notify ? 1U : 0U);
                return; // CCCD 由协议栈 AUTO_RSP 自动回包
            }

            const bool valid_command =
                g_control_handles[kIdxCommandValue] != 0U &&
                param->write.handle == g_control_handles[kIdxCommandValue];
            if (!valid_command || param->write.is_prep) {
                if (param->write.need_rsp) {
                    esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                                param->write.trans_id,
                                                ESP_GATT_INVALID_HANDLE, nullptr);
                }
                return;
            }
            const int status = execute_control_write(
                param->write.conn_id, param->write.value, param->write.len);
            if (param->write.need_rsp) {
                esp_ble_gatts_send_response(
                    gatts_if, param->write.conn_id, param->write.trans_id,
                    static_cast<esp_gatt_status_t>(status), nullptr);
            }
            return;
        }

        case ESP_GATTS_MTU_EVT:
            ESP_LOGI(TAG, "BLE MTU更新：conn_id=%u mtu=%u",
                static_cast<unsigned>(param->mtu.conn_id),
                static_cast<unsigned>(param->mtu.mtu));
            return;

        case ESP_GATTS_UNREG_EVT:
            g_app_unregistered = true;
            return;

        default:
            return;
    }
}

static void gamepad_disconnect_if_enabled()
{
#if FAKEPOD_BLE_HID_HOST_ENABLED
    gamepad_input_service_set_disconnected();
#endif
}

static esp_err_t stop_stack()
{
    portENTER_CRITICAL(&g_lock);
    const bool initialized = g_stack_initialized;
    portEXIT_CRITICAL(&g_lock);
    if (!initialized) return ESP_OK;

#if FAKEPOD_BLE_HID_HOST_ENABLED
    if (g_active_mode == DeviceBluetoothMode::Controller) {
        const TickType_t close_started = xTaskGetTickCount();
        while (g_controller_connect_task_running &&
               xTaskGetTickCount() - close_started < pdMS_TO_TICKS(32000)) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (g_controller_connect_task_running) {
            ESP_LOGE(TAG, "HID连接任务未退出，拒绝停止蓝牙栈以避免释放竞态");
            return ESP_ERR_TIMEOUT;
        }

        esp_hidh_dev_t *dev = nullptr;
        portENTER_CRITICAL(&g_lock);
        dev = g_controller_dev;
        portEXIT_CRITICAL(&g_lock);
        if (dev != nullptr && esp_hidh_dev_exists(dev)) {
            const esp_err_t close_ret = esp_hidh_dev_close(dev);
            if (close_ret != ESP_OK && close_ret != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "请求关闭HID手柄失败：%s", esp_err_to_name(close_ret));
            }
            const TickType_t started = xTaskGetTickCount();
            while (g_controller_dev != nullptr &&
                   xTaskGetTickCount() - started < kControllerCloseTimeout) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            if (g_controller_dev != nullptr) {
                ESP_LOGE(TAG, "HID手柄未在超时内完成释放，拒绝停止蓝牙栈");
                return ESP_ERR_TIMEOUT;
            }
            // CLOSE callback clears the pointer before esp_hidh's postprocessor frees it.
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        if (g_hidh_initialized) {
            const esp_err_t hidh_ret = esp_hidh_deinit();
            if (hidh_ret != ESP_OK) {
                ESP_LOGE(TAG, "ESP-IDF HID Host反初始化失败：%s", esp_err_to_name(hidh_ret));
                return hidh_ret;
            }
            g_hidh_initialized = false;
        }
    }
#endif

    // Release AudioTask's wired DAC before either A2DP profile is destroyed.
    (void)audio_service_bluetooth_sink_set_enabled(false, true);
    bt_audio_sink_host_stop();
    bt_audio_source_host_stop();

    // Bluedroid 关闭顺序：注销 GATT 应用 → 关闭 Host → 关闭控制器。
    portENTER_CRITICAL(&g_lock);
    const esp_gatt_if_t gatts_if = g_gatts_if;
    const bool app_registered = g_app_registered;
    g_app_unregistered = false;
    portEXIT_CRITICAL(&g_lock);

    esp_err_t result = ESP_OK;
    if (app_registered && gatts_if != ESP_GATT_IF_NONE) {
        const esp_err_t unreg_ret = esp_ble_gatts_app_unregister(gatts_if);
        if (unreg_ret != ESP_OK) {
            ESP_LOGW(TAG, "BLE GATT应用注销失败：%s", esp_err_to_name(unreg_ret));
        } else {
            const TickType_t started = xTaskGetTickCount();
            while (!g_app_unregistered &&
                   xTaskGetTickCount() - started < pdMS_TO_TICKS(1000)) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            if (!g_app_unregistered) {
                ESP_LOGW(TAG, "BLE GATT应用注销确认超时，继续关闭主机");
            }
        }
    }

    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
        const esp_err_t disable_ret = esp_bluedroid_disable();
        if (disable_ret != ESP_OK) {
            ESP_LOGW(TAG, "Bluedroid禁用失败：%s", esp_err_to_name(disable_ret));
            result = disable_ret;
        }
    }
    if (esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_UNINITIALIZED) {
        const esp_err_t deinit_ret = esp_bluedroid_deinit();
        if (deinit_ret != ESP_OK) {
            ESP_LOGW(TAG, "Bluedroid反初始化失败：%s", esp_err_to_name(deinit_ret));
            result = deinit_ret;
        }
    }
    const esp_err_t ctrl_disable_ret = esp_bt_controller_disable();
    if (ctrl_disable_ret != ESP_OK && ctrl_disable_ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "蓝牙控制器停止失败：%s", esp_err_to_name(ctrl_disable_ret));
        result = ctrl_disable_ret;
    }
    const esp_err_t ctrl_deinit_ret = esp_bt_controller_deinit();
    if (ctrl_deinit_ret != ESP_OK) {
        ESP_LOGW(TAG, "蓝牙控制器反初始化失败：%s", esp_err_to_name(ctrl_deinit_ret));
        result = ctrl_deinit_ret;
    }

    portENTER_CRITICAL(&g_lock);
    g_stack_initialized = false;
    g_connected = false;
    g_gatts_if = ESP_GATT_IF_NONE;
    g_conn_id = 0U;
    memset(g_peer_bda, 0, sizeof(g_peer_bda));
    memset(g_control_handles, 0, sizeof(g_control_handles));
    g_encrypted = false;
    g_bond_retry_done = false;
    g_service_started = false;
    g_adv_starting = false;
    g_app_registered = false;
    g_app_unregistered = false;
    g_control_event_notify_enabled = false;
    g_force_status_notify = false;
    g_force_metadata_refresh = false;
    g_status_notify_due_tick = 0;
    g_status_event_poll_due_tick = 0;
    g_active_mode = DeviceBluetoothMode::Off;
#if FAKEPOD_BLE_HID_HOST_ENABLED
    g_controller_scan_active = false;
    g_controller_candidate_ready = false;
    g_controller_connect_task_running = false;
    g_controller_scan_due_tick = 0;
    g_controller_dev = nullptr;
#endif
    portEXIT_CRITICAL(&g_lock);
    gamepad_disconnect_if_enabled();
    reset_wifi_provision_assembly();
    return result;
}

static esp_err_t start_stack()
{
    portENTER_CRITICAL(&g_lock);
    const DeviceBluetoothMode mode = g_mode;
    portEXIT_CRITICAL(&g_lock);

    if (mode != DeviceBluetoothMode::PhoneRemote) {
        // 第一阶段 HID Host 关闭，手柄模式不再可用。
        ESP_LOGW(TAG, "蓝牙手柄模式在第一阶段未启用，拒绝启动蓝牙栈");
        return ESP_ERR_NOT_SUPPORTED;
    }

    // Bluedroid 双模：BLE Peripheral（手机遥控）+ Classic 预留（阶段二 A2DP Source）。
    // IDF 的默认配置宏未初始化全部字段，本项目开启 -Werror，需局部屏蔽该告警。
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    esp_bt_controller_config_t ctrl_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
#pragma GCC diagnostic pop
    ESP_LOGI(TAG, "BT_MODE: controller=%u expect_dual=%u, host_classic=%u, controller_bredr=%u",
             static_cast<unsigned>(BTDM_CONTROLLER_MODE_EFF),
             static_cast<unsigned>(ESP_BT_MODE_BTDM),
             static_cast<unsigned>(CONFIG_BT_CLASSIC_ENABLED),
             static_cast<unsigned>(CONFIG_BT_CTRL_BREDR_ENABLE));
    set_startup_stage(1U, "controller_init");
    esp_err_t ret = esp_bt_controller_init(&ctrl_cfg);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "蓝牙控制器初始化失败：%s", esp_err_to_name(ret));
        return ret == ESP_ERR_NO_MEM ? ESP_ERR_NO_MEM : ESP_FAIL;
    }

    set_startup_stage(2U, "controller_enable");
    ret = esp_bt_controller_enable(BTDM_CONTROLLER_MODE_EFF);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "蓝牙控制器使能失败：%s", esp_err_to_name(ret));
        (void)esp_bt_controller_deinit();
        return ret == ESP_ERR_NO_MEM ? ESP_ERR_NO_MEM : ESP_FAIL;
    }

    set_startup_stage(3U, "bluedroid_init");
    ret = esp_bluedroid_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Bluedroid初始化失败：%s", esp_err_to_name(ret));
        (void)esp_bt_controller_disable();
        (void)esp_bt_controller_deinit();
        return ret == ESP_ERR_NO_MEM ? ESP_ERR_NO_MEM : ESP_FAIL;
    }

    set_startup_stage(4U, "bluedroid_enable");
    ret = esp_bluedroid_enable();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Bluedroid使能失败：%s", esp_err_to_name(ret));
        (void)esp_bluedroid_deinit();
        (void)esp_bt_controller_disable();
        (void)esp_bt_controller_deinit();
        return ESP_FAIL;
    }

    DeviceBluetoothAudioRole wanted_role = DeviceBluetoothAudioRole::Transmit;
    portENTER_CRITICAL(&g_lock);
    wanted_role = g_audio_role_target;
    portEXIT_CRITICAL(&g_lock);
    set_startup_stage(5U, wanted_role == DeviceBluetoothAudioRole::Receive
        ? "a2dp_sink_init" :
        wanted_role == DeviceBluetoothAudioRole::Transmit ? "a2dp_source_init" : "a2dp_off");
    // Remote-only must keep Bluedroid/GATT alive without registering any A2DP profile.
    esp_err_t a2dp_ret = ESP_OK;
    if (wanted_role == DeviceBluetoothAudioRole::Receive)
        a2dp_ret = bt_audio_sink_host_start();
    else if (wanted_role == DeviceBluetoothAudioRole::Transmit)
        a2dp_ret = bt_audio_source_host_start();
    if (a2dp_ret == ESP_OK && wanted_role == DeviceBluetoothAudioRole::Receive &&
        !audio_service_bluetooth_sink_set_enabled(true, true)) {
        bt_audio_sink_host_stop();
        a2dp_ret = ESP_ERR_INVALID_STATE;
    }
    if (a2dp_ret != ESP_OK && wanted_role == DeviceBluetoothAudioRole::Receive) {
        // Keep the existing transmitter usable if the new receiver fails
        // during early boot. Do not leave the UI claiming RX is active.
        ESP_LOGW(TAG, "A2DP接收启动失败：%s，启动原发射模式兜底",
            esp_err_to_name(a2dp_ret));
        bt_audio_sink_host_stop();
        if (bt_audio_source_host_start() == ESP_OK) {
            wanted_role = DeviceBluetoothAudioRole::Transmit;
            portENTER_CRITICAL(&g_lock);
            g_audio_role_target = wanted_role;
            g_audio_role_last_error = a2dp_ret;
            portEXIT_CRITICAL(&g_lock);
            a2dp_ret = ESP_OK;
        }
    }
    if (a2dp_ret != ESP_OK) {
        ESP_LOGW(TAG, "Classic A2DP Profile未启动：%s；保留BLE手机遥控",
            esp_err_to_name(a2dp_ret));
    } else {
        portENTER_CRITICAL(&g_lock);
        g_audio_role_active = wanted_role;
        portEXIT_CRITICAL(&g_lock);
    }

    portENTER_CRITICAL(&g_lock);
    g_active_mode = mode;
    g_stack_initialized = true;
    g_connected = false;
    g_gatts_if = ESP_GATT_IF_NONE;
    g_conn_id = 0U;
    memset(g_peer_bda, 0, sizeof(g_peer_bda));
    memset(g_control_handles, 0, sizeof(g_control_handles));
    g_encrypted = false;
    g_bond_retry_done = false;
    g_service_started = false;
    g_adv_starting = false;
    g_app_registered = false;
    g_app_unregistered = false;
    g_control_event_notify_enabled = false;
    g_force_status_notify = false;
    g_force_metadata_refresh = false;
    g_status_notify_due_tick = 0;
    g_status_event_poll_due_tick = 0;
    portEXIT_CRITICAL(&g_lock);

    memset(g_cccd_value, 0, sizeof(g_cccd_value));
    g_metadata_source_initialized = false;
    g_metadata_chunk_index = 0U;
    g_metadata_chunk_count = 0U;
    g_metadata_send_pass = 0U;
    g_metadata_replay_due_tick = 0;
    reset_wifi_provision_assembly();
    memset(g_last_status_packet, 0, sizeof(g_last_status_packet));
    g_last_status_playback_revision = 0U;
    g_last_status_seek_revision = 0U;
    g_last_status_packet[0] = 0x01U;
    g_last_status_packet[1] = kPhoneEventProtocolVersion;
    g_last_status_packet[2] = 0xFFU;
    g_last_status_packet[4] = 0xFFU;
    write_u32_le(&g_last_status_packet[6], UINT32_MAX);

    set_startup_stage(6U, "ble_gap_gatts_setup");
    ret = esp_ble_gap_register_callback(ble_gap_event_handler);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "BLE GAP回调注册失败：%s", esp_err_to_name(ret));
        (void)stop_stack();
        return ESP_FAIL;
    }

    ret = esp_ble_gatts_register_callback(ble_gatts_event_handler);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "BLE GATT回调注册失败：%s", esp_err_to_name(ret));
        (void)stop_stack();
        return ESP_FAIL;
    }

    // Bond + Secure Connections，无 MITM（手机侧无需输入配对码）。
    esp_ble_auth_req_t auth_req = ESP_LE_AUTH_REQ_SC_BOND;
    esp_ble_io_cap_t io_cap = ESP_IO_CAP_NONE;
    uint8_t key_size = 16U;
    uint8_t key_dist = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(auth_req));
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &io_cap, sizeof(io_cap));
    esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &key_dist, sizeof(key_dist));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &key_dist, sizeof(key_dist));

#if CONFIG_BT_CLASSIC_ENABLED
    // Receiver must be discoverable to phones. Transmitter discovers headsets
    // actively; the BLE GATT name/advertising remains independent.
    const bool receiver_mode = wanted_role == DeviceBluetoothAudioRole::Receive;
    if (esp_bt_gap_set_scan_mode(
            receiver_mode ? ESP_BT_CONNECTABLE : ESP_BT_NON_CONNECTABLE,
            receiver_mode ? ESP_BT_GENERAL_DISCOVERABLE : ESP_BT_NON_DISCOVERABLE) != ESP_OK) {
        ESP_LOGW(TAG, "Classic扫描模式设置失败（不影响BLE遥控）");
    }
#endif

    ret = esp_ble_gap_set_device_name(kDeviceName);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "BLE设备名设置失败：%s", esp_err_to_name(ret));
        (void)stop_stack();
        return ESP_FAIL;
    }

    if (esp_ble_gap_config_local_icon(kMediaPlayerAppearance) != ESP_OK) {
        ESP_LOGW(TAG, "BLE Media Player Appearance设置失败（使用默认外观）");
    }

    init_control_gatt_defs();
    ESP_LOGI(TAG, "BLE_START registering GATT app, waiting for asynchronous callbacks");
    ret = esp_ble_gatts_app_register(kControlAppId);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "BLE手机控制服务注册失败：%s", esp_err_to_name(ret));
        (void)stop_stack();
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "BLE手机控制服务注册已发起：6媒体命令 + Wi-Fi配网分片 + 状态Notify V1");
    ESP_LOGI(TAG, "BLE安全：Bond=ON SC=ON MITM=OFF KeyDist=ENC|ID");
    return ESP_OK;
}

#endif // FAKEPOD_BLE_FOUNDATION_ENABLED

static void transition_task(void *)
{
#if FAKEPOD_BLE_FOUNDATION_ENABLED
    esp_err_t ret = ESP_OK;
    const bool enable = desired_enabled();

    portENTER_CRITICAL(&g_lock);
    const bool stack_initialized = g_stack_initialized;
    portEXIT_CRITICAL(&g_lock);

    if (!enable) {
        ret = stop_stack();
        portENTER_CRITICAL(&g_lock);
        if (ret == ESP_OK) {
            set_state_locked(BleRemoteState::Disabled);
        } else {
            set_state_locked(BleRemoteState::RetryWait, ret);
            g_retry_due_tick = xTaskGetTickCount() + kRetryDelay;
        }
        g_transition_running = false;
        portEXIT_CRITICAL(&g_lock);
        vTaskDelete(nullptr);
        return;
    }

    // RetryWait 可能来自 Host reset/广播失败；先完整收掉旧栈，再重新初始化。
    if (stack_initialized) {
        ret = stop_stack();
    }
    if (ret == ESP_OK && desired_enabled()) {
        portENTER_CRITICAL(&g_lock);
        set_state_locked(BleRemoteState::Starting);
        portEXIT_CRITICAL(&g_lock);
        set_startup_stage(0U, "preparing_dual_mode_bluetooth");
        ret = start_stack();
    }

    portENTER_CRITICAL(&g_lock);
    if (ret != ESP_OK) {
        set_state_locked(BleRemoteState::RetryWait, ret);
        g_retry_due_tick = xTaskGetTickCount() + kRetryDelay;
    } else if (!g_desired_enabled) {
        // 用户在启动过程中又关闭；下一轮 update() 会立刻进入 stop。
        set_state_locked(BleRemoteState::Stopping);
    }
    g_transition_running = false;
    portEXIT_CRITICAL(&g_lock);
#else
    portENTER_CRITICAL(&g_lock);
    set_state_locked(BleRemoteState::Unsupported, ESP_ERR_NOT_SUPPORTED);
    g_transition_running = false;
    portEXIT_CRITICAL(&g_lock);
#endif
    vTaskDelete(nullptr);
}

// Run A2DP role switches on Core1, never on the LVGL or BT callback thread.
// Only the Classic A2DP profile changes: controller + Bluedroid + BLE GATT
// remain alive, retaining the phone remote's connection if one is present.
static void audio_role_transition_task(void *)
{
#if FAKEPOD_BLE_FOUNDATION_ENABLED
    DeviceBluetoothAudioRole target, previous;
    portENTER_CRITICAL(&g_lock);
    target = g_audio_role_target;
    previous = g_audio_role_active;
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGI(TAG, "A2DP_ROLE_SWITCH begin %s -> %s",
        audio_role_name(previous), audio_role_name(target));

    esp_err_t ret = ESP_OK;
    if (!audio_service_bluetooth_sink_set_enabled(false, true)) {
        ret = ESP_ERR_INVALID_STATE;
    }
    if (ret == ESP_OK && !audio_service_stop(true)) {
        ret = ESP_ERR_TIMEOUT;
    }
    if (ret == ESP_OK) {
        if (previous == DeviceBluetoothAudioRole::Receive) {
            bt_audio_sink_host_stop();
        } else if (previous == DeviceBluetoothAudioRole::Transmit) {
            bt_audio_source_host_stop();
        }
        if (target == DeviceBluetoothAudioRole::Receive)
            ret = bt_audio_sink_host_start();
        else if (target == DeviceBluetoothAudioRole::Transmit)
            ret = bt_audio_source_host_start();
        // Off is a successful transition with no A2DP profile. Make the
        // shared Classic controller non-discoverable while BLE GATT stays up.
        if (ret == ESP_OK && target == DeviceBluetoothAudioRole::Off) {
            const esp_err_t scan_ret = esp_bt_gap_set_scan_mode(
                ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            if (scan_ret != ESP_OK)
                ESP_LOGW(TAG, "仅手机遥控：设置Classic不可发现失败：%s",
                    esp_err_to_name(scan_ret));
        }
        if (ret == ESP_OK && target == DeviceBluetoothAudioRole::Receive &&
            !audio_service_bluetooth_sink_set_enabled(true, true)) {
            bt_audio_sink_host_stop();
            ret = ESP_ERR_INVALID_STATE;
        }
    }
    if (ret != ESP_OK) {
        // On any failed switch, prefer restoring the previously verified role.
        ESP_LOGE(TAG, "A2DP_ROLE_SWITCH failed: %s; restoring previous role",
            esp_err_to_name(ret));
        bt_audio_sink_host_stop();
        bt_audio_source_host_stop();
        esp_err_t restore = ESP_OK;
        if (previous == DeviceBluetoothAudioRole::Receive)
            restore = bt_audio_sink_host_start();
        else if (previous == DeviceBluetoothAudioRole::Transmit)
            restore = bt_audio_source_host_start();
        if (restore == ESP_OK && previous == DeviceBluetoothAudioRole::Receive)
            (void)audio_service_bluetooth_sink_set_enabled(true, true);
        portENTER_CRITICAL(&g_lock);
        g_audio_role_target = previous;
        g_audio_role_last_error = ret;
        portEXIT_CRITICAL(&g_lock);
    } else {
        const esp_err_t save = device_settings_set_bluetooth_audio_role(target);
        if (save != ESP_OK) {
            ESP_LOGW(TAG, "A2DP角色已切换但未持久化：%s", esp_err_to_name(save));
        }
        portENTER_CRITICAL(&g_lock);
        g_audio_role_active = target;
        g_audio_role_last_error = save;
        portEXIT_CRITICAL(&g_lock);
        ESP_LOGI(TAG, "A2DP_ROLE_SWITCH complete: %s (BLE GATT preserved)",
            audio_role_name(target));
    }
    portENTER_CRITICAL(&g_lock);
    g_audio_role_switching = false;
    portEXIT_CRITICAL(&g_lock);
#endif
    vTaskDelete(nullptr);
}

static bool start_audio_role_transition_task(bool restart_current = false)
{
#if FAKEPOD_BLE_FOUNDATION_ENABLED
    portENTER_CRITICAL(&g_lock);
    if (!g_ready || !g_stack_initialized || !g_desired_enabled ||
        g_transition_running || g_audio_role_switching) {
        portEXIT_CRITICAL(&g_lock);
        return false;
    }
    if (g_audio_role_target == g_audio_role_active && !restart_current) {
        portEXIT_CRITICAL(&g_lock);
        return true;
    }
    g_audio_role_switching = true;
    g_audio_role_last_error = ESP_OK;
    portEXIT_CRITICAL(&g_lock);
    const BaseType_t created = xTaskCreatePinnedToCore(
        audio_role_transition_task, "bt_a2dp_role", 5120U,
        nullptr, kTransitionTaskPriority, nullptr, kTransitionTaskCore);
    if (created == pdPASS) return true;
    portENTER_CRITICAL(&g_lock);
    g_audio_role_switching = false;
    g_audio_role_last_error = ESP_ERR_NO_MEM;
    g_audio_role_target = g_audio_role_active;
    portEXIT_CRITICAL(&g_lock);
    return false;
#else
    return false;
#endif
}

static bool start_transition_task(BleRemoteState state)
{
    portENTER_CRITICAL(&g_lock);
    if (g_transition_running) {
        portEXIT_CRITICAL(&g_lock);
        return true;
    }
    g_transition_running = true;
    set_state_locked(state);
    portEXIT_CRITICAL(&g_lock);

    const BaseType_t created = xTaskCreatePinnedToCore(
        transition_task,
        "ble_ctl",
        kTransitionTaskStackBytes,
        nullptr,
        kTransitionTaskPriority,
        nullptr,
        kTransitionTaskCore);
    if (created == pdPASS) return true;

    portENTER_CRITICAL(&g_lock);
    g_transition_running = false;
    set_state_locked(BleRemoteState::RetryWait, ESP_ERR_NO_MEM);
    g_retry_due_tick = xTaskGetTickCount() + kRetryDelay;
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGW(TAG, "BLE控制任务创建失败：NO_MEM；2秒后重试");
    return false;
}

} // namespace

esp_err_t ble_remote_service_init()
{
    portENTER_CRITICAL(&g_lock);
    if (g_ready) {
        const BleRemoteState state = g_state;
        portEXIT_CRITICAL(&g_lock);
        return state == BleRemoteState::Unsupported ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
    }
    g_ready = true;
    g_desired_enabled = false;
    g_stack_initialized = false;
    g_connected = false;
    g_transition_running = false;
    g_last_error = ESP_OK;
    g_retry_due_tick = 0;
    g_startup_stage = 0;
    DeviceSettingsSnapshot saved = {};
    if (device_settings_get_snapshot(&saved)) {
        g_audio_role_target = saved.bluetooth_audio_role;
    }
    g_audio_role_active = DeviceBluetoothAudioRole::Off;
    g_audio_role_switching = false;
    g_audio_role_last_error = ESP_OK;
#if FAKEPOD_BLE_FOUNDATION_ENABLED
    set_state_locked(BleRemoteState::Disabled);
#else
    set_state_locked(BleRemoteState::Unsupported, ESP_ERR_NOT_SUPPORTED);
#endif
#if !FAKEPOD_BLE_FOUNDATION_ENABLED
    const BleRemoteState state = g_state;
#endif
    portEXIT_CRITICAL(&g_lock);

#if FAKEPOD_BLE_FOUNDATION_ENABLED
    ESP_LOGI(TAG,
        "BLE Foundation就绪：Bluedroid双模、手机BLE遥控、Classic A2DP收发/关闭；当前首选=%s",
        audio_role_name(g_audio_role_target));
    return ESP_OK;
#else
    ESP_LOGW(TAG, "BLE Foundation代码已就绪，但 sdkconfig 尚未完整启用 Bluedroid BLE/GATT Server");
    return state == BleRemoteState::Unsupported ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
#endif
}

bool ble_remote_service_controller_supported()
{
#if FAKEPOD_BLE_FOUNDATION_ENABLED && FAKEPOD_BLE_HID_HOST_ENABLED
    return true;
#else
    return false;
#endif
}

void ble_remote_service_set_enabled(bool enabled)
{
    portENTER_CRITICAL(&g_lock);
    if (!g_ready) {
        portEXIT_CRITICAL(&g_lock);
        return;
    }
    if (enabled && g_mode == DeviceBluetoothMode::Off) {
        g_mode = DeviceBluetoothMode::PhoneRemote;
    }
    g_desired_enabled = enabled;
    g_retry_due_tick = 0;
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGI(TAG, "BLE用户意图：%s", enabled ? "开启" : "关闭");
}

void ble_remote_service_set_mode(DeviceBluetoothMode mode)
{
    if (mode != DeviceBluetoothMode::Off &&
        mode != DeviceBluetoothMode::PhoneRemote &&
        mode != DeviceBluetoothMode::Controller) return;
    if (mode == DeviceBluetoothMode::Controller && !ble_remote_service_controller_supported()) {
        ESP_LOGW(TAG, "蓝牙手柄模式未启用：HID Host 在第一阶段关闭，工作模式保持关闭");
        mode = DeviceBluetoothMode::Off;
    }
    portENTER_CRITICAL(&g_lock);
    if (!g_ready) {
        portEXIT_CRITICAL(&g_lock);
        return;
    }
    g_mode = mode;
    g_desired_enabled = mode != DeviceBluetoothMode::Off;
    g_retry_due_tick = 0;
    portEXIT_CRITICAL(&g_lock);
    if (mode == DeviceBluetoothMode::Off) gamepad_disconnect_if_enabled();
    ESP_LOGI(TAG, "BLE工作模式：%s", device_settings_bluetooth_mode_name(mode));
}

bool ble_remote_service_restart_audio_profile()
{
    portENTER_CRITICAL(&g_lock);
    const bool allowed = g_ready && g_stack_initialized && g_desired_enabled &&
        g_audio_role_active != DeviceBluetoothAudioRole::Off &&
        g_audio_role_target == g_audio_role_active &&
        !g_transition_running && !g_audio_role_switching;
    portEXIT_CRITICAL(&g_lock);
    if (!allowed) return false;
    // New codec capability takes effect after profile restart; BLE GATT is kept.
    return start_audio_role_transition_task(true);
}

bool ble_remote_service_restart_audio_sink()
{
    portENTER_CRITICAL(&g_lock);
    const bool receiving = g_audio_role_active == DeviceBluetoothAudioRole::Receive;
    portEXIT_CRITICAL(&g_lock);
    return receiving && ble_remote_service_restart_audio_profile();
}

bool ble_remote_service_request_audio_role(DeviceBluetoothAudioRole role)
{
    if (role != DeviceBluetoothAudioRole::Transmit &&
        role != DeviceBluetoothAudioRole::Receive &&
        role != DeviceBluetoothAudioRole::Off) return false;
    portENTER_CRITICAL(&g_lock);
    const bool allowed = g_ready && g_stack_initialized && g_desired_enabled &&
        !g_transition_running && !g_audio_role_switching;
    if (allowed) g_audio_role_target = role;
    portEXIT_CRITICAL(&g_lock);
    if (!allowed) return false;
    return start_audio_role_transition_task();
}

void ble_remote_service_update()
{
#if FAKEPOD_BLE_FOUNDATION_ENABLED
    update_rtc_sync_request();
#endif
    // A2DP media handshake stays independent of BLE GATT.
    bt_audio_source_update();
    bt_audio_sink_update();
    portENTER_CRITICAL(&g_lock);
    if (!g_ready || g_transition_running || g_audio_role_switching) {
        portEXIT_CRITICAL(&g_lock);
        return;
    }
    const bool desired = g_desired_enabled;
    BleRemoteState state = g_state;
    const TickType_t retry_due = g_retry_due_tick;
    const TickType_t state_since = g_state_since_tick;
    portEXIT_CRITICAL(&g_lock);

    if (state == BleRemoteState::Unsupported) return;

    const TickType_t now = xTaskGetTickCount();
    if (desired) {
        DeviceBluetoothMode mode = DeviceBluetoothMode::PhoneRemote;
        portENTER_CRITICAL(&g_lock);
        mode = g_mode;
        portEXIT_CRITICAL(&g_lock);
        if (mode == DeviceBluetoothMode::Controller) {
#if FAKEPOD_BLE_HID_HOST_ENABLED
            if (state == BleRemoteState::ControllerConnected) return;
            if (state == BleRemoteState::ControllerConnecting) {
                // 兜底：若 DISC_COMPLETE 丢失或连接任务未起来，避免永久卡在“连接手柄”。
                bool connect_running = false;
                bool candidate_ready = false;
                bool scan_active = false;
                bool stop_requested = false;
                portENTER_CRITICAL(&g_lock);
                connect_running = g_controller_connect_task_running;
                candidate_ready = g_controller_candidate_ready;
                scan_active = g_controller_scan_active;
                stop_requested = g_controller_stop_scan_requested;
                portEXIT_CRITICAL(&g_lock);
                if (connect_running) return;
                if (!candidate_ready) {
                    bool fell_back = false;
                    portENTER_CRITICAL(&g_lock);
                    if (g_state == BleRemoteState::ControllerConnecting) {
                        set_state_locked(BleRemoteState::Scanning);
                        g_controller_scan_due_tick = now + kControllerScanRetryDelay;
                        fell_back = true;
                    }
                    portEXIT_CRITICAL(&g_lock);
                    if (fell_back) ESP_LOGW(TAG, "BLE手柄连接任务未启动：回退到扫描");
                    return;
                }
                if (scan_active) {
                    if (stop_requested) {
                        // 在 GAP 回调之外取消扫描，避免回调内重入丢失 DISC_COMPLETE。
                        portENTER_CRITICAL(&g_lock);
                        g_controller_stop_scan_requested = false;
                        portEXIT_CRITICAL(&g_lock);
                        const int cancel_rc = ble_gap_disc_cancel();
                        if (cancel_rc != 0 && cancel_rc != BLE_HS_EALREADY) {
                            ESP_LOGW(TAG, "停止手柄扫描失败：rc=%d", cancel_rc);
                        }
                        return;
                    }
                    if ((now - state_since) < pdMS_TO_TICKS(1000)) return;
                    portENTER_CRITICAL(&g_lock);
                    g_controller_scan_active = false;
                    portEXIT_CRITICAL(&g_lock);
                    ESP_LOGW(TAG, "手柄扫描停止确认超时：强制进入连接");
                }
                (void)start_controller_connect_task();
                return;
            }
            if (state == BleRemoteState::Scanning) {
                bool scan_active = false;
                bool candidate_ready = false;
                bool connect_running = false;
                TickType_t scan_due = 0;
                portENTER_CRITICAL(&g_lock);
                scan_active = g_controller_scan_active;
                candidate_ready = g_controller_candidate_ready;
                connect_running = g_controller_connect_task_running;
                scan_due = g_controller_scan_due_tick;
                portEXIT_CRITICAL(&g_lock);
                if (candidate_ready && !scan_active && !connect_running) {
                    (void)start_controller_connect_task();
                } else if (!scan_active && !connect_running &&
                           (scan_due == 0 || tick_due(now, scan_due))) {
                    (void)start_controller_scan();
                }
                return;
            }
#endif
            // 第一阶段 HID Host 关闭：手柄模式不可用，不发起任何蓝牙动作。
            return;
        }
        if (state == BleRemoteState::Connected) {
#if FAKEPOD_BLE_FOUNDATION_ENABLED
            update_phone_state_notify(now);
            update_phone_library_notify();
#endif
            return;
        }
        if (mode == DeviceBluetoothMode::PhoneRemote && state == BleRemoteState::Advertising) return;
        if (state == BleRemoteState::Stopping) return;
        if (state == BleRemoteState::Starting && !tick_due(now, state_since + kStartTimeout)) return;
        if (state == BleRemoteState::Starting) {
            ESP_LOGW(TAG, "BLE启动15秒仍未同步：stage=%u error=%s，准备完整重启",
                     static_cast<unsigned>(g_startup_stage), esp_err_to_name(g_last_error));
            portENTER_CRITICAL(&g_lock);
            set_state_locked(BleRemoteState::RetryWait, ESP_ERR_TIMEOUT);
            g_retry_due_tick = now;
            portEXIT_CRITICAL(&g_lock);
            state = BleRemoteState::RetryWait;
        }
        if (state == BleRemoteState::RetryWait && retry_due != 0 && !tick_due(now, retry_due)) return;
        (void)start_transition_task(BleRemoteState::Starting);
        return;
    }

    if (state == BleRemoteState::Disabled) return;
    if (state == BleRemoteState::RetryWait && retry_due != 0 && !tick_due(now, retry_due)) return;
    (void)start_transition_task(BleRemoteState::Stopping);
}

bool ble_remote_service_get_snapshot(BleRemoteSnapshot *out_snapshot)
{
    if (out_snapshot == nullptr) return false;
    portENTER_CRITICAL(&g_lock);
    out_snapshot->ready = g_ready;
    out_snapshot->desired_enabled = g_desired_enabled;
    out_snapshot->stack_initialized = g_stack_initialized;
    out_snapshot->connected = g_connected;
    out_snapshot->state = g_state;
    out_snapshot->last_error = g_last_error;
    out_snapshot->startup_stage = g_startup_stage;
    out_snapshot->audio_role = g_audio_role_active;
    out_snapshot->audio_role_target = g_audio_role_target;
    out_snapshot->audio_role_switching = g_audio_role_switching;
    out_snapshot->audio_role_last_error = g_audio_role_last_error;
    portEXIT_CRITICAL(&g_lock);
    return out_snapshot->ready;
}

const char *ble_remote_service_startup_stage_name(uint8_t stage)
{
    switch (stage) {
        case 1: return "初始化控制器";
        case 2: return "使能控制器";
        case 3: return "初始化Host";
        case 4: return "使能Host";
        case 5: return "初始化A2DP";
        case 6: return "注册GATT";
        case 7: return "创建GATT属性";
        case 8: return "启动GATT服务";
        case 9: return "配置BLE广播";
        case 10: return "广播已确认";
        default: return "准备中";
    }
}

const char *ble_remote_service_state_name(BleRemoteState state)
{
    switch (state) {
        case BleRemoteState::Disabled: return "关闭";
        case BleRemoteState::Starting: return "启动中";
        case BleRemoteState::Advertising: return "遥控广播中";
        case BleRemoteState::Scanning: return "扫描手柄";
        case BleRemoteState::ControllerConnecting: return "连接手柄";
        case BleRemoteState::ControllerConnected: return "手柄已连接";
        case BleRemoteState::Connected: return "手机已连接";
        case BleRemoteState::Stopping: return "关闭中";
        case BleRemoteState::RetryWait: return "故障重试";
        case BleRemoteState::Unsupported: return "未启用蓝牙";
        default: return "未知";
    }
}
