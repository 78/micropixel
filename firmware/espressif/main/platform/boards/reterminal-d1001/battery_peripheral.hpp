// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "device/contracts/battery.hpp"
#include "driver/i2c_master.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "platform/buses/i2c_executor.hpp"
#include "platform/drivers/power/bq27220.hpp"

namespace micropixel::platform::reterminal_d1001 {

// Battery and USB power-source monitor for the Seeed reTerminal D1001.
// Production D1001 units carry a TI BQ27220 fuel gauge on system I2C1 (0x55)
// alongside USB VBUS detection on GPIO17 (ADC1_CH1) and active-low charger
// status on GPIO15. Earlier revisions without BQ27220 fall back to the 1:1
// battery voltage divider on GPIO18 (ADC1_CH2).
class BatteryPeripheral final : public device::Battery {
   public:
    BatteryPeripheral() = default;
    BatteryPeripheral(const BatteryPeripheral&) = delete;
    BatteryPeripheral& operator=(const BatteryPeripheral&) = delete;
    ~BatteryPeripheral() override;

    [[nodiscard]] esp_err_t Initialize(i2c_master_bus_handle_t system_i2c_bus, buses::I2cExecutor& executor);
    [[nodiscard]] bool available() const { return initialized_; }
    [[nodiscard]] bool using_fuel_gauge() const { return use_fuel_gauge_; }

    [[nodiscard]] device::BatterySnapshot Snapshot() override;
    void SetStateChangeSink(device::BatteryStateChangeSink sink, void* context) override;

   private:
    static constexpr size_t kAveragingWindow = 8U;

    [[nodiscard]] esp_err_t ReadDividerMillivolts(adc_channel_t channel, adc_cali_handle_t calibration,
                                                  uint32_t& millivolts_out) const;
    [[nodiscard]] device::BatterySnapshot RefreshOnWorker();
    [[nodiscard]] device::BatterySnapshot RefreshFromFuelGauge(bool usb_valid, uint32_t usb_mv, bool charger_active);
    [[nodiscard]] device::BatterySnapshot RefreshFromAdc(bool usb_valid, uint32_t usb_mv, bool charger_active);
    static void RefreshTimer(void* context);
    static esp_err_t RefreshEntry(void* context);
    void NotifyIfChanged(const device::BatterySnapshot& previous, const device::BatterySnapshot& current);

    drivers::Bq27220 fuel_gauge_{};
    buses::I2cExecutor* executor_{};
    adc_oneshot_unit_handle_t adc_unit_{};
    adc_cali_handle_t battery_cali_{};
    adc_cali_handle_t usb_cali_{};
    esp_timer_handle_t refresh_timer_{};
    device::BatterySnapshot last_snapshot_{};
    std::array<uint32_t, kAveragingWindow> battery_history_{};
    size_t history_count_{};
    size_t history_index_{};
    std::atomic<device::BatteryStateChangeSink> state_change_sink_{nullptr};
    std::atomic<void*> state_change_context_{nullptr};
    std::atomic<bool> refresh_pending_{false};
    bool initialized_{};
    bool use_fuel_gauge_{};
    bool percent_seeded_{};
    bool sample_logged_{};
    bool last_full_charged_{};
};

}  // namespace micropixel::platform::reterminal_d1001
