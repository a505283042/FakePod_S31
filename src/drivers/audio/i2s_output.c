#include "i2s_output.h"

#include <stddef.h>
#include <stdint.h>
#include "driver/i2s_std.h"
#include "esp_clk_tree.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

#include "board_pins.h"
#include "app_diag_config.h"
#if APP_DIAG_PCM_FEED
#include "esp_timer.h"
static int64_t g_perf_last_end, g_perf_window;
static uint32_t g_perf_gap_max, g_perf_write_max, g_perf_calls, g_perf_timeouts, g_perf_partial;
#endif
#include "../../audio/audio_rate_profile.h"

static const char *TAG = "I2S";
static i2s_chan_handle_t g_tx = NULL;
static bool g_started = false;
static uint32_t g_sample_rate_hz = 0;

#define I2S_FRAMES_PER_BLOCK 256
#define I2S_VIDEO_DMA_DESC_NUM 8U
#define I2S_NSF_DMA_DESC_NUM 16U
// 普通 Music 的 DMA 描述符数量由统一 Rate Profile 按采样率选择。
// NSF 单独保持 16×256，保留渲染与瀑布 SPI 争用时的既有余量；Video Exclusive 固定 8×256。
// R46.0.64 已完成 44.1/48kHz Music 8×256 实机验证；高采样率档位保持各自配置。
#define I2S_DMA_FRAME_NUM I2S_FRAMES_PER_BLOCK
#define I2S_SILENCE_FRAMES_PER_CHUNK 64U
#define I2S_MAX_ZERO_PROGRESS_TIMEOUTS 3

// 静音源不需要与 DMA 单描述符等长；64帧循环写即可，常驻 Internal 从2048B降到512B。
static uint32_t g_silence[I2S_SILENCE_FRAMES_PER_CHUNK * 2U] = {0};

// ESP32-S31 的 I2S_CLK_SRC_DEFAULT 是 XTAL(40MHz)，且驱动要求 sclk > 1.99 * mclk，
// mclk = 采样率 × 256。因此采样率超过约 78.4kHz 时 XTAL 必然报
// "sample rate is too large"。此时改用 APLL：APLL 由 I2S 驱动按 mclk 自动定频，
// 96k/176.4k/192k 分别只需 49.152/90.3168/98.304MHz，均在 125MHz 上限以内。
static bool i2s_output_should_use_apll(uint32_t sample_rate_hz, uint32_t *xtal_hz_out)
{
    const uint64_t mclk_hz = (uint64_t)sample_rate_hz * I2S_MCLK_MULTIPLE_256;
    uint32_t xtal_hz = 0;
    esp_err_t ret = esp_clk_tree_src_get_freq_hz(
        SOC_MOD_CLK_XTAL,
        ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED,
        &xtal_hz
    );
    if (ret != ESP_OK || xtal_hz == 0U) {
        // 查询失败时按 S31 的 40MHz 晶振经验值兜底。
        xtal_hz = 40000000U;
    }
    if (xtal_hz_out != NULL) {
        *xtal_hz_out = xtal_hz;
    }
    return (double)xtal_hz <= (double)mclk_hz * 1.99;
}

// Preserve the handle on cleanup failure: never start another channel over
// an unreleased one or treat a cleanup error as a recoverable DMA allocation error.
static esp_err_t i2s_output_cleanup_failed_start(esp_err_t original_error)
{
    if (g_tx == NULL) return original_error;
    const esp_err_t cleanup = i2s_del_channel(g_tx);
    if (cleanup != ESP_OK) {
        ESP_LOGE(TAG, "I2S_TX_CLEANUP_FAILED: start=%s cleanup=%s",
            esp_err_to_name(original_error), esp_err_to_name(cleanup));
        return ESP_ERR_INVALID_STATE;
    }
    g_tx = NULL;
    return original_error;
}

