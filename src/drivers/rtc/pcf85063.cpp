#include "pcf85063.h"

#include <string.h>

#include "board_pins.h"
#include "esp_log.h"
#include "i2c_bus.h"

static const char *TAG = "RTC";

static i2c_master_dev_handle_t g_device = nullptr;
static bool g_ready = false;

static constexpr uint8_t REG_CONTROL1 = 0x00;
static constexpr uint8_t REG_CONTROL2 = 0x01;
static constexpr uint8_t REG_SECONDS = 0x04;
static constexpr uint8_t REG_ALARM_SECONDS = 0x0B;
static constexpr uint8_t CONTROL1_STOP = 0x20;
static constexpr uint8_t CONTROL1_12H = 0x08;
static constexpr uint8_t CONTROL2_AIE = 0x80;
static constexpr uint8_t CONTROL2_AF = 0x40;
static constexpr uint8_t ALARM_DISABLE_FIELD = 0x80;
static constexpr uint8_t SECONDS_OS = 0x80;
static constexpr size_t DATETIME_SIZE = 7;
static constexpr size_t ALARM_SIZE = 5;

static uint8_t bcd_to_dec(uint8_t value)
{
    return static_cast<uint8_t>(((value >> 4U) * 10U) + (value & 0x0FU));
}

static uint8_t dec_to_bcd(uint8_t value)
{
    return static_cast<uint8_t>(((value / 10U) << 4U) | (value % 10U));
}

static uint8_t days_in_month(uint16_t year, uint8_t month)
{
    static constexpr uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 0U || month > 12U) return 0U;
    if (month == 2U && ((year % 4U) == 0U)) return 29U;
    return days[month - 1U];
}

static uint8_t weekday_for_date(uint16_t year, uint8_t month, uint8_t day)
{
    static constexpr uint8_t offsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    uint16_t adjusted_year = year;
    if (month < 3U) --adjusted_year;
    return static_cast<uint8_t>((adjusted_year + adjusted_year / 4U - adjusted_year / 100U +
        adjusted_year / 400U + offsets[month - 1U] + day) % 7U);
}

static bool datetime_is_valid(const Pcf85063DateTime &time)
{
    return time.year >= 2000U && time.year <= 2099U && time.second <= 59U &&
        time.minute <= 59U && time.hour <= 23U && time.day >= 1U &&
        time.day <= days_in_month(time.year, time.month);
}

static Pcf85063DateTime build_datetime()
{
    static constexpr char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *month_pos = strstr(months, __DATE__);
    Pcf85063DateTime time = {};
    time.year = static_cast<uint16_t>((__DATE__[7] - '0') * 1000 + (__DATE__[8] - '0') * 100 +
        (__DATE__[9] - '0') * 10 + (__DATE__[10] - '0'));
    time.month = month_pos != nullptr ? static_cast<uint8_t>((month_pos - months) / 3 + 1) : 1U;
    time.day = static_cast<uint8_t>((__DATE__[4] == ' ' ? 0 : (__DATE__[4] - '0') * 10) +
        (__DATE__[5] - '0'));
    time.hour = static_cast<uint8_t>((__TIME__[0] - '0') * 10 + (__TIME__[1] - '0'));
    time.minute = static_cast<uint8_t>((__TIME__[3] - '0') * 10 + (__TIME__[4] - '0'));
    time.second = static_cast<uint8_t>((__TIME__[6] - '0') * 10 + (__TIME__[7] - '0'));
    return time;
}

bool pcf85063_is_ready()
{
    return g_ready;
}

esp_err_t pcf85063_get_datetime(Pcf85063DateTime *out_time, bool *out_valid)
{
    if (out_time == nullptr || out_valid == nullptr) return ESP_ERR_INVALID_ARG;
    memset(out_time, 0, sizeof(*out_time));
    *out_valid = false;
    if (!g_ready || g_device == nullptr) return ESP_ERR_INVALID_STATE;

    uint8_t data[DATETIME_SIZE] = {};
    const esp_err_t ret = i2c_bus_read_bytes(g_device, REG_SECONDS, data, sizeof(data));
    if (ret != ESP_OK) return ret;

    out_time->second = bcd_to_dec(data[0] & 0x7FU);
    out_time->minute = bcd_to_dec(data[1] & 0x7FU);
    out_time->hour = bcd_to_dec(data[2] & 0x3FU);
    out_time->day = bcd_to_dec(data[3] & 0x3FU);
    out_time->weekday = data[4] & 0x07U;
    out_time->month = bcd_to_dec(data[5] & 0x1FU);
    out_time->year = static_cast<uint16_t>(2000U + bcd_to_dec(data[6]));

    *out_valid = (data[0] & SECONDS_OS) == 0U && datetime_is_valid(*out_time);
    return ESP_OK;
}

