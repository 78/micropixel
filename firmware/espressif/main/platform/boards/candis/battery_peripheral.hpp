// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>

#include "device/contracts/battery.hpp"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "platform/boards/candis/pmic.hpp"
#include "platform/buses/i2c_executor.hpp"

namespace micropixel::platform::candis {

// Battery and charger state of the TG28 PMU.
//
// The fuel gauge's state of charge is reported as measured. When it cannot be read the
// snapshot says so: `available` is false and no percentage is implied.
//
// A lower current setpoint can be raised to the board target only after three matching
// healthy samples with the temperature and protection IRQ sources enabled. Latched faults
// block an increase. Writes are read back and a failed update attempts to restore the
// actual previous setpoint.
class BatteryPeripheral final : public device::Battery {
   public:
    static constexpr uint16_t kChargeCurrentMa = 200U;

    explicit BatteryPeripheral(Pmic& pmic) : pmic_(pmic) {}
    ~BatteryPeripheral() override;

    // Called from the board owner task, outside the I2C worker.
    [[nodiscard]] esp_err_t StartMonitoring(void (*poll_key)(void*) = nullptr, void* key = nullptr);
    void StopMonitoring();
    // Reads the status once more right away, for a moment when the assembly changed:
    // the battery and the connector it sits on come and go with the Dock.
    void RefreshSoon();
    // Fault bits the PMU had latched when the board acknowledged them, before a sleep or
    // as they latched while the board ran. Acknowledging is what frees the shared
    // interrupt line, but the charge policy must keep treating the fault as active: this
    // record survives a sleep and is cleared only by a new charge cycle (VBUS returning
    // after an unplug), never by a wake.
    void NoteLatchedFaults(uint32_t bits);
    // Latched fault bits recorded so far and not yet cleared by a new charge cycle.
    [[nodiscard]] uint32_t remembered_faults() const { return remembered_faults_.load(std::memory_order_acquire); }

    [[nodiscard]] device::BatterySnapshot Snapshot() override;
    void SetStateChangeSink(device::BatteryStateChangeSink sink, void* context) override;

   private:
    static constexpr uint64_t kRefreshIntervalUs = 2U * 1000U * 1000U;
    static constexpr uint64_t kPolicyIntervalUs = 100U * 1000U;
    static constexpr uint32_t kPolicyStableSamples = 3U;
    // Give up after this many ticks without a healthy charger; a later VBUS insert retries.
    static constexpr uint32_t kPolicyMaxTicks = 50U;
    // While the PMU cannot be read, its warning is repeated this often.
    static constexpr int64_t kFailureLogIntervalUs = 60LL * 1000LL * 1000LL;

    static esp_err_t RefreshEntry(void* context);
    static esp_err_t PolicyEntry(void* context);
    static void RefreshTimer(void* context);
    static void PolicyTimer(void* context);
    // I2C executor only; they own the policy counters.
    void RefreshOnExecutor();
    void PolicyStepOnExecutor();
    void ArmPolicyTimer();
    void Publish(const device::BatterySnapshot& next);

    Pmic& pmic_;
    void (*poll_key_)(void*){};
    void* key_{};
    esp_timer_handle_t refresh_timer_{};
    esp_timer_handle_t policy_timer_{};
    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    device::BatterySnapshot snapshot_{};
    device::BatteryStateChangeSink sink_{};
    void* sink_context_{};
    std::atomic<bool> monitoring_{false};
    std::atomic<bool> refresh_pending_{false};
    // I2C executor only, below.
    bool policy_applied_{false};
    bool logged_{false};
    bool previous_vbus_{false};  // Last valid sample, retained across monitoring restarts.
    uint32_t faults_seen_unplugged_{};
    // Pack history outlives the polling timers across a screen-off interval.
    bool battery_known_{false};
    bool battery_present_{false};
    // The last status read failed, and when that was last logged.
    bool failing_{false};
    int64_t failure_logged_at_us_{};
    uint32_t policy_ticks_{};
    uint32_t policy_stable_{};
    uint16_t policy_previous_current_{};
    // Faults acknowledged on the PMU; see NoteLatchedFaults().
    std::atomic<uint32_t> remembered_faults_{0U};
};

}  // namespace micropixel::platform::candis
