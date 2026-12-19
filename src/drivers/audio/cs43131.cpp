#include "cs43131.h"
#include <stddef.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "board_pins.h"
#include "i2c_bus.h"
#include "../../audio/audio_rate_profile.h"

namespace {
static const char *TAG = "DAC";
struct DacDevice {
    uint8_t address;
    uint8_t asp_phase;
    i2c_master_dev_handle_t handle;
    uint8_t revision;
    uint8_t subrevision;
};
static DacDevice g_dacs[] = {
    {FAKEPOD_ADDR_CS43131_LEFT, 0x07, nullptr, 0, 0},
    {FAKEPOD_ADDR_CS43131_RIGHT, 0x0F, nullptr, 0, 0},
};
static bool g_ready = false;
static bool g_fault_latched = false;

static constexpr uint32_t REG_DEVICE_ID_AB = 0x010000;
static constexpr uint32_t REG_DEVICE_ID_CD = 0x010001;
static constexpr uint32_t REG_DEVICE_ID_E = 0x010002;
static constexpr uint32_t REG_REVISION_ID = 0x010004;
static constexpr uint32_t REG_SUBREVISION_ID = 0x010005;
static constexpr uint32_t REG_SYSTEM_CLOCKING = 0x010006;
static constexpr uint32_t REG_POWER_DOWN = 0x020000;
static constexpr uint32_t REG_ASP_SAMPLE_RATE = 0x01000B;
static constexpr uint32_t REG_ASP_SAMPLE_BITS = 0x01000C;
static constexpr uint32_t REG_ASP_N_LSB = 0x040010;
static constexpr uint32_t REG_ASP_N_MSB = 0x040011;
static constexpr uint32_t REG_ASP_M_LSB = 0x040012;
static constexpr uint32_t REG_ASP_M_MSB = 0x040013;
static constexpr uint32_t REG_ASP_LCHI_LSB = 0x040014;
static constexpr uint32_t REG_ASP_LCHI_MSB = 0x040015;
static constexpr uint32_t REG_ASP_LCPR_LSB = 0x040016;
static constexpr uint32_t REG_ASP_LCPR_MSB = 0x040017;
static constexpr uint32_t REG_ASP_CLOCK_CONFIG = 0x040018;
static constexpr uint32_t REG_ASP_FRAME_CONFIG = 0x040019;
static constexpr uint32_t REG_ASP_CH1_LOCATION = 0x050000;
static constexpr uint32_t REG_ASP_CH2_LOCATION = 0x050001;
static constexpr uint32_t REG_ASP_CH1_SIZE_ENABLE = 0x05000A;
static constexpr uint32_t REG_ASP_CH2_SIZE_ENABLE = 0x05000B;
static constexpr uint32_t REG_INTERRUPT_STATUS_1 = 0x0F0000;
static constexpr uint32_t REG_INTERRUPT_STATUS_2 = 0x0F0001;
static constexpr uint32_t REG_INTERRUPT_MASK_1 = 0x0F0010;
static constexpr uint32_t REG_INTERRUPT_MASK_2 = 0x0F0011;
static constexpr uint32_t REG_HP_OUTPUT_CONTROL = 0x080000;
static constexpr uint32_t REG_POP_FREE_POWER_UP_2 = 0x080032;
static constexpr uint32_t REG_PCM_FILTER_OPTION = 0x090000;
static constexpr uint32_t REG_PCM_VOLUME_B = 0x090001;
static constexpr uint32_t REG_PCM_VOLUME_A = 0x090002;
static constexpr uint32_t REG_PCM_PATH_CONTROL_1 = 0x090003;
static constexpr uint32_t REG_PCM_PATH_CONTROL_2 = 0x090004;
static constexpr uint32_t REG_CLASS_H_CONTROL = 0x0B0000;
static constexpr uint32_t REG_POP_FREE_POWER_UP_1 = 0x010010;


static constexpr uint8_t PDN_HP = 0x10;
static constexpr uint8_t PDN_ASP = 0x40;
static constexpr uint8_t PDN_XTAL = 0x08;
static constexpr uint8_t PCM_MUTED = 0xEF;
static constexpr uint8_t PCM_UNMUTED = 0xEC;
static constexpr int I2C_TIMEOUT_MS = 100;

struct RegValue { uint32_t reg; uint8_t value; };

// DS1155F2 §5.12.1: enable mono differential. Both internal PCM channels
// select the same ASP active phase (Ex. 5-10); do NOT add a PCM invert/swap.
static constexpr RegValue kMonoDifferential[] = {
    {0x180009,0x2F},{0x18000A,0xB4},{0x18000B,0x25},{0x18000C,0x80},
    {0x18000F,0x55},{0x180010,0xFA},{0x180019,0x2F},{0x18001A,0xB4},
    {0x18001B,0x25},{0x18001C,0x80},{0x18001F,0x4E},{0x180020,0xFD},
    {0x180029,0x2F},{0x18002A,0xB4},{0x18002B,0x25},{0x18002C,0x80},
    {0x18002F,0x7C},{0x180030,0xFD},{0x180039,0x2F},{0x18003A,0xB4},
    {0x18003B,0x25},{0x18003C,0x80},{0x18003F,0x52},{0x180040,0xFE},
};

static void wait_min_ms(uint32_t ms)
{
    // Round up AND account for the phase of the first tick (100Hz RTOS).
    vTaskDelay((ms + portTICK_PERIOD_MS - 1U) / portTICK_PERIOD_MS + 1U);
}

static esp_err_t read_one(const DacDevice &dac, uint32_t address, uint8_t *value)
{
    if (!dac.handle || !value || address > 0xFFFFFFU) return ESP_ERR_INVALID_ARG;
    uint8_t preamble[] = {
        uint8_t(address >> 16), uint8_t(address >> 8), uint8_t(address), 0,
    };
    esp_err_t ret = i2c_master_transmit(dac.handle, preamble, sizeof(preamble), I2C_TIMEOUT_MS);
    if (ret == ESP_OK) ret = i2c_master_receive(dac.handle, value, 1, I2C_TIMEOUT_MS);
    if (ret != ESP_OK) ESP_LOGE(TAG, "DAC 0x%02X read 0x%06lX: %s",
        dac.address, static_cast<unsigned long>(address), esp_err_to_name(ret));
    return ret;
}

static esp_err_t write_one(const DacDevice &dac, uint32_t address, uint8_t value)
{
    if (!dac.handle || address > 0xFFFFFFU) return ESP_ERR_INVALID_ARG;
    uint8_t data[] = {
        uint8_t(address >> 16), uint8_t(address >> 8), uint8_t(address), 0, value,
    };
    const esp_err_t ret = i2c_master_transmit(dac.handle, data, sizeof(data), I2C_TIMEOUT_MS);
    if (ret != ESP_OK) ESP_LOGE(TAG, "DAC 0x%02X write 0x%06lX: %s",
        dac.address, static_cast<unsigned long>(address), esp_err_to_name(ret));
    return ret;
}

// Never continue with a partially programmed balanced pair. Best-effort
// mute each chip, then assert the common hardware reset even if I2C is broken.
// Latch until reboot: the AudioTask's ordinary teardown must not re-enable it.
static esp_err_t fail_pair(esp_err_t ret)
{
    if (ret == ESP_OK) ret = ESP_FAIL;
    if (!g_fault_latched) {
        ESP_LOGE(TAG, "双DAC故障，锁定输出并拉低共用RESET: %s", esp_err_to_name(ret));
        for (auto &dac : g_dacs) {
            if (dac.handle) (void)write_one(dac, REG_PCM_PATH_CONTROL_1, PCM_MUTED);
        }
        (void)gpio_set_level(static_cast<gpio_num_t>(FAKEPOD_DAC_RST), 0);
    }
    g_fault_latched = true;
    g_ready = false;
    return ret;
}

static esp_err_t write_pair(uint32_t reg, uint8_t value)
{
    if (!g_ready) return ESP_ERR_INVALID_STATE;
    for (auto &dac : g_dacs) {
        const esp_err_t ret = write_one(dac, reg, value);
        if (ret != ESP_OK) return fail_pair(ret);
    }
    return ESP_OK;
}

static esp_err_t read_pair(uint32_t reg, uint8_t (&values)[2])
{
    if (!g_ready) return ESP_ERR_INVALID_STATE;
    for (unsigned i = 0; i < 2; ++i) {
        const esp_err_t ret = read_one(g_dacs[i], reg, &values[i]);
        if (ret != ESP_OK) return fail_pair(ret);
    }
    return ESP_OK;
}

static esp_err_t read_common(uint32_t reg, uint8_t *value)
{
    if (!value) return ESP_ERR_INVALID_ARG;
    uint8_t values[2] = {};
    esp_err_t ret = read_pair(reg, values);
    if (ret != ESP_OK) return ret;
    if (values[0] != values[1]) {
        ESP_LOGE(TAG, "双DAC控制状态不一致 reg=0x%06lX L=0x%02X R=0x%02X",
            static_cast<unsigned long>(reg), values[0], values[1]);
        return fail_pair(ESP_ERR_INVALID_STATE);
    }
    *value = values[0];
    return ESP_OK;
}

template<size_t N>
static esp_err_t write_sequence(const RegValue (&seq)[N])
{
    for (const auto &entry : seq) {
        const esp_err_t ret = write_pair(entry.reg, entry.value);
        if (ret != ESP_OK) return ret;
    }
    return ESP_OK;
}

static bool profile_value(Cs43131OutputProfile profile, uint8_t *hp)
{
    if (!hp) return false;
    switch (profile) {
        case Cs43131OutputProfile::NormalHeadphones: *hp = 0x00; return true;
        case Cs43131OutputProfile::HighImpedance: *hp = 0x10; return true;
        default: return false; // No 4V line-out/high-voltage path on this board.
    }
}

static esp_err_t apply_profile(Cs43131OutputProfile profile)
{
    uint8_t hp = 0;
    if (!profile_value(profile, &hp)) return ESP_ERR_INVALID_ARG;
    esp_err_t ret = write_pair(REG_CLASS_H_CONTROL, 0x1C); // HV_EN=0
    if (ret == ESP_OK) ret = write_pair(REG_HP_OUTPUT_CONTROL, hp);
    return ret;
}

static esp_err_t power_up_hp(uint8_t power)
{
    // DS1155F2 Ex. 5-5. Pair writes occur before the single shared settling wait.
    const RegValue pre[] = {{REG_POP_FREE_POWER_UP_1,0x99},{REG_POP_FREE_POWER_UP_2,0x20}};
    esp_err_t ret = write_sequence(pre);
    if (ret == ESP_OK) ret = write_pair(REG_POWER_DOWN, uint8_t(power & ~PDN_ASP));
    if (ret == ESP_OK) ret = write_pair(REG_POWER_DOWN, uint8_t(power & ~(PDN_ASP | PDN_HP)));
    if (ret != ESP_OK) return ret;
    wait_min_ms(12);
    const RegValue post[] = {{REG_POP_FREE_POWER_UP_2,0},{REG_POP_FREE_POWER_UP_1,0}};
    return write_sequence(post);
}

static esp_err_t power_down_hp_only()
{
    uint8_t power = 0;
    esp_err_t ret = read_common(REG_POWER_DOWN, &power);
    if (ret != ESP_OK || (power & PDN_HP)) return ret;
    uint8_t masks[2] = {};
    ret = read_pair(REG_INTERRUPT_MASK_1, masks);
    if (ret != ESP_OK) return ret;
    for (unsigned i=0; i<2; ++i) {
        ret = write_one(g_dacs[i], REG_INTERRUPT_MASK_1, uint8_t(masks[i] & 0xFE));
        if (ret != ESP_OK) return fail_pair(ret);
    }
    uint8_t status[2] = {};
    ret = read_pair(REG_INTERRUPT_STATUS_1, status); // clear sticky per device
    if (ret == ESP_OK) ret = write_pair(REG_POWER_DOWN, uint8_t(power | PDN_HP));
    if (ret != ESP_OK) return ret;
    bool done[2] = {};
    const TickType_t start = xTaskGetTickCount();
    do {
        vTaskDelay(1);
        ret = read_pair(REG_INTERRUPT_STATUS_1, status);
        if (ret != ESP_OK) return ret;
        for (unsigned i=0; i<2; ++i) done[i] = done[i] || ((status[i] & 1U) != 0U);
        if (done[0] && done[1]) return ESP_OK;
    } while (xTaskGetTickCount() - start < pdMS_TO_TICKS(100));
    ESP_LOGE(TAG, "PDN_DONE timeout L=%d R=%d", done[0], done[1]);
    return fail_pair(ESP_ERR_TIMEOUT);
}
} // namespace

