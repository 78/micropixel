// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "soc/hp_sys_clkrst_struct.h"

namespace micropixel::platform::candis {

// Preserve the cache and interconnect gates across the connected-standby DFS transition.
struct SleepClockState final {
    uint32_t cache;
    uint32_t interconnect;
};

inline SleepClockState ReadSleepClockState() { return {HP_SYS_CLKRST.cache_ctrl0.val, HP_SYS_CLKRST.icm_ctrl0.val}; }

inline void RestoreSleepCacheGates(const SleepClockState& boot) {
    if (HP_SYS_CLKRST.cache_ctrl0.val != boot.cache) {
        HP_SYS_CLKRST.cache_ctrl0.val = boot.cache;
    }
    if (HP_SYS_CLKRST.icm_ctrl0.val != boot.interconnect) {
        HP_SYS_CLKRST.icm_ctrl0.val = boot.interconnect;
    }
}

}  // namespace micropixel::platform::candis
