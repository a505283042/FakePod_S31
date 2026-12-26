#include "clock_service.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sleep_service.h"
#include "wifi_service.h"

static const char *TAG = "时钟服务";

namespace {

static constexpr const char *kNvsNamespace = "clock_cfg";
static constexpr const char *kDefaultNtpServer = "pool.ntp.org";
static constexpr TickType_t kNtpTimeout = pdMS_TO_TICKS(45000);

// 旧版落盘结构：仅用于读取迁移，写入一律使用 V2。
struct PersistedClockConfigV1 {
    uint8_t version = 1U;
    uint8_t wake_mode = 0U;
    uint8_t hour = 7U;
    uint8_t minute = 0U;
    uint8_t second = 0U;
    uint8_t week_mask = CLOCK_WEEKDAY_MASK_MON_FRI;
    char ntp_server[CLOCK_NTP_SERVER_MAX] = {};
};

// V2 在 V1 的基础上追加 auto_play（开机自动启播），并提升 version。
struct PersistedClockConfigV2 {
    uint8_t version = 2U;
    uint8_t wake_mode = 0U;
    uint8_t hour = 7U;
    uint8_t minute = 0U;
    uint8_t second = 0U;
    uint8_t week_mask = CLOCK_WEEKDAY_MASK_MON_FRI;
    uint8_t auto_play = 0U;
    char ntp_server[CLOCK_NTP_SERVER_MAX] = {};
};

static bool g_ready = false;
static ClockWakeSettings g_wake = {};
// 本次开机是否由 RTC Alarm 唤醒且需要自动启播；消费一次后清零。
static bool g_alarm_autoplay_pending = false;
static char g_ntp_server[CLOCK_NTP_SERVER_MAX] = {};
static ClockNtpState g_ntp_state = ClockNtpState::Idle;
static esp_err_t g_ntp_last_error = ESP_OK;
static bool g_ntp_pending = false;
static bool g_ntp_running = false;
static bool g_ntp_auto_attempted = false;
static bool g_wifi_was_connected = false;
static TickType_t g_ntp_deadline = 0;

static int64_t days_from_civil(int year, unsigned month, unsigned day)
{
    year -= month <= 2U;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned adjusted_month = month > 2U ? month - 3U : month + 9U;
    const unsigned doy = (153U * adjusted_month + 2U) / 5U + day - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int>(doe) - 719468;
}

static void civil_from_days(int64_t days, uint16_t *year, uint8_t *month, uint8_t *day)
{
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(days - era * 146097);
    const unsigned yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int y = static_cast<int>(yoe) + static_cast<int>(era) * 400;
    const unsigned doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    const unsigned mp = (5U * doy + 2U) / 153U;
    const unsigned d = doy - (153U * mp + 2U) / 5U + 1U;
    const unsigned m = mp < 10U ? mp + 3U : mp - 9U;
    y += m <= 2U;
    *year = static_cast<uint16_t>(y);
    *month = static_cast<uint8_t>(m);
    *day = static_cast<uint8_t>(d);
}

static int64_t datetime_seconds(const Pcf85063DateTime &time)
{
    return days_from_civil(time.year, time.month, time.day) * 86400LL +
        time.hour * 3600LL + time.minute * 60LL + time.second;
}

static uint8_t days_in_month(uint16_t year, uint8_t month)
{
    static constexpr uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 0U || month > 12U) return 0U;
    if (month == 2U && ((year % 4U) == 0U)) return 29U;
    return days[month - 1U];
}

static bool wake_settings_valid(const ClockWakeSettings &settings)
{
    if (static_cast<uint8_t>(settings.mode) > static_cast<uint8_t>(ClockWakeMode::Custom) ||
        settings.hour > 23U || settings.minute > 59U || settings.second > 59U ||
        (settings.week_mask & ~0x7FU) != 0U) {
        return false;
    }
    return settings.mode != ClockWakeMode::Custom || settings.week_mask != 0U;
}