esp_err_t cs43131_init()
{
    if (g_ready) return ESP_OK;
    if (g_fault_latched) return ESP_ERR_INVALID_STATE;
    gpio_config_t config = {};
    config.pin_bit_mask = 1ULL << FAKEPOD_DAC_RST;
    config.mode = GPIO_MODE_OUTPUT;
    esp_err_t ret = gpio_config(&config);
    if (ret != ESP_OK) return ret;
    ret = gpio_set_level(static_cast<gpio_num_t>(FAKEPOD_DAC_RST), 0);
    if (ret != ESP_OK) return ret;
    ret = i2c_bus_init_secondary();
    if (ret != ESP_OK) return fail_pair(ret);
    wait_min_ms(2);
    ret = gpio_set_level(static_cast<gpio_num_t>(FAKEPOD_DAC_RST), 1);
    if (ret != ESP_OK) return fail_pair(ret);
    wait_min_ms(3);
    for (auto &dac : g_dacs) {
        ret = i2c_bus_probe_address_secondary(dac.address, 20);
        if (ret == ESP_OK) ret = i2c_bus_add_device_secondary(dac.address, &dac.handle);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "必需DAC未响应: 0x%02X", dac.address);
            return fail_pair(ret);
        }
        uint8_t id[3] = {};
        ret = read_one(dac, REG_DEVICE_ID_AB, &id[0]);
        if (ret == ESP_OK) ret = read_one(dac, REG_DEVICE_ID_CD, &id[1]);
        if (ret == ESP_OK) ret = read_one(dac, REG_DEVICE_ID_E, &id[2]);
        if (ret != ESP_OK) return fail_pair(ret);
        if (id[0] != 0x43 || id[1] != 0x13 || id[2] != 0x10) return fail_pair(ESP_ERR_NOT_FOUND);
        ret = read_one(dac, REG_REVISION_ID, &dac.revision);
        if (ret == ESP_OK) ret = read_one(dac, REG_SUBREVISION_ID, &dac.subrevision);
        if (ret != ESP_OK) return fail_pair(ret);
        ESP_LOGI(TAG, "DAC 0x%02X ID=431310 rev=%02X.%02X ASP_phase=%02X",
            dac.address, dac.revision, dac.subrevision, dac.asp_phase);
    }
    g_ready = true;
    ret = write_pair(REG_POWER_DOWN, 0xFE);
    if (ret != ESP_OK) return ret;
    ESP_LOGI(TAG, "双CS43131 ready: external MCLK=24576000 Hz, 4.4mm balanced, HP off");
    return ESP_OK;
}

