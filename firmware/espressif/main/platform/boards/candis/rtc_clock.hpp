// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>

#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "platform/buses/i2c_executor.hpp"
#include "platform/drivers/rtc/rx8130.hpp"

namespace micropixel::platform::candis {

// Keeps the Host system clock and the RX8130CE in step (UTC on both): bring-up seeds
// the system clock from the RTC so time is right before Wi-Fi and SNTP exist, and the
// system clock, once SNTP or the user made it trustworthy, is written back when the two
// disagree.
//
// The RTC is powered from the PMU's always-on RTC rail, not from a backup capacitor, so
// the shared driver's bring-up (which enables backup charging) is deliberately not used.
class RtcClock final {
   public:
    RtcClock() = default;
    RtcClock(const RtcClock&) = delete;
    RtcClock& operator=(const RtcClock&) = delete;
    ~RtcClock();

    void Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor);
    [[nodiscard]] bool available() const { return rtc_.available(); }

   private:
    static constexpr int64_t kWriteBackThresholdSeconds = 2;
    static constexpr size_t kClockTextSize = 32U;

    static void RefreshTimer(void* context);
    static esp_err_t RefreshEntry(void* context);
    void SyncOnWorker();
    void RestoreSystemClock(const drivers::rx8130::Fields& fields);
    void PersistSystemClock();

    drivers::Rx8130 rtc_{};
    buses::I2cExecutor* executor_{};
    esp_timer_handle_t refresh_timer_{};
    std::atomic<bool> refresh_pending_{false};
    bool restored_{};
};

}  // namespace micropixel::platform::candis