static bool ntp_server_valid(const char *server)
{
    if (server == nullptr) return false;
    const size_t length = strlen(server);
    if (length == 0U || length >= CLOCK_NTP_SERVER_MAX) return false;
    for (size_t i = 0; i < length; ++i) {
        const unsigned char ch = static_cast<unsigned char>(server[i]);
        if (!isalnum(ch) && ch != '.' && ch != '-' && ch != '_' && ch != ':') return false;
    }
    return true;
}

static esp_err_t save_config()
{
    if (!g_ready) return ESP_ERR_INVALID_STATE;
    // 统一以 V2 写盘；version 由结构默认值提供。
    PersistedClockConfigV2 stored = {};
    stored.wake_mode = static_cast<uint8_t>(g_wake.mode);
    stored.hour = g_wake.hour;
    stored.minute = g_wake.minute;
    stored.second = g_wake.second;
    stored.week_mask = g_wake.week_mask;
    stored.auto_play = g_wake.auto_play ? 1U : 0U;
    snprintf(stored.ntp_server, sizeof(stored.ntp_server), "%s", g_ntp_server);

    nvs_handle_t handle = 0;
    esp_err_t ret = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (ret == ESP_OK) ret = nvs_set_blob(handle, "config", &stored, sizeof(stored));
    if (ret == ESP_OK) ret = nvs_commit(handle);
    if (handle != 0) nvs_close(handle);
    return ret;
}

static void load_config()
{
    g_wake = {};
    snprintf(g_ntp_server, sizeof(g_ntp_server), "%s", kDefaultNtpServer);

    nvs_handle_t handle = 0;
    esp_err_t ret = nvs_open(kNvsNamespace, NVS_READONLY, &handle);
    if (ret == ESP_ERR_NVS_NOT_FOUND) return;
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "打开时钟配置失败：%s，使用默认值", esp_err_to_name(ret));
        return;
    }

    // 缓冲区按 V2 大小准备；旧固件写入的 V1 blob 更短，用返回长度判定格式。
    uint8_t raw[sizeof(PersistedClockConfigV2)] = {};
    size_t size = sizeof(raw);
    ret = nvs_get_blob(handle, "config", raw, &size);
    nvs_close(handle);
    if (ret != ESP_OK) return;

    PersistedClockConfigV2 stored = {};
    if (size == sizeof(PersistedClockConfigV2)) {
        memcpy(&stored, raw, sizeof(stored));
        if (stored.version != 2U) return;
    } else if (size == sizeof(PersistedClockConfigV1)) {
        PersistedClockConfigV1 legacy = {};
        memcpy(&legacy, raw, sizeof(legacy));
        if (legacy.version != 1U) return;
        // V1 没有 auto_play 字段，按关闭迁移；其余字段原样继承。
        stored.wake_mode = legacy.wake_mode;
        stored.hour = legacy.hour;
        stored.minute = legacy.minute;
        stored.second = legacy.second;
        stored.week_mask = legacy.week_mask;
        memcpy(stored.ntp_server, legacy.ntp_server, sizeof(legacy.ntp_server));
        ESP_LOGI(TAG, "时钟配置由V1迁移至V2：开机自动启播=关，下次保存时写入新格式");
    } else {
        ESP_LOGW(TAG, "时钟配置长度异常：%u字节，使用默认值", static_cast<unsigned>(size));
        return;
    }

    ClockWakeSettings loaded = {};
    loaded.mode = static_cast<ClockWakeMode>(stored.wake_mode);
    loaded.hour = stored.hour;
    loaded.minute = stored.minute;
    loaded.second = stored.second;
    loaded.week_mask = stored.week_mask;
    loaded.auto_play = stored.auto_play != 0U;
    if (wake_settings_valid(loaded)) g_wake = loaded;
    stored.ntp_server[sizeof(stored.ntp_server) - 1U] = '\0';
    if (ntp_server_valid(stored.ntp_server)) {
        snprintf(g_ntp_server, sizeof(g_ntp_server), "%s", stored.ntp_server);
    }
}