esp_err_t cs43131_read_reg(uint32_t address, uint8_t *value)
{
    // Common registers only; sticky statuses use independent read_pair below.
    return read_common(address, value);
}

esp_err_t cs43131_write_reg(uint32_t address, uint8_t value)
{
    if (address > 0xFFFFFFU) return ESP_ERR_INVALID_ARG;
    return write_pair(address, value);
}

esp_err_t cs43131_prepare_pcm_playback_32bit(uint32_t sample_rate_hz)
{
    if (!g_ready) return ESP_ERR_INVALID_STATE;
    AudioRateProfile profile = {};
    if (!audio_rate_profile_get(sample_rate_hz, &profile)) return ESP_ERR_NOT_SUPPORTED;
    // Oscillator is external, always powered. PDN_XTAL stays set; never wait
    // for crystal startup. Direct MCLK_INT=24.576 MHz (§4.6, Table 4-3).
    esp_err_t ret = write_pair(REG_POWER_DOWN, 0xFE);
    if (ret == ESP_OK) ret = write_pair(REG_SYSTEM_CLOCKING, 0x00);
    if (ret != ESP_OK) return ret;
    esp_rom_delay_us(150);
    const RegValue config[] = {
        {REG_ASP_SAMPLE_RATE, profile.cs43131_asp_sprate},
        {REG_ASP_SAMPLE_BITS,0x04},
        {REG_ASP_N_LSB,0x01},{REG_ASP_N_MSB,0},
        {REG_ASP_M_LSB,0x08},{REG_ASP_M_MSB,0},
        {REG_ASP_LCHI_LSB,0x1F},{REG_ASP_LCHI_MSB,0},
        {REG_ASP_LCPR_LSB,0x3F},{REG_ASP_LCPR_MSB,0},
        {REG_ASP_CLOCK_CONFIG,0x0C},{REG_ASP_FRAME_CONFIG,0x0A},
        {REG_ASP_CH1_LOCATION,0},{REG_ASP_CH2_LOCATION,0},
        {REG_INTERRUPT_MASK_2,0x07},
        {REG_PCM_PATH_CONTROL_1,PCM_MUTED},{REG_PCM_PATH_CONTROL_2,0},
    };
    ret = write_sequence(config);
    if (ret != ESP_OK) return ret;
    for (auto &dac : g_dacs) {
        ret = write_one(dac, REG_ASP_CH1_SIZE_ENABLE, dac.asp_phase);
        if (ret == ESP_OK) ret = write_one(dac, REG_ASP_CH2_SIZE_ENABLE, dac.asp_phase);
        if (ret != ESP_OK) return fail_pair(ret);
    }
    ret = write_sequence(kMonoDifferential);
    if (ret == ESP_OK) ESP_LOGI(TAG, "双DAC ASP: %luHz L=07/07 R=0F/0F, mono differential",
        static_cast<unsigned long>(sample_rate_hz));
    return ret;
}