esp_err_t pcf85063_set_datetime(const Pcf85063DateTime *time)
{
    if (time == nullptr || !datetime_is_valid(*time)) return ESP_ERR_INVALID_ARG;
    if (!g_ready || g_device == nullptr) return ESP_ERR_INVALID_STATE;

    uint8_t control1 = 0U;
    esp_err_t ret = i2c_bus_read_reg8(g_device, REG_CONTROL1, &control1);
    if (ret != ESP_OK) return ret;
    ret = i2c_bus_write_reg8(g_device, REG_CONTROL1, control1 | CONTROL1_STOP);
    if (ret != ESP_OK) return ret;

    const uint8_t values[DATETIME_SIZE] = {
        dec_to_bcd(time->second), dec_to_bcd(time->minute), dec_to_bcd(time->hour),
        dec_to_bcd(time->day), weekday_for_date(time->year, time->month, time->day),
        dec_to_bcd(time->month),
        dec_to_bcd(static_cast<uint8_t>(time->year - 2000U))
    };
    for (size_t i = 0; i < DATETIME_SIZE; ++i) {
        ret = i2c_bus_write_reg8(g_device, static_cast<uint8_t>(REG_SECONDS + i), values[i]);
        if (ret != ESP_OK) return ret;
    }
    return i2c_bus_write_reg8(
        g_device, REG_CONTROL1, control1 & ~(CONTROL1_STOP | CONTROL1_12H));
}

esp_err_t pcf85063_get_alarm_status(Pcf85063AlarmStatus *out_status)
{
    if (out_status == nullptr) return ESP_ERR_INVALID_ARG;
    *out_status = {};
    if (!g_ready || g_device == nullptr) return ESP_ERR_INVALID_STATE;

    const esp_err_t ret = i2c_bus_read_reg8(g_device, REG_CONTROL2, &out_status->control2);
    if (ret != ESP_OK) return ret;
    out_status->enabled = (out_status->control2 & CONTROL2_AIE) != 0U;
    out_status->flagged = (out_status->control2 & CONTROL2_AF) != 0U;
    return ESP_OK;
}

esp_err_t pcf85063_disable_alarm()
{
    if (!g_ready || g_device == nullptr) return ESP_ERR_INVALID_STATE;
    uint8_t control2 = 0U;
    esp_err_t ret = i2c_bus_read_reg8(g_device, REG_CONTROL2, &control2);
    if (ret != ESP_OK) return ret;
    // AF/TF 写 0 清除、写 1 保持；这里只清 AF，不影响定时器 TF。
    ret = i2c_bus_write_reg8(
        g_device, REG_CONTROL2, control2 & ~(CONTROL2_AIE | CONTROL2_AF));
    if (ret != ESP_OK) return ret;

    Pcf85063AlarmStatus status = {};
    ret = pcf85063_get_alarm_status(&status);
    if (ret != ESP_OK) return ret;
    return !status.enabled && !status.flagged ? ESP_OK : ESP_FAIL;
}