static esp_err_t i2s_output_create_channel(uint32_t sample_rate_hz, uint8_t dma_desc_override)
{
    if (g_started) {
        return g_sample_rate_hz == sample_rate_hz ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    // A prior failed cleanup must be resolved before any new channel creation.
    if (g_tx != NULL) return ESP_ERR_INVALID_STATE;
    AudioRateProfile rate_profile = {0};
    if (!audio_rate_profile_get(sample_rate_hz, &rate_profile)) {
        return ESP_ERR_NOT_SUPPORTED;
    }

#if APP_DIAG_AUDIO_POP
    ESP_LOGI(TAG, "正在初始化 I2S TX：%luHz / 32bit slot / 立体声 / Philips I2S",
        (unsigned long)sample_rate_hz);
    ESP_LOGI(TAG, "BCLK=GPIO%d LRCK=GPIO%d DOUT=GPIO%d，MCLK不从ESP32输出",
        FAKEPOD_I2S_BCLK, FAKEPOD_I2S_LRCK, FAKEPOD_I2S_DOUT);
#endif

    const uint8_t dma_desc_num = dma_desc_override != 0U
        ? dma_desc_override
        : rate_profile.i2s_dma_desc_num;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = dma_desc_num;
    chan_cfg.dma_frame_num = I2S_DMA_FRAME_NUM;

    esp_err_t ret = i2s_new_channel(&chan_cfg, &g_tx, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "创建 I2S TX 通道失败：%s", esp_err_to_name(ret));
        return i2s_output_cleanup_failed_start(ret);
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate_hz),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_32BIT,
            I2S_SLOT_MODE_STEREO
        ),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = FAKEPOD_I2S_BCLK,
            .ws = FAKEPOD_I2S_LRCK,
            .dout = FAKEPOD_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    uint32_t xtal_hz = 0;
    if (i2s_output_should_use_apll(sample_rate_hz, &xtal_hz)) {
        std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_APLL;
        ESP_LOGI(TAG, "高采样率 %luHz：I2S 时钟源切换为 APLL（XTAL %luHz 无法满足 %u 倍 mclk 需求）",
            (unsigned long)sample_rate_hz,
            (unsigned long)xtal_hz,
            (unsigned)I2S_MCLK_MULTIPLE_256);
    }

    ret = i2s_channel_init_std_mode(g_tx, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "初始化 I2S 标准模式失败：%s", esp_err_to_name(ret));
        return i2s_output_cleanup_failed_start(ret);
    }

    ret = i2s_channel_enable(g_tx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "启用 I2S TX 失败：%s", esp_err_to_name(ret));
        return i2s_output_cleanup_failed_start(ret);
    }

#if APP_DIAG_PCM_FEED
    g_perf_last_end = g_perf_window = 0;
    g_perf_gap_max = g_perf_write_max = g_perf_calls = g_perf_timeouts = g_perf_partial = 0;
#endif
    g_sample_rate_hz = sample_rate_hz;
    g_started = true;

#if APP_DIAG_AUDIO_POP
    const uint32_t bclk_hz = sample_rate_hz * 64U;
    ESP_LOGI(TAG, "I2S TX 初始化成功：BCLK=%luHz，LRCK=%luHz",
        (unsigned long)bclk_hz,
        (unsigned long)sample_rate_hz);
    const uint32_t dma_runway_us = (uint32_t)(
        ((uint64_t)dma_desc_num * I2S_DMA_FRAME_NUM * 1000000ULL) / sample_rate_hz
    );
    ESP_LOGI(TAG, "DMA配置：%d个描述符 × %d帧，单DMA缓冲=%u字节，总缓冲约=%lu.%03lums，silence_chunk=%u帧/%u字节",
        dma_desc_num,
        I2S_DMA_FRAME_NUM,
        (unsigned)(I2S_DMA_FRAME_NUM * 2U * sizeof(uint32_t)),
        (unsigned long)(dma_runway_us / 1000U),
        (unsigned long)(dma_runway_us % 1000U),
        (unsigned)I2S_SILENCE_FRAMES_PER_CHUNK,
        (unsigned)sizeof(g_silence));
#endif
    return ESP_OK;
}