esp_err_t cs43131_enable_asp_input()
{
    uint8_t power = 0;
    esp_err_t ret = read_common(REG_POWER_DOWN, &power);
    if (ret == ESP_OK) ret = write_pair(REG_POWER_DOWN, uint8_t((power & ~PDN_ASP) | PDN_HP | PDN_XTAL));
    return ret;
}

esp_err_t cs43131_read_asp_status(uint8_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    uint8_t values[2] = {};
    esp_err_t ret = read_pair(REG_INTERRUPT_STATUS_2, values);
    if (ret == ESP_OK) {
        *status = uint8_t(values[0] | values[1]);
        if (*status & 0xF8U) ESP_LOGW(TAG, "双DAC ASP status: L=%02X R=%02X", values[0], values[1]);
    }
    return ret;
}

esp_err_t cs43131_prepare_headphone_playback(Cs43131OutputProfile profile)
{
    if (!g_ready) return ESP_ERR_INVALID_STATE;
    uint8_t power = 0;
    esp_err_t ret = read_common(REG_POWER_DOWN, &power);
    if (ret != ESP_OK) return ret;
    if (!(power & PDN_HP) || (power & PDN_ASP)) return fail_pair(ESP_ERR_INVALID_STATE);
    const RegValue config[] = {
        {REG_PCM_FILTER_OPTION,0x02},
        {REG_PCM_VOLUME_B,0x28},{REG_PCM_VOLUME_A,0x28},
        {REG_PCM_PATH_CONTROL_1,PCM_MUTED},{REG_PCM_PATH_CONTROL_2,0},
    };
    ret = write_sequence(config);
    if (ret == ESP_OK) ret = apply_profile(profile);
    if (ret == ESP_OK) ret = power_up_hp(power);
    return ret;
}

