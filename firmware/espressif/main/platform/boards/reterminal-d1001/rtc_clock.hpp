// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>

#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "platform/buses/i2c_executor.hpp"
#include "platform/drivers/rtc/pcf8563.hpp"

namespace micropixel::platform::reterminal_d1001 {

// Keeps the Host system clock and the D1001's PCF8563 RTC in step: bring-up
// seeds the system clock from the RTC (so time is right before Wi-Fi and SNTP
// exist), and the system clock is written back whenever SNTP updates it.
class RtcClock final {
   public:
    RtcClock() = default;
    RtcClock(const RtcClock&) = delete;
    RtcClock& operator=(const RtcClock&) = delete;
    ~RtcClock();

    void Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor);
    [[nodiscard]] bool available() const { return configured_; }

   private:
    static void RefreshTimer(void* context);
    static esp_err_t RefreshEntry(void* context);
    void SyncOnWorker();
    void RestoreSystemClock();
    void PersistSystemClock();

    drivers::Pcf8563 rtc_{};
    buses::I2cExecutor* executor_{};
    esp_timer_handle_t refresh_timer_{};
    std::atomic<bool> refresh_pending_{false};
    bool configured_{};
};

}  // namespace micropixel::platform::reterminal_d1001
