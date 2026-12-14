// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstdint>

#include "device/contracts/battery.hpp"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace micropixel::platform::buses {
class I2cExecutor;
}  // namespace micropixel::platform::buses

namespace micropixel::platform::wio_tracker_l2 {

class BoardHardware;

// The ADS1115 measures pack voltage through a 1:2 divider. The charger
// STAT line is not routed to the SoC.
class BatteryPeripheral final : public device::Battery {
   public:
    BatteryPeripheral() = default;
    ~BatteryPeripheral() override;

    BatteryPeripheral(const BatteryPeripheral&) = delete;
    BatteryPeripheral& operator=(const BatteryPeripheral&) = delete;

    [[nodiscard]] esp_err_t Initialize(BoardHardware& hardware, buses::I2cExecutor& executor);
    [[nodiscard]] device::BatterySnapshot Snapshot() override;
    void SetStateChangeSink(device::BatteryStateChangeSink sink, void* context) override;

   private:
    [[nodiscard]] esp_err_t AdvanceConversion();
    void PublishAverage();
    static void RefreshTimer(void* context);
    static esp_err_t RefreshEntry(void* context);

    buses::I2cExecutor* executor_{};
    i2c_master_dev_handle_t converter_{};
    esp_timer_handle_t refresh_timer_{};
    StaticSemaphore_t idle_storage_{};
    SemaphoreHandle_t idle_{};
    int64_t ready_at_us_{};
    uint32_t sample_count_{};
    uint32_t total_sense_millivolts_{};
    static constexpr uint8_t kUnavailable = 0xffU;
    std::atomic<uint8_t> cached_percent_{kUnavailable};
    std::atomic<device::BatteryStateChangeSink> state_change_sink_{};
    std::atomic<void*> state_change_context_{};
};

}  // namespace micropixel::platform::wio_tracker_l2