static esp_err_t compute_next_wake(
    const ClockWakeSettings &settings,
    const Pcf85063DateTime &now,
    Pcf85063DateTime *out_time)
{
    if (out_time == nullptr || !wake_settings_valid(settings) ||
        settings.mode == ClockWakeMode::Disabled) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_time = {};
    const int64_t now_seconds = datetime_seconds(now);
    const int64_t today = days_from_civil(now.year, now.month, now.day);
    const int max_offset = settings.mode == ClockWakeMode::Once ? 1 : 7;

    for (int offset = 0; offset <= max_offset; ++offset) {
        const int64_t candidate_day = today + offset;
        const uint8_t weekday = static_cast<uint8_t>((candidate_day + 4LL) % 7LL);
        if (settings.mode == ClockWakeMode::Weekdays && (weekday == 0U || weekday == 6U)) {
            continue;
        }
        if (settings.mode == ClockWakeMode::Custom &&
            (settings.week_mask & (1U << weekday)) == 0U) {
            continue;
        }

        Pcf85063DateTime candidate = {};
        civil_from_days(candidate_day, &candidate.year, &candidate.month, &candidate.day);
        candidate.hour = settings.hour;
        candidate.minute = settings.minute;
        candidate.second = settings.second;
        candidate.weekday = weekday;
        // 至少留出两秒完成面板休眠与 PMIC 断电，避免 Alarm 在仍亮屏时提前触发。
        if (datetime_seconds(candidate) <= now_seconds + 2LL) continue;
        *out_time = candidate;
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

static void stop_ntp()
{
    if (esp_sntp_enabled()) esp_sntp_stop();
    g_ntp_running = false;
}

static void start_ntp_if_requested()
{
    if (!g_ntp_pending || g_ntp_running) return;
    g_ntp_pending = false;
    g_ntp_auto_attempted = true;
    stop_ntp();
    esp_sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
    esp_sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, g_ntp_server);
    esp_sntp_init();
    g_ntp_running = true;    g_ntp_deadline = xTaskGetTickCount() + kNtpTimeout;
    g_ntp_state = ClockNtpState::Syncing;
    g_ntp_last_error = ESP_OK;
    ESP_LOGI(TAG, "NTP对时开始：server=%s", g_ntp_server);
}

static void update_ntp()
{
    WifiServiceSnapshot wifi = {};
    const bool connected = wifi_service_get_snapshot(&wifi) && wifi.connected;
    if (!connected) {
        if (g_ntp_running) {
            stop_ntp();
            g_ntp_state = ClockNtpState::Failed;
            g_ntp_last_error = ESP_ERR_INVALID_STATE;
        }
        g_wifi_was_connected = false;
        g_ntp_auto_attempted = false;
        g_ntp_pending = false;
        return;
    }

    if (!g_wifi_was_connected) {
        g_wifi_was_connected = true;
        if (!g_ntp_auto_attempted) g_ntp_pending = true;
    }
    start_ntp_if_requested();
    if (!g_ntp_running) return;

    if (esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
        timeval tv = {};
        gettimeofday(&tv, nullptr);
        const time_t timestamp = tv.tv_sec;
        tm local = {};
        localtime_r(&timestamp, &local);
        Pcf85063DateTime time = {};
        time.year = static_cast<uint16_t>(local.tm_year + 1900);
        time.month = static_cast<uint8_t>(local.tm_mon + 1);
        time.day = static_cast<uint8_t>(local.tm_mday);
        time.hour = static_cast<uint8_t>(local.tm_hour);
        time.minute = static_cast<uint8_t>(local.tm_min);
        time.second = static_cast<uint8_t>(local.tm_sec);
        const esp_err_t ret = clock_service_set_datetime(&time);
        g_ntp_last_error = ret;
        g_ntp_state = ret == ESP_OK ? ClockNtpState::Success : ClockNtpState::Failed;
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "NTP已写入RTC：%04u-%02u-%02u %02u:%02u:%02u（东八区）",
                time.year, time.month, time.day, time.hour, time.minute, time.second);
        } else {
            ESP_LOGW(TAG, "NTP时间写入RTC失败：%s", esp_err_to_name(ret));
        }
        return;
    }

    if (static_cast<int32_t>(xTaskGetTickCount() - g_ntp_deadline) >= 0) {
        stop_ntp();
        g_ntp_state = ClockNtpState::Failed;
        g_ntp_last_error = ESP_ERR_TIMEOUT;
        ESP_LOGW(TAG, "NTP对时超时：server=%s", g_ntp_server);
    }
}

} // namespace