static esp_err_t i2s_output_write_all(const void *data, size_t bytes, uint32_t timeout_ms)
{
    if (!g_started || g_tx == NULL || data == NULL || bytes == 0) {
        return ESP_ERR_INVALID_STATE;
    }

#if APP_DIAG_PCM_FEED
    const int64_t perf_begin = esp_timer_get_time();
    if (g_perf_window == 0) g_perf_window = perf_begin;
    if (g_perf_last_end != 0 && perf_begin - g_perf_last_end > g_perf_gap_max)
        g_perf_gap_max = (uint32_t)(perf_begin - g_perf_last_end);
#endif
    const uint8_t *cursor = (const uint8_t *)data;
    size_t remaining = bytes;
    int zero_progress_timeouts = 0;

    while (remaining > 0) {
        size_t bytes_written = 0;
        esp_err_t ret = i2s_channel_write(
            g_tx,
            cursor,
            remaining,
            &bytes_written,
            timeout_ms
        );

#if APP_DIAG_PCM_FEED
        if (ret == ESP_ERR_TIMEOUT) ++g_perf_timeouts;
        if (bytes_written > 0 && bytes_written < remaining) ++g_perf_partial;
#endif
        if (bytes_written > 0) {
            cursor += bytes_written;
            remaining -= bytes_written;
            zero_progress_timeouts = 0;
        }

        if (ret == ESP_OK) {
            continue;
        }

        // ESP-IDF 超时时可能已经完成部分 DMA 拷贝。
        // 有进度就继续发送剩余数据，不能重复整块 PCM。
        if (ret == ESP_ERR_TIMEOUT && bytes_written > 0) {
            continue;
        }

        if (ret == ESP_ERR_TIMEOUT) {
            zero_progress_timeouts++;
            if (zero_progress_timeouts < I2S_MAX_ZERO_PROGRESS_TIMEOUTS) {
                continue;
            }
        }

        ESP_LOGE(TAG, "PCM写入失败：ret=%s，剩余=%u/%u，连续无进度超时=%d",
            esp_err_to_name(ret),
            (unsigned)remaining,
            (unsigned)bytes,
            zero_progress_timeouts);
        return ret != ESP_OK ? ret : ESP_FAIL;
    }

#if APP_DIAG_PCM_FEED
    const int64_t perf_end = esp_timer_get_time();
    const uint32_t duration = (uint32_t)(perf_end - perf_begin);
    if (duration > g_perf_write_max) g_perf_write_max = duration;
    ++g_perf_calls;
    if (perf_end - g_perf_window >= 5000000LL) {
        ESP_LOGI(TAG, "PCM_FEED_PERF: rate=%lu calls=%lu gap_max=%luus write_max=%luus timeouts=%lu partial=%lu (gap includes pause/seek; not underrun count)",
            (unsigned long)g_sample_rate_hz, (unsigned long)g_perf_calls,
            (unsigned long)g_perf_gap_max, (unsigned long)g_perf_write_max,
            (unsigned long)g_perf_timeouts, (unsigned long)g_perf_partial);
        g_perf_window = perf_end;
        g_perf_gap_max = g_perf_write_max = g_perf_calls = g_perf_timeouts = g_perf_partial = 0;
    }
    // Exclude this diagnostic's own serial logging from the next measured gap.
    g_perf_last_end = esp_timer_get_time();
#endif
    return ESP_OK;
}

esp_err_t i2s_output_stream_start_32bit(uint32_t sample_rate_hz)
{
    AudioRateProfile rate_profile = {0};
    if (!audio_rate_profile_get(sample_rate_hz, &rate_profile)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    // Do not report a new DMA depth for an already running channel.
    if (g_started) return i2s_output_create_channel(sample_rate_hz, 0U);

    const uint32_t dma_caps = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL;
    // Only normal 96kHz Music gets this recovery path. Try its original 26
    // descriptor profile first; only an actual ESP_ERR_NO_MEM permits a lower
    // depth. Do not reduce sample rate, channels, slot width or DAC settings.
    const uint8_t fallback_desc[] = {20U, 18U};
    esp_err_t ret = ESP_ERR_NO_MEM;
    const unsigned attempt_count = sample_rate_hz == 96000U
        ? 1U + sizeof(fallback_desc) / sizeof(fallback_desc[0]) : 1U;
    for (unsigned attempt = 0U; attempt < attempt_count; ++attempt) {
        const uint8_t desc = attempt == 0U
            ? rate_profile.i2s_dma_desc_num : fallback_desc[attempt - 1U];
        const size_t pcm_bytes = (size_t)desc * I2S_DMA_FRAME_NUM * 2U * sizeof(uint32_t);
        ESP_LOGI(TAG,
            "Music I2S DMA档：desc=%u frames=%u rate=%lu pcm_bytes=%u DMA_free=%u largest=%u",
            (unsigned)desc, (unsigned)I2S_DMA_FRAME_NUM, (unsigned long)sample_rate_hz,
            (unsigned)pcm_bytes, (unsigned)heap_caps_get_free_size(dma_caps),
            (unsigned)heap_caps_get_largest_free_block(dma_caps));
        ret = i2s_output_create_channel(sample_rate_hz, desc);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "I2S_MUSIC_DMA: ready rate=%lu requested=%u actual=%u runway=%lums DMA_free=%u largest=%u",
                (unsigned long)sample_rate_hz, (unsigned)rate_profile.i2s_dma_desc_num,
                (unsigned)desc,
                (unsigned long)((uint64_t)desc * I2S_DMA_FRAME_NUM * 1000U / sample_rate_hz),
                (unsigned)heap_caps_get_free_size(dma_caps),
                (unsigned)heap_caps_get_largest_free_block(dma_caps));
            return ESP_OK;
        }
        ESP_LOGW(TAG, "I2S_MUSIC_DMA: failed rate=%lu desc=%u err=%s DMA_free=%u largest=%u",
            (unsigned long)sample_rate_hz, (unsigned)desc, esp_err_to_name(ret),
            (unsigned)heap_caps_get_free_size(dma_caps),
            (unsigned)heap_caps_get_largest_free_block(dma_caps));
        if (ret != ESP_ERR_NO_MEM || g_tx != NULL) return ret;
    }
    return ret;
}

