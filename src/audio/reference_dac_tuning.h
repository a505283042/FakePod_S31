#pragma once
#include <stdint.h>
#include <math.h>

// Independent reproduction of the reference firmware's observed DAC behavior.
// Values are nominal; the PCM algorithm is inferred from binary analysis.
namespace reference_dac {
constexpr uint8_t filter_count = 5;
constexpr uint8_t filter_regs[filter_count] = {0x02, 0x42, 0x82, 0xC2, 0x22};
struct VolumePlan {
    uint8_t steps;
    float db;
    bool silent;
    bool direct;
};
inline VolumePlan plan(uint8_t percent, uint8_t compensation = 0, bool direct = false) {
    if (direct) return {0, 0.f, false, true};
    if (percent > 100) percent = 100;
    if (!percent) return {96, -48.f, true, false};
    if (compensation > 6) compensation = 6;
    const float db = fminf(0.f, -0.48f * (100 - percent) + compensation);
    return {static_cast<uint8_t>(lroundf(-2.f * db)), db, false, false};
}
inline uint8_t next_step(uint8_t actual, uint8_t target) {
    if (actual < target) return target - actual > 2 ? actual + 2 : target;
    return actual - target > 2 ? actual - 2 : target;
}
inline float residual(const VolumePlan &p, uint8_t actual) {
    if (p.direct) return 1.f;
    if (p.silent) return 0.f;
    return powf(10.f, fminf(0.f, p.db + 0.5f * actual) / 20.f);
}
inline int32_t quantize_slot(int32_t sample, float gain) {
    const float scaled = static_cast<float>(sample) * gain / 256.f;
    const long q = lroundf(scaled);
    const long bounded = q > 8388607L ? 8388607L : q < -8388608L ? -8388608L : q;
    return static_cast<int32_t>(bounded * 256L);
}
} // namespace reference_dac