esp_err_t clock_service_init()
{
    if (g_ready) return ESP_OK;
    g_ready = true;
    load_config();
    setenv("TZ", "CST-8", 1);
    tzset();

    Pcf85063AlarmStatus alarm = {};
    const esp_err_t status_ret = pcf85063_get_alarm_status(&alarm);
    // 低功耗睡眠关机后由 SoC 内部 RTC 定时器唤醒（本板没有 PCF85063 INT 到主控），
    // 该证据在 main 早期由睡眠服务判定；PCF85063 的 AF 仍作为首要依据。
    const bool timer_alarm = sleep_service_take_timer_wake_evidence();
    const bool alarm_woke = alarm.flagged || timer_alarm;
    if (status_ret == ESP_OK) {
        ESP_LOGW(TAG, "RTC唤醒证据：CONTROL2=0x%02X AIE=%u AF=%u 定时器唤醒=%u",
            alarm.control2, alarm.enabled ? 1U : 0U, alarm.flagged ? 1U : 0U,
            timer_alarm ? 1U : 0U);
        const esp_err_t clear_ret = pcf85063_disable_alarm();
        if (clear_ret != ESP_OK) {
            ESP_LOGW(TAG, "清除RTC唤醒中断失败：%s", esp_err_to_name(clear_ret));
        }
        if (alarm_woke && g_wake.mode == ClockWakeMode::Once) {
            g_wake.mode = ClockWakeMode::Disabled;
            const esp_err_t save_ret = save_config();
            ESP_LOGI(TAG, "单次定时开机已触发并自动关闭：save=%s", esp_err_to_name(save_ret));
        }
        // 只有本次确实由定时唤醒才允许自动启播；标志保留到运行期消费一次。
        g_alarm_autoplay_pending = alarm_woke && g_wake.auto_play;
        if (alarm_woke) {
            ESP_LOGI(TAG, "本次开机来自定时唤醒（AF=%u 定时器=%u）：开机自动启播=%s",
                alarm.flagged ? 1U : 0U, timer_alarm ? 1U : 0U,
                g_alarm_autoplay_pending ? "待执行" : "未开启");
        }
    } else {
        ESP_LOGW(TAG, "读取RTC唤醒证据失败：%s", esp_err_to_name(status_ret));
        g_alarm_autoplay_pending = timer_alarm && g_wake.auto_play;
    }

    ESP_LOGI(TAG, "时钟服务就绪：wake=%s %02u:%02u:%02u mask=0x%02X auto_play=%u NTP=%s",
        clock_service_wake_mode_name(g_wake.mode), g_wake.hour, g_wake.minute, g_wake.second,
        g_wake.week_mask, g_wake.auto_play ? 1U : 0U, g_ntp_server);
    return status_ret == ESP_ERR_INVALID_STATE ? ESP_ERR_INVALID_STATE : ESP_OK;
}

esp_err_t clock_service_get_datetime(Pcf85063DateTime *out_time, bool *out_valid)
{
    return pcf85063_get_datetime(out_time, out_valid);
}

int64_t clock_service_seconds_from_datetime(const Pcf85063DateTime &time)
{
    return datetime_seconds(time);
}

