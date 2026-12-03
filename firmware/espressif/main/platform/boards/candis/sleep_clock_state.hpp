#pragma once

// Candis connected-standby clock/cache bracket.
//
// The standby cycle reprograms the whole clock tree through esp_pm_configure()
// (CPU 320 -> 240/40 -> 320). On this S31 revision the Guest AOT code runs
// executably from PSRAM on core 1, so if the restore leaves the cache/ICM clock
// gates in a different state, instruction fetch degrades while data access and
// host kernels stay fast. That is the only mechanism found that explains a 6x
// Guest slowdown with unchanged host raster kernel time.
//
// Snapshot the gates once at boot, compare after every standby restore, and put
// the boot value back when the transition changed them.
#include "esp_log.h"
#include "soc/hp_sys_clkrst_struct.h"

namespace micropixel::platform::candis {

struct SleepClockState final {
    uint32_t cache_ctrl0;
    uint32_t icm_ctrl0;
    uint32_t cpu_freq_ctrl0;
    uint32_t mem_freq_ctrl0;
    uint32_t root_clk_ctrl0;
    uint32_t psram_ctrl0;
    uint32_t core0_ctrl0;
    uint32_t core1_ctrl0;
};

inline SleepClockState ReadSleepClockState() {
    return SleepClockState{
        .cache_ctrl0 = HP_SYS_CLKRST.cache_ctrl0.val,
        .icm_ctrl0 = HP_SYS_CLKRST.icm_ctrl0.val,
        .cpu_freq_ctrl0 = HP_SYS_CLKRST.cpu_freq_ctrl0.val,
        .mem_freq_ctrl0 = HP_SYS_CLKRST.mem_freq_ctrl0.val,
        .root_clk_ctrl0 = HP_SYS_CLKRST.root_clk_ctrl0.val,
        .psram_ctrl0 = HP_SYS_CLKRST.psram_ctrl0.val,
        .core0_ctrl0 = HP_SYS_CLKRST.hpcore0_ctrl0.val,
        .core1_ctrl0 = HP_SYS_CLKRST.hpcore1_ctrl0.val,
    };
}

// One line that is enough to compare a healthy boot with a degraded wake.
inline void LogSleepClockState(const char* stage, const SleepClockState& state) {
    ESP_LOGI("candis_sleepclk",
             "%s cache=%08lx icm=%08lx cpu_freq=%08lx mem_freq=%08lx root=%08lx psram=%08lx core0=%08lx core1=%08lx",
             stage, static_cast<unsigned long>(state.cache_ctrl0), static_cast<unsigned long>(state.icm_ctrl0),
             static_cast<unsigned long>(state.cpu_freq_ctrl0), static_cast<unsigned long>(state.mem_freq_ctrl0),
             static_cast<unsigned long>(state.root_clk_ctrl0), static_cast<unsigned long>(state.psram_ctrl0),
             static_cast<unsigned long>(state.core0_ctrl0), static_cast<unsigned long>(state.core1_ctrl0));
}

// Restore the cache and ICM enables to their boot value. Only the gate/config bits
// of these two registers are touched: they carry no clock dividers, so writing them
// back cannot glitch PSRAM or flash timing the way mem_freq/psram_ctrl could.
// Returns true when something actually differed.
inline bool RestoreSleepCacheGates(const SleepClockState& boot) {
    const SleepClockState now = ReadSleepClockState();
    bool changed = false;
    if (now.cache_ctrl0 != boot.cache_ctrl0) {
        ESP_LOGW("candis_sleepclk", "cache_ctrl0 changed across standby: %08lx -> %08lx, restoring",
                 static_cast<unsigned long>(boot.cache_ctrl0), static_cast<unsigned long>(now.cache_ctrl0));
        HP_SYS_CLKRST.cache_ctrl0.val = boot.cache_ctrl0;
        changed = true;
    }
    if (now.icm_ctrl0 != boot.icm_ctrl0) {
        ESP_LOGW("candis_sleepclk", "icm_ctrl0 changed across standby: %08lx -> %08lx, restoring",
                 static_cast<unsigned long>(boot.icm_ctrl0), static_cast<unsigned long>(now.icm_ctrl0));
        HP_SYS_CLKRST.icm_ctrl0.val = boot.icm_ctrl0;
        changed = true;
    }
    if (now.cpu_freq_ctrl0 != boot.cpu_freq_ctrl0 || now.mem_freq_ctrl0 != boot.mem_freq_ctrl0 ||
        now.psram_ctrl0 != boot.psram_ctrl0) {
        // Dividers are only reported: rewriting them after the transition is not safe,
        // and a difference here means the restore path itself is at fault.
        ESP_LOGW("candis_sleepclk",
                 "clock dividers differ from boot: cpu_freq %08lx/%08lx mem_freq %08lx/%08lx psram %08lx/%08lx",
                 static_cast<unsigned long>(boot.cpu_freq_ctrl0), static_cast<unsigned long>(now.cpu_freq_ctrl0),
                 static_cast<unsigned long>(boot.mem_freq_ctrl0), static_cast<unsigned long>(now.mem_freq_ctrl0),
                 static_cast<unsigned long>(boot.psram_ctrl0), static_cast<unsigned long>(now.psram_ctrl0));
    }
    return changed;
}

}  // namespace micropixel::platform::candis