esp_err_t cs43131_switch_headphone_output_profile(Cs43131OutputProfile profile)
{
    uint8_t hp = 0;
    if (!profile_value(profile, &hp)) return ESP_ERR_INVALID_ARG;
    uint8_t path = 0, power = 0;
    esp_err_t ret = read_common(REG_PCM_PATH_CONTROL_1, &path);
    if (ret != ESP_OK) return ret;
    if ((path & 3U) != 3U) return ESP_ERR_INVALID_STATE; // caller must mute both
    ret = read_common(REG_POWER_DOWN, &power);
    if (ret != ESP_OK) return ret;
    if (power & PDN_HP) return apply_profile(profile);
    ret = power_down_hp_only();
    if (ret == ESP_OK) ret = apply_profile(profile);
    if (ret == ESP_OK) ret = power_up_hp(uint8_t(power | PDN_HP));
    return ret;
}

esp_err_t cs43131_get_pcm_mute(bool *muted)
{
    if (!muted) return ESP_ERR_INVALID_ARG;
    uint8_t path = 0;
    const esp_err_t ret = read_common(REG_PCM_PATH_CONTROL_1, &path);
    if (ret == ESP_OK) *muted = (path & 3U) != 0;
    return ret;
}

esp_err_t cs43131_set_pcm_volume_attenuation(uint8_t half_db_steps)
{
    if (half_db_steps > 254U) return ESP_ERR_INVALID_ARG;
    // PCM_VOL_BEQA=1 in PCM_PATH_CONTROL_1, so A controls both internal
    // legs. Write B as well for consistent register contents.
    esp_err_t ret = write_pair(REG_PCM_VOLUME_B, half_db_steps);
    if (ret == ESP_OK) ret = write_pair(REG_PCM_VOLUME_A, half_db_steps);
    return ret;
}