esp_err_t clock_service_set_datetime(const Pcf85063DateTime *time)
{
    if (time == nullptr) return ESP_ERR_INVALID_ARG;
    if (g_ntp_running) {
        stop_ntp();
        g_ntp_pending = false;
        g_ntp_state = ClockNtpState::Idle;
    }
    const esp_err_t ret = pcf85063_set_datetime(time);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "RTC时间已设置：%04u-%02u-%02u %02u:%02u:%02u",
            time->year, time->month, time->day, time->hour, time->minute, time->second);
    }
    return ret;
}

uint8_t clock_service_weekday_for_date(uint16_t year, uint8_t month, uint8_t day)
{
    return static_cast<uint8_t>((days_from_civil(year, month, day) + 4LL) % 7LL);
}

const char *clock_service_weekday_name(uint8_t weekday)
{
    static constexpr const char *names[] = {"星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"};
    return weekday < 7U ? names[weekday] : "星期?";
}

void clock_service_get_wake_settings(ClockWakeSettings *out_settings)
{
    if (out_settings != nullptr) *out_settings = g_wake;
}

esp_err_t clock_service_set_wake_settings(const ClockWakeSettings &settings)
{
    if (!g_ready) return ESP_ERR_INVALID_STATE;
    if (!wake_settings_valid(settings)) return ESP_ERR_INVALID_ARG;
    const ClockWakeSettings previous = g_wake;
    g_wake = settings;
    const esp_err_t ret = save_config();
    if (ret != ESP_OK) {
        g_wake = previous;
        return ret;
    }
    ESP_LOGI(TAG, "定时开机设置已保存：mode=%s %02u:%02u:%02u mask=0x%02X auto_play=%u",
        clock_service_wake_mode_name(settings.mode), settings.hour, settings.minute,
        settings.second, settings.week_mask, settings.auto_play ? 1U : 0U);
    return ESP_OK;
}

bool clock_service_consume_alarm_autoplay()
{
    if (!g_alarm_autoplay_pending) return false;
    g_alarm_autoplay_pending = false;
    return true;
}

esp_err_t clock_service_get_next_wake(Pcf85063DateTime *out_time)
{
    if (g_wake.mode == ClockWakeMode::Disabled) return ESP_ERR_INVALID_STATE;
    Pcf85063DateTime now = {};
    bool valid = false;
    const esp_err_t ret = clock_service_get_datetime(&now, &valid);
    if (ret != ESP_OK) return ret;
    if (!valid) return ESP_ERR_INVALID_STATE;
    return compute_next_wake(g_wake, now, out_time);
}

