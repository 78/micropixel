// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "esp_attr.h"
#include "esp_private/rtc_clk.h"
#include "hal/mspi_ll.h"
#include "soc/pmu_reg.h"

// The S31 in this IDF revision can wait indefinitely for MSPI_CAL_END when
// relocking MPLL after light sleep. The board requests XTAL through esp_sleep;
// keep its already calibrated PSRAM PLL powered for the same interval.
static DRAM_ATTR uint32_t candis_sleep_mpll_bits_added;

static inline __attribute__((always_inline)) uint32_t candis_sleep_mpll_to_restore(void) {
    const uint32_t mhz = rtc_clk_mpll_get_freq();
    if (mhz && REG_GET_BIT(PMU_HP_SLEEP_XTAL_REG, PMU_HP_SLEEP_XPD_XTAL) &&
        REG_GET_BIT(PMU_LP_SLEEP_XTAL_REG, PMU_LP_SLEEP_XPD_XTAL)) {
        const uint32_t mask = PMU_HP_SLEEP_XPD_MPLL | PMU_HP_SLEEP_XPD_MPLL_I2C;
        candis_sleep_mpll_bits_added = mask & ~REG_READ(PMU_HP_SLEEP_HP_CK_POWER_REG);
        REG_SET_BIT(PMU_HP_SLEEP_HP_CK_POWER_REG, mask);
        return 0;  // IDF only recalibrates a clock that needs restoring.
    }
    return mhz;
}

static inline __attribute__((always_inline)) void candis_sleep_release_psram_pins(void) {
    mspi_ll_psram_unhold_all_pins();
    REG_CLR_BIT(PMU_HP_SLEEP_HP_CK_POWER_REG, candis_sleep_mpll_bits_added);
    candis_sleep_mpll_bits_added = 0;
}

// These two call sites in pmu_sleep.c bracket the hardware transition. Wake
// and sleep rejection share the exit. Other users of the PLL see its real rate.
#define rtc_clk_mpll_get_freq() candis_sleep_mpll_to_restore()
#define mspi_ll_psram_unhold_all_pins() candis_sleep_release_psram_pins()
