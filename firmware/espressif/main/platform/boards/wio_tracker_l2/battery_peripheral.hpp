// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstdint>

#include "device/contracts/battery.hpp"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_timer.h"

namespace micropixel::platform::buses {
class I2cExecutor;
}  // namespace micropixel::platform::buses

namespace micropixel::platform::wio_tracker_l2 {

class BoardHardware;

// This board carries no fuel gauge either: the pack reaches an ADS1115 on the
// shared control I2C bus through a 1:2 divider (single-ended AIN0), and the
// state of charge is the same voltage curve the SenseCAP Watcher board uses
// for a 1S Li-ion pack (0 % at 3.4 V, 100 % at 4.2 V). The charger's STAT
// line is not routed to the SoC, so the charge state stays unavailable and
// only the level is published.
//
// Sampling runs on the shared I2C executor like every other control-bus
// worker: a single-shot ADS1115 conversion takes ~8 ms per sample, and the
// refresh period keeps the bus quiet between samples.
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
    [[nodiscard]] device::BatterySnapshot Sample();
    [[nodiscard]] esp_err_t ReadPackMillivolts(uint32_t& millivolts);
    static void RefreshTimer(void* context);
    static esp_err_t RefreshEntry(void* context);
    void NotifyIfChanged(const device::BatterySnapshot& previous, const device::BatterySnapshot& current);

    buses::I2cExecutor* executor_{};
    i2c_master_dev_handle_t converter_{};
    device::BatterySnapshot last_snapshot_{};
    esp_timer_handle_t refresh_timer_{};
    bool sample_logged_{};
    bool range_warned_{};
    std::atomic<bool> refresh_pending_{};
    std::atomic<device::BatteryStateChangeSink> state_change_sink_{};
    std::atomic<void*> state_change_context_{};
};

}  // namespace micropixel::platform::wio_tracker_l2