esp_err_t cs43131_set_pcm_mute(bool mute)
{
    return write_pair(REG_PCM_PATH_CONTROL_1, mute ? PCM_MUTED : PCM_UNMUTED);
}

esp_err_t cs43131_power_down_headphone_playback()
{
    esp_err_t ret = power_down_hp_only();
    uint8_t power = 0;
    if (ret == ESP_OK) ret = read_common(REG_POWER_DOWN, &power);
    if (ret == ESP_OK) ret = write_pair(REG_POWER_DOWN, uint8_t(power | PDN_ASP | PDN_XTAL));
    return ret;
}

esp_err_t cs43131_finish_pcm_playback()
{
    uint8_t power = 0;
    esp_err_t ret = power_down_hp_only(); // also safe after partial startup
    if (ret == ESP_OK) ret = read_common(REG_POWER_DOWN, &power);
    if (ret == ESP_OK) ret = write_pair(REG_POWER_DOWN, uint8_t(power | PDN_HP | PDN_ASP | PDN_XTAL));
    if (ret == ESP_OK) ret = write_pair(REG_SYSTEM_CLOCKING, 0x06); // RCO standby
    if (ret == ESP_OK) esp_rom_delay_us(150);
    return ret;
}

bool cs43131_is_ready() { return g_ready; }
uint8_t cs43131_get_revision() { return g_dacs[0].revision; }
uint8_t cs43131_get_subrevision() { return g_dacs[0].subrevision; }
