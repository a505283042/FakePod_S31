#pragma once

#include <stdint.h>

namespace dac_clock {
// Fixed 24.576 MHz on-board passive XTAL, CS43131 as ASP slave.
// DS1155F2 Table 4-4: use 22.5792 MHz PLL only for the 44.1k family.
constexpr bool uses_pll(bool automatic, uint32_t rate)
{
    return automatic && (rate == 44100U || rate == 88200U ||
                         rate == 176400U || rate == 352800U);
}
constexpr uint32_t direct_hz = 24576000U;
constexpr uint32_t pll_hz = 22579200U;
struct RegisterValue { uint32_t address; uint8_t value; };
// Table 4-4: prediv 8, integer 0x49, fraction 0x800000, output divide 10,
// PLL_MODE=1 (handled as a masked write), calibration ratio 118.
constexpr RegisterValue pll_dividers[] = {
    {0x040002, 0x03},
    {0x030008, 0x0A},
    {0x030002, 0x00},
    {0x030003, 0x00},
    {0x030004, 0x80},
    {0x030005, 0x49},
};
constexpr uint8_t pll_cal_ratio = 118U;
constexpr uint8_t pll_mode_bit = 0x02U;
constexpr uint8_t pll_ready_bit = 0x04U;
constexpr uint8_t pll_error_bit = 0x02U;
constexpr uint8_t pdn_pll_bit = 0x04U;
constexpr uint8_t pll_clock_select = 0x05U;
}