esp_err_t pcf85063_set_alarm(const Pcf85063DateTime *time)
{
    if (time == nullptr || !datetime_is_valid(*time)) return ESP_ERR_INVALID_ARG;
    if (!g_ready || g_device == nullptr) return ESP_ERR_INVALID_STATE;

    uint8_t control2 = 0U;
    esp_err_t ret = i2c_bus_read_reg8(g_device, REG_CONTROL2, &control2);
    if (ret != ESP_OK) return ret;
    ret = i2c_bus_write_reg8(
        g_device, REG_CONTROL2, control2 & ~(CONTROL2_AIE | CONTROL2_AF));
    if (ret != ESP_OK) return ret;

    const uint8_t values[ALARM_SIZE] = {
        dec_to_bcd(time->second), dec_to_bcd(time->minute), dec_to_bcd(time->hour),
        dec_to_bcd(time->day), ALARM_DISABLE_FIELD
    };
    for (size_t i = 0; i < ALARM_SIZE; ++i) {
        ret = i2c_bus_write_reg8(
            g_device, static_cast<uint8_t>(REG_ALARM_SECONDS + i), values[i]);
        if (ret != ESP_OK) return ret;
    }

    uint8_t verify[ALARM_SIZE] = {};
    ret = i2c_bus_read_bytes(g_device, REG_ALARM_SECONDS, verify, sizeof(verify));
    if (ret != ESP_OK) return ret;
    if (memcmp(values, verify, sizeof(values)) != 0) {
        ESP_LOGE(TAG, "RTC Alarm 回读不一致");
        return ESP_FAIL;
    }

    ret = i2c_bus_write_reg8(g_device, REG_CONTROL2, (control2 & ~CONTROL2_AF) | CONTROL2_AIE);
    if (ret != ESP_OK) return ret;
    Pcf85063AlarmStatus status = {};
    ret = pcf85063_get_alarm_status(&status);
    if (ret != ESP_OK) return ret;
    if (!status.enabled) return ESP_FAIL;

    ESP_LOGI(TAG, "RTC Alarm 已武装：%04u-%02u-%02u %02u:%02u:%02u CONTROL2=0x%02X",
        time->year, time->month, time->day, time->hour, time->minute, time->second,
        status.control2);
    return ESP_OK;
}

esp_err_t pcf85063_get_alarm_time(Pcf85063DateTime *out_time)
{
    if (out_time == nullptr) return ESP_ERR_INVALID_ARG;
    *out_time = {};
    if (!g_ready || g_device == nullptr) return ESP_ERR_INVALID_STATE;

    uint8_t data[ALARM_SIZE] = {};
    const esp_err_t ret = i2c_bus_read_bytes(g_device, REG_ALARM_SECONDS, data, sizeof(data));
    if (ret != ESP_OK) return ret;

    out_time->second = bcd_to_dec(data[0] & 0x7FU);
    out_time->minute = bcd_to_dec(data[1] & 0x7FU);
    out_time->hour = bcd_to_dec(data[2] & 0x3FU);
    out_time->day = bcd_to_dec(data[3] & 0x3FU);
    return ESP_OK;
}

esp_err_t pcf85063_init(){
    if (g_ready) return ESP_OK;

    esp_err_t ret = i2c_bus_add_device(FAKEPOD_ADDR_PCF85063, &g_device);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "注册 PCF85063 失败：%s", esp_err_to_name(ret));
        return ret;
    }

    uint8_t control1 = 0U;
    ret = i2c_bus_read_reg8(g_device, REG_CONTROL1, &control1);
    if (ret == ESP_OK && (control1 & (CONTROL1_STOP | CONTROL1_12H)) != 0U) {
        ret = i2c_bus_write_reg8(
            g_device, REG_CONTROL1, control1 & ~(CONTROL1_STOP | CONTROL1_12H));
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "初始化 PCF85063 失败：%s", esp_err_to_name(ret));
        const esp_err_t cleanup_ret = i2c_bus_remove_device(&g_device);
        if (cleanup_ret != ESP_OK) {
            ESP_LOGW(TAG, "回滚 PCF85063 I2C 设备失败：%s", esp_err_to_name(cleanup_ret));
        }
        return ret;
    }

    g_ready = true;

    Pcf85063DateTime time = {};
    bool valid = false;
    ret = pcf85063_get_datetime(&time, &valid);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "读取 PCF85063 初始时间失败：%s", esp_err_to_name(ret));
    } else if (valid) {
        ESP_LOGI(TAG, "PCF85063 已就绪：%04u-%02u-%02u %02u:%02u:%02u",
            time.year, time.month, time.day, time.hour, time.minute, time.second);
    } else {
        const Pcf85063DateTime initial = build_datetime();
        ret = pcf85063_set_datetime(&initial);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "PCF85063 原时间无效，已写入编译时间：%04u-%02u-%02u %02u:%02u:%02u",
                initial.year, initial.month, initial.day,
                initial.hour, initial.minute, initial.second);
        } else {
            ESP_LOGW(TAG, "PCF85063 初始时间写入失败：%s；AOD 将显示 --:--:--",
                esp_err_to_name(ret));
        }
    }
    return ESP_OK;
}
