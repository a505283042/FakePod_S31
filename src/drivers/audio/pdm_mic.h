#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

// I2S0 PDM 麦克风：16kHz、16bit、单声道 PCM。
esp_err_t pdm_mic_start();
esp_err_t pdm_mic_stop();
bool pdm_mic_is_started();

// 读取一块实时 PCM；返回的 sample_count 为实际样本数。
esp_err_t pdm_mic_read(
    int16_t *samples, size_t capacity, size_t *sample_count, uint32_t timeout_ms);