// Phone A2DP Sink -> CS43131. AudioTask exclusively owns this I2S channel.
// SBC decode and Bluetooth Host consume extra DMA/internal RAM; retry bounded
// DMA profiles instead of exhausting memory with normal Hi-Fi allocations.
esp_err_t i2s_output_stream_start_32bit_bt_sink(uint32_t sample_rate_hz)
{
    if (sample_rate_hz != 32000U && sample_rate_hz != 44100U &&
        sample_rate_hz != 48000U) {
        ESP_LOGE(TAG, "BT_SINK_I2S unsupported sample rate=%lu", (unsigned long)sample_rate_hz);
        return ESP_ERR_NOT_SUPPORTED;
    }
    const uint8_t desc_options[] = {8U, 6U, 4U};
    for (unsigned i = 0U; i < sizeof(desc_options) / sizeof(desc_options[0]); ++i) {
        const uint8_t desc = desc_options[i];
        const size_t required = (size_t)desc * I2S_DMA_FRAME_NUM * 8U + 4096U;
        const size_t available = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (available < required) continue;
        const esp_err_t ret = i2s_output_create_channel(sample_rate_hz, desc);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "BT_SINK_I2S ready rate=%lu desc=%u runway=%lums DMA_remaining=%u",
                (unsigned long)sample_rate_hz, (unsigned)desc,
                (unsigned long)((uint64_t)desc * I2S_DMA_FRAME_NUM * 1000U / sample_rate_hz),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            return ESP_OK;
        }
        if (ret != ESP_ERR_NO_MEM) return ret;
    }
    ESP_LOGE(TAG, "BT_SINK_I2S: DMA不足 rate=%lu free=%u largest=%u",
        (unsigned long)sample_rate_hz,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    return ESP_ERR_NO_MEM;
}

