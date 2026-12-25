#include "pdm_mic.h"

#include "board_pins.h"
#include "driver/i2s_pdm.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "PDM麦克风";
static i2s_chan_handle_t g_rx = nullptr;
static bool g_started = false;

bool pdm_mic_is_started()
{
    return g_started;
}

esp_err_t pdm_mic_start()
{
    if (g_started) return ESP_OK;
    if (g_rx != nullptr) return ESP_ERR_INVALID_STATE;

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 256;
    esp_err_t ret = i2s_new_channel(&chan_cfg, nullptr, &g_rx);
    if (ret != ESP_OK) return ret;

    i2s_pdm_rx_config_t pdm_cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = static_cast<gpio_num_t>(FAKEPOD_PDM_CLK),
            .din = static_cast<gpio_num_t>(FAKEPOD_PDM_DATA),
            .invert_flags = {.clk_inv = false},
        },
    };
    ret = i2s_channel_init_pdm_rx_mode(g_rx, &pdm_cfg);
    if (ret == ESP_OK) ret = i2s_channel_enable(g_rx);
    if (ret != ESP_OK) {
        const esp_err_t cleanup_ret = i2s_del_channel(g_rx);
        if (cleanup_ret == ESP_OK) g_rx = nullptr;
        ESP_LOGW(TAG, "启动失败：%s", esp_err_to_name(ret));
        return ret;
    }

    g_started = true;
    ESP_LOGI(TAG, "PDM采集已启动：I2S0 16kHz PCM，CLK=GPIO%d DATA=GPIO%d",
        FAKEPOD_PDM_CLK, FAKEPOD_PDM_DATA);
    return ESP_OK;
}

esp_err_t pdm_mic_stop()
{
    g_started = false;
    if (g_rx == nullptr) return ESP_OK;
    const esp_err_t disable_ret = i2s_channel_disable(g_rx);
    const esp_err_t delete_ret = i2s_del_channel(g_rx);
    if (delete_ret == ESP_OK) g_rx = nullptr;
    return disable_ret != ESP_OK ? disable_ret : delete_ret;
}

esp_err_t pdm_mic_read(
    int16_t *samples, size_t capacity, size_t *sample_count, uint32_t timeout_ms)
{
    if (samples == nullptr || sample_count == nullptr || capacity == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    *sample_count = 0U;
    if (!g_started || g_rx == nullptr) return ESP_ERR_INVALID_STATE;

    size_t bytes_read = 0U;
    const esp_err_t ret = i2s_channel_read(
        g_rx, samples, capacity * sizeof(int16_t), &bytes_read, pdMS_TO_TICKS(timeout_ms));
    *sample_count = bytes_read / sizeof(int16_t);
    return ret;
}
