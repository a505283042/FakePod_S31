// Host-only: g++ -std=c++11 -Wall -Wextra -Werror tools/diagnostics/test_reference_dac_tuning.cpp -o /tmp/test-reference-dac && /tmp/test-reference-dac
#include "../../src/audio/reference_dac_tuning.h"
#include <assert.h>
#include <stdlib.h>
#include <limits.h>
#include <stdio.h>

int main() {
    using namespace reference_dac;
    const uint8_t expected[] = {0x02, 0x42, 0x82, 0xC2, 0x22};
    for (unsigned i = 0; i < filter_count; ++i) assert(filter_regs[i] == expected[i]);
    assert(plan(0).silent && plan(0).steps == 96 && residual(plan(0), 96) == 0.f);
    assert(plan(35).steps == 62);
    assert(plan(50).steps == 48);
    assert(plan(100).steps == 0 && residual(plan(100), 0) == 1.f);
    assert(plan(0, 6).silent);
    assert(plan(20, 0, true).direct && plan(20, 0, true).steps == 0);
    assert(residual(plan(0, 6, true), 0) == 1.f);
    for (int p = 1; p <= 100; ++p) {
        auto x = plan(p);
        assert(x.steps <= plan(p - 1).steps);
        const float gain = residual(x, x.steps);
        assert(gain > 0.f && gain <= 1.f);
        const float effective_db = -0.5f * x.steps + 20.f * log10f(gain);
        assert(fabsf(effective_db - x.db) <= 0.251f);
    }
    for (int a = 0; a <= 96; ++a) {
        for (int b = 0; b <= 96; ++b) {
            int c = next_step(a, b);
            assert(abs(c - a) <= 2);
            assert(c >= (a < b ? a : b) && c <= (a > b ? a : b));
            assert(a == b || abs(c - b) < abs(a - b));
        }
    }
    assert(quantize_slot(INT32_MIN, 1.f) == INT32_MIN);
    assert(quantize_slot(INT32_MAX, 1.f) == 2147483392);
    assert(quantize_slot(INT32_MAX, 0.f) == 0);
    assert(quantize_slot(256, 1.f) == 256);
    assert(quantize_slot(-256, 1.f) == -256);
    assert(quantize_slot(128, 1.f) == 256);
    assert(quantize_slot(-128, 1.f) == -256);
    puts("PASS: filter map, 101 volume points, residual error <= 0.251 dB, 9409 slew pairs, mute, direct, signed PCM saturation");
}