esp_err_t clock_service_get_armed_alarm_target(Pcf85063DateTime *out_target, int64_t *out_epoch)
{
    if (out_target == nullptr || out_epoch == nullptr) return ESP_ERR_INVALID_ARG;

    Pcf85063DateTime alarm = {};
    esp_err_t ret = pcf85063_get_alarm_time(&alarm);
    if (ret != ESP_OK) return ret;

    Pcf85063DateTime now = {};
    bool valid = false;
    ret = pcf85063_get_datetime(&now, &valid);
    if (ret != ESP_OK) return ret;
    if (!valid) return ESP_ERR_INVALID_STATE;
    if (alarm.day < 1U || alarm.hour > 23U || alarm.minute > 59U || alarm.second > 59U) {
        return ESP_ERR_INVALID_ARG;
    }

    // 同月日期已过则顺延一个月（跨年由月份归一化处理）。
    const int64_t now_seconds = datetime_seconds(now);
    for (int step = 0; step <= 1; ++step) {
        int year = static_cast<int>(now.year);
        int month = static_cast<int>(now.month) + step;
        if (month > 12) {
            month -= 12;
            ++year;
        }
        const uint8_t month_days = days_in_month(static_cast<uint16_t>(year), static_cast<uint8_t>(month));
        if (alarm.day > month_days) continue;

        Pcf85063DateTime candidate = now;
        candidate.year = static_cast<uint16_t>(year);
        candidate.month = static_cast<uint8_t>(month);
        candidate.day = alarm.day;
        candidate.hour = alarm.hour;
        candidate.minute = alarm.minute;
        candidate.second = alarm.second;
        const int64_t seconds = datetime_seconds(candidate);
        if (seconds > now_seconds) {
            *out_target = candidate;
            *out_epoch = seconds;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t clock_service_prepare_power_off()
{
    if (g_wake.mode == ClockWakeMode::Disabled) {
        const esp_err_t clear_ret = pcf85063_disable_alarm();
        if (clear_ret != ESP_OK) {
            ESP_LOGW(TAG, "普通关机时清理旧RTC Alarm失败：%s；不阻塞用户关机",
                esp_err_to_name(clear_ret));
        }
        return ESP_OK;
    }
    Pcf85063DateTime next = {};
    esp_err_t ret = clock_service_get_next_wake(&next);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "计算下一次定时开机失败：%s", esp_err_to_name(ret));
        return ret;
    }
    ret = pcf85063_set_alarm(&next);
    if (ret != ESP_OK) ESP_LOGE(TAG, "武装RTC定时开机失败：%s", esp_err_to_name(ret));
    return ret;
}

void clock_service_abort_power_off()
{
    const esp_err_t ret = pcf85063_disable_alarm();
    if (ret != ESP_OK) ESP_LOGW(TAG, "取消RTC Alarm失败：%s", esp_err_to_name(ret));
}

const char *clock_service_wake_mode_name(ClockWakeMode mode)
{
    switch (mode) {
        case ClockWakeMode::Disabled: return "关闭";
        case ClockWakeMode::Once: return "单次";
        case ClockWakeMode::Weekdays: return "工作日";
        case ClockWakeMode::Custom: return "自定义";
        default: return "未知";
    }
}

void clock_service_update()
{
    if (g_ready) update_ntp();
}

esp_err_t clock_service_request_ntp_sync()
{
    if (!g_ready) return ESP_ERR_INVALID_STATE;
    WifiServiceSnapshot wifi = {};
    if (!wifi_service_get_snapshot(&wifi) || !wifi.connected) return ESP_ERR_INVALID_STATE;
    if (g_ntp_running) return ESP_ERR_INVALID_STATE;
    g_ntp_pending = true;
    return ESP_OK;
}

esp_err_t clock_service_set_ntp_server(const char *server)
{
    if (!g_ready) return ESP_ERR_INVALID_STATE;
    if (!ntp_server_valid(server)) return ESP_ERR_INVALID_ARG;
    if (g_ntp_running) return ESP_ERR_INVALID_STATE;
    if (strcmp(g_ntp_server, server) == 0) return ESP_OK;

    char previous[CLOCK_NTP_SERVER_MAX] = {};
    snprintf(previous, sizeof(previous), "%s", g_ntp_server);
    snprintf(g_ntp_server, sizeof(g_ntp_server), "%s", server);
    const esp_err_t ret = save_config();
    if (ret != ESP_OK) {
        snprintf(g_ntp_server, sizeof(g_ntp_server), "%s", previous);
        return ret;
    }
    g_ntp_state = ClockNtpState::Idle;
    g_ntp_last_error = ESP_OK;
    return ESP_OK;
}

void clock_service_get_ntp_snapshot(ClockNtpSnapshot *out_snapshot)
{
    if (out_snapshot == nullptr) return;
    *out_snapshot = {};
    out_snapshot->state = g_ntp_state;
    out_snapshot->last_error = g_ntp_last_error;
    snprintf(out_snapshot->server, sizeof(out_snapshot->server), "%s", g_ntp_server);
}

const char *clock_service_ntp_state_name(ClockNtpState state)
{
    switch (state) {
        case ClockNtpState::Idle: return "尚未对时";
        case ClockNtpState::Syncing: return "正在对时";
        case ClockNtpState::Success: return "对时成功";
        case ClockNtpState::Failed: return "对时失败";
        default: return "未知";
    }
}