// High-rate / Bluetooth coexistence deliberately changes only the I2S DMA
// queue depth; DAC clock, original sample rate and 32-bit PCM remain unchanged.
// 96kHz normal=26x256 ~69ms / ~52KB DMA. With A2DP+BLE enabled the measured
// available DMA pool before high-rate start is ~40KB. Use ~43ms/32KB, with
// bounded fallback if other driver allocations have fragmented this pool.
// Never fallback on a non-memory driver error; a clock/configuration failure
// must remain visible rather than being masked by repeatedly retrying.
esp_err_t i2s_output_stream_start_32bit_bt_coexist(uint32_t sample_rate_hz)
{
    if (sample_rate_hz != 96000U && sample_rate_hz != 176400U) {
        return i2s_output_stream_start_32bit(sample_rate_hz);
    }
    static const uint8_t kCoexistDmaDesc[] = {16U, 14U, 12U};
    // Each 256 frame/stereo/32-bit slot buffer is 2048 bytes.
    // Leave space for BT/SPI/SD driver operation; the SDMMC 4KB bounce buffer
    // was already allocated during boot before Bluetooth was enabled.
    static const size_t kDmaHeadroomBytes = 4096U;
    esp_err_t ret = ESP_ERR_NO_MEM;
    for (unsigned i = 0U; i < sizeof(kCoexistDmaDesc); ++i) {
        const uint8_t desc = kCoexistDmaDesc[i];
        const size_t dma_free = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        const size_t minimum = (size_t)desc * I2S_DMA_FRAME_NUM *
                               2U * sizeof(uint32_t) + kDmaHeadroomBytes;
        if (dma_free < minimum) {
            ESP_LOGW(TAG,
                "I2S_BT_DMA: skip rate=%lu desc=%u need>=%u DMA_free=%u largest=%u",
                (unsigned long)sample_rate_hz, (unsigned)desc,
                (unsigned)minimum, (unsigned)dma_free,
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            continue;
        }
        ESP_LOGI(TAG,
            "I2S_BT_DMA: try rate=%lu desc=%u frames=%u DMA_free=%u largest=%u",
            (unsigned long)sample_rate_hz, (unsigned)desc,
            (unsigned)I2S_DMA_FRAME_NUM, (unsigned)dma_free,
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        ret = i2s_output_create_channel(sample_rate_hz, desc);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG,
                "I2S_BT_DMA: ready rate=%lu desc=%u runway=%lums DMA_remaining=%u",
                (unsigned long)sample_rate_hz, (unsigned)desc,
                (unsigned long)((uint64_t)desc * I2S_DMA_FRAME_NUM * 1000U / sample_rate_hz),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            return ret;
        }
        ESP_LOGW(TAG, "I2S_BT_DMA: init failed rate=%lu desc=%u err=%s",
                 (unsigned long)sample_rate_hz, (unsigned)desc, esp_err_to_name(ret));
        if (ret != ESP_ERR_NO_MEM) return ret;
    }
    ESP_LOGE(TAG, "I2S_BT_DMA: insufficient DMA memory for high-rate I2S + Bluetooth, rate=%lu",
             (unsigned long)sample_rate_hz);
    return ret;
}

esp_err_t i2s_output_stream_start_32bit_nsf(uint32_t sample_rate_hz)
{
    ESP_LOGI(TAG, "NSF I2S DMA档：desc=%u frames=%u",
        (unsigned)I2S_NSF_DMA_DESC_NUM,
        (unsigned)I2S_DMA_FRAME_NUM);
    return i2s_output_create_channel(sample_rate_hz, I2S_NSF_DMA_DESC_NUM);
}

esp_err_t i2s_output_stream_start_32bit_video(uint32_t sample_rate_hz)
{
    ESP_LOGI(TAG, "Video I2S DMA档：desc=%u frames=%u",
        (unsigned)I2S_VIDEO_DMA_DESC_NUM,
        (unsigned)I2S_DMA_FRAME_NUM);
    return i2s_output_create_channel(sample_rate_hz, I2S_VIDEO_DMA_DESC_NUM);
}

esp_err_t i2s_output_stream_write_pcm32(
    const int32_t *interleaved_stereo,
    size_t frames,
    uint32_t timeout_ms)
{
    if (interleaved_stereo == NULL || frames == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (frames > SIZE_MAX / (2U * sizeof(int32_t))) {
        return ESP_ERR_INVALID_SIZE;
    }
    return i2s_output_write_all(
        interleaved_stereo,
        frames * 2U * sizeof(int32_t),
        timeout_ms
    );
}

esp_err_t i2s_output_stream_write_silence(size_t frames, uint32_t timeout_ms)
{
    if (frames == 0) {
        return ESP_OK;
    }

    while (frames > 0) {
        size_t chunk = frames > I2S_SILENCE_FRAMES_PER_CHUNK
            ? I2S_SILENCE_FRAMES_PER_CHUNK
            : frames;
        esp_err_t ret = i2s_output_write_all(
            g_silence,
            chunk * 2U * sizeof(uint32_t),
            timeout_ms
        );
        if (ret != ESP_OK) {
            return ret;
        }
        frames -= chunk;
    }
    return ESP_OK;
}

esp_err_t i2s_output_stop(void)
{
    if (g_tx == NULL) {
        g_started = false;
        g_sample_rate_hz = 0;
        return ESP_OK;
    }

    // READY/REGISTERED channels from a failed start can be deleted directly.
    // After disabling, mark not started even if deletion fails, so a later
    // stop can retry deletion without trying to disable it a second time.
    if (g_started) {
        const esp_err_t disabled = i2s_channel_disable(g_tx);
        if (disabled != ESP_OK) {
            ESP_LOGE(TAG, "关闭 I2S TX 通道失败：%s", esp_err_to_name(disabled));
            return disabled;
        }
        g_started = false;
        g_sample_rate_hz = 0;
    }

    const esp_err_t ret = i2s_del_channel(g_tx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "删除 I2S TX 通道失败：%s", esp_err_to_name(ret));
        return ret;
    }

    g_tx = NULL;
    g_started = false;
    g_sample_rate_hz = 0;
#if APP_DIAG_AUDIO_POP
    ESP_LOGI(TAG, "I2S TX 已正常停止并释放");
#endif
    return ESP_OK;
}

bool i2s_output_is_started(void)
{
    return g_started;
}

uint32_t i2s_output_sample_rate_hz(void)
{
    return g_sample_rate_hz;
}
