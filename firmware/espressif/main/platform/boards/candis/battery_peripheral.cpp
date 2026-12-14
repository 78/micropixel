// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/battery_peripheral.hpp"

#include <cinttypes>
#include <cstdlib>

#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_battery";
constexpr uint16_t kChargeVoltageMillivolts = 4200U;

using drivers::Tg28EspAdcChannel;
using drivers::Tg28EspBatteryDirection;
using drivers::Tg28EspCharger;
using drivers::Tg28EspChargeState;
using drivers::Tg28EspStatus;

// True while VBUS and the battery are present, the charger is enabled with both safety
// timers, the CV target is 4.20 V and no fault is active. A current the driver decoded is
// one of the PMU's own steps; which step it is does not make the charger healthy or not.
bool ChargerHealthy(const Tg28EspStatus& status, const Tg28EspCharger& charger, uint32_t interrupts) {
    return status.vbus_good && status.battery_present && !status.thermal_regulation && !status.input_current_limit &&
           !status.input_voltage_limit && status.charge_state != Tg28EspChargeState::kUnknown && charger.enabled &&
           charger.detection_enabled && charger.precharge_timer_enabled && charger.charge_timer_enabled &&
           charger.voltage_mv == kChargeVoltageMillivolts && (interrupts & kChargeFaultInterrupts) == 0U;
}

// For the log: the enumerations as words rather than numbers.
constexpr const char* Describe(Tg28EspBatteryDirection direction) {
    switch (direction) {
        case Tg28EspBatteryDirection::kCharging:
            return "charging";
        case Tg28EspBatteryDirection::kDischarging:
            return "discharging";
        case Tg28EspBatteryDirection::kReserved:
            return "reserved";
        case Tg28EspBatteryDirection::kStandby:
        default:
            return "standby";
    }
}

constexpr const char* Describe(Tg28EspChargeState state) {
    switch (state) {
        case Tg28EspChargeState::kTrickle:
            return "trickle";
        case Tg28EspChargeState::kPrecharge:
            return "precharge";
        case Tg28EspChargeState::kConstantCurrent:
            return "CC";
        case Tg28EspChargeState::kConstantVoltage:
            return "CV";
        case Tg28EspChargeState::kDone:
            return "done";
        case Tg28EspChargeState::kNotCharging:
            return "none";
        case Tg28EspChargeState::kUnknown:
        default:
            return "unknown";
    }
}

// Each timer callback borrows this object. Teardown must complete before the owner
// can release it, and runs on the board task while the I2C executor is still alive.
void RequireTeardown(esp_err_t status, const char* operation) {
    if (status != ESP_OK) {
        ESP_LOGE(kTag, "cannot %s during battery shutdown: %s", operation, esp_err_to_name(status));
        std::abort();
    }
}

}  // namespace

BatteryPeripheral::~BatteryPeripheral() { StopMonitoring(); }

void BatteryPeripheral::StopMonitoring() {
    monitoring_.store(false, std::memory_order_release);
    // A refresh already in progress can rearm the charge timer. Stop its producer
    // and drain the low-priority FIFO before stopping the charge timer itself.
    for (esp_timer_handle_t* slot : {&refresh_timer_, &policy_timer_}) {
        if (*slot == nullptr) {
            continue;
        }
        RequireTeardown(esp_timer_stop_blocking(*slot, portMAX_DELAY), "stop timer");
        esp_err_t drained;
        do {
            drained = pmic_.Invoke(buses::I2cExecutor::Priority::kLow, [](void*) { return ESP_OK; }, nullptr);
            if (drained == ESP_ERR_NO_MEM) {
                vTaskDelay(1U);
            }
        } while (drained == ESP_ERR_NO_MEM);
        RequireTeardown(drained, "drain I2C work");
        RequireTeardown(esp_timer_delete(*slot), "delete timer");
        *slot = nullptr;
    }
    poll_key_ = nullptr;
    key_ = nullptr;
}

esp_err_t BatteryPeripheral::StartMonitoring(void (*poll_key)(void*), void* key) {
    ESP_RETURN_ON_FALSE(refresh_timer_ == nullptr && pmic_.attached(), ESP_ERR_INVALID_STATE, kTag,
                        "monitoring already started or PMIC missing");
    poll_key_ = poll_key;
    key_ = key;
    esp_timer_create_args_t config{};
    config.dispatch_method = ESP_TIMER_TASK;
    config.skip_unhandled_events = true;
    config.arg = this;

    config.callback = RefreshTimer;
    config.name = "candis_battery";
    esp_err_t status = esp_timer_create(&config, &refresh_timer_);
    if (status == ESP_OK) {
        config.callback = PolicyTimer;
        config.name = "candis_charge";
        status = esp_timer_create(&config, &policy_timer_);
    }
    if (status == ESP_OK) {
        status = esp_timer_start_periodic(refresh_timer_, kRefreshIntervalUs);
    }
    if (status == ESP_OK) {
        status = esp_timer_start_periodic(policy_timer_, kPolicyIntervalUs);
    }
    if (status != ESP_OK) {
        StopMonitoring();
        return status;
    }
    policy_ticks_ = 0U;
    policy_stable_ = 0U;
    policy_previous_current_ = 0U;
    policy_applied_ = false;
    logged_ = false;
    monitoring_.store(true, std::memory_order_release);
    RefreshSoon();
    return ESP_OK;
}

void BatteryPeripheral::RefreshSoon() {
    if (!monitoring_.load(std::memory_order_acquire)) {
        return;
    }
    if (refresh_pending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!pmic_.Post(buses::I2cExecutor::Priority::kLow, RefreshEntry, this)) {
        refresh_pending_.store(false, std::memory_order_release);
    }
}

esp_err_t BatteryPeripheral::RefreshEntry(void* context) {
    auto& battery = *static_cast<BatteryPeripheral*>(context);
    battery.refresh_pending_.store(false, std::memory_order_release);
    if (battery.monitoring_.load(std::memory_order_acquire)) {
        battery.RefreshOnExecutor();
    }
    return ESP_OK;
}

esp_err_t BatteryPeripheral::PolicyEntry(void* context) {
    auto& battery = *static_cast<BatteryPeripheral*>(context);
    if (battery.monitoring_.load(std::memory_order_acquire)) {
        battery.PolicyStepOnExecutor();
    }
    return ESP_OK;
}

void BatteryPeripheral::RefreshTimer(void* context) {
    auto& battery = *static_cast<BatteryPeripheral*>(context);
    if (battery.refresh_pending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!battery.pmic_.Post(buses::I2cExecutor::Priority::kLow, RefreshEntry, &battery)) {
        battery.refresh_pending_.store(false, std::memory_order_release);
    }
}

void BatteryPeripheral::PolicyTimer(void* context) {
    auto& battery = *static_cast<BatteryPeripheral*>(context);
    (void)battery.pmic_.Post(buses::I2cExecutor::Priority::kLow, PolicyEntry, &battery);
}

// Timers may run from here: the I2C executor calls this, and its callbacks only post.
void BatteryPeripheral::ArmPolicyTimer() {
    policy_ticks_ = 0U;
    policy_stable_ = 0U;
    policy_previous_current_ = 0U;
    (void)esp_timer_stop(policy_timer_);
    (void)esp_timer_start_periodic(policy_timer_, kPolicyIntervalUs);
}

void BatteryPeripheral::RefreshOnExecutor() {
    if (poll_key_ != nullptr) {
        poll_key_(key_);
    }
    drivers::Tg28Esp& pmu = pmic_.chip();
    Tg28EspStatus status{};
    uint8_t state_of_charge = 0U;
    uint32_t voltage_microvolts = 0U;
    const esp_err_t status_result = pmu.ReadStatus(status);
    esp_err_t gauge_result = ESP_ERR_NOT_FOUND;
    esp_err_t voltage_result = ESP_ERR_NOT_FOUND;
    if (status_result == ESP_OK && status.battery_present) {
        gauge_result = pmu.ReadStateOfCharge(state_of_charge);
        // Diagnostic only: the VBAT ADC stays as the power-on default left it.
        voltage_result = pmu.ReadAdcMicrovolts(Tg28EspAdcChannel::kVbat, voltage_microvolts);
    }

    const bool valid = status_result == ESP_OK;
    const bool gauged = valid && gauge_result == ESP_OK && state_of_charge <= 100U;
    bool gauge_restarted = false;
    const bool presence_changed = !battery_known_ || status.battery_present != battery_present_;
    // On first contact wait for a readable gauge before deciding whether it needs seeding.
    if (valid && presence_changed && (!status.battery_present || battery_known_ || gauged)) {
        // The battery connector sits on the Dock, so this is what a Dock arriving or
        // leaving looks like from the PMU.
        const bool inserted = battery_known_ && status.battery_present;
        ESP_LOGI(kTag, "battery %s", status.battery_present ? "present" : "absent");
        battery_known_ = true;
        battery_present_ = status.battery_present;
        if (status.battery_present && (inserted || state_of_charge == 0U)) {
            // A newly inserted pack needs its own estimate. At startup the PMU
            // can already have a valid nonzero SOC from before an MCU restart.
            const esp_err_t reset = pmu.ResetFuelGauge();
            ESP_LOGI(kTag, "fuel gauge reset for the connected battery: %s", esp_err_to_name(reset));
            gauge_restarted = reset == ESP_OK;
        }
    }
    device::BatterySnapshot next{};
    next.percent = gauged ? state_of_charge : 0U;
    next.available = gauged && !gauge_restarted;
    next.charging = valid && status.direction == Tg28EspBatteryDirection::kCharging;
    next.discharging = valid && status.direction == Tg28EspBatteryDirection::kDischarging;
    next.charging_available = valid && status.direction != Tg28EspBatteryDirection::kReserved;
    // "External power" as the Host's idle policy uses it means "not running on a
    // battery". A board with no pack is never on a battery, whatever VBUS_GD reads at
    // this instant: reporting connected=false there armed the 5-minute idle sleep on a
    // USB-powered unit and made the port vanish with no key press. Real packs keep the
    // VBUS-based answer so the idle countdown still runs on battery.
    next.external_power_connected = valid && (status.vbus_good || !status.battery_present);
    next.external_power_available = valid;
    // The charger log and policy below follow the real supply, not the idle-policy answer.
    const bool vbus = valid && status.vbus_good;
    const int64_t now_us = esp_timer_get_time();
    if (!valid) {
        // Reported as it is: with the supply state unknown the Host does not count the
        // idle power-off. Logged once, then rarely, so a PMU that stays silent does not
        // flood the log.
        if (!failing_ || now_us - failure_logged_at_us_ >= kFailureLogIntervalUs) {
            ESP_LOGW(kTag, "PMU status unreadable (%s); battery and supply state unavailable",
                     esp_err_to_name(status_result));
            failure_logged_at_us_ = now_us;
        }
        failing_ = true;
    } else {
        // Once, whenever the supply changes, and whenever the PMU answers again.
        if (!logged_ || failing_ || vbus != previous_vbus_) {
            if (failing_) {
                ESP_LOGI(kTag, "PMU status readable again");
            }
            ESP_LOGI(kTag, "vbus=%d battery=%d direction=%s charge=%s soc=%u%%(%s) vbat=%" PRIu32 " uV(%s)",
                     vbus ? 1 : 0, status.battery_present ? 1 : 0, Describe(status.direction),
                     Describe(status.charge_state), static_cast<unsigned>(state_of_charge),
                     esp_err_to_name(gauge_result), voltage_microvolts, esp_err_to_name(voltage_result));
            uint16_t charge_current_ma = 0U;
            const esp_err_t current_result = pmu.ReadChargeCurrent(charge_current_ma);
            if (current_result == ESP_OK) {
                ESP_LOGI(kTag, "charge current %u mA", static_cast<unsigned>(charge_current_ma));
            } else {
                ESP_LOGW(kTag, "charge current unreadable: %s", esp_err_to_name(current_result));
            }
        }
        failing_ = false;
    }
    logged_ = true;
    Publish(next);
    if (!valid) {
        return;  // Unknown supply state cannot establish a disconnect.
    }
    if (!vbus) {
        faults_seen_unplugged_ = remembered_faults_.load(std::memory_order_acquire);
    } else if (!previous_vbus_) {
        // Only faults followed by a confirmed unplug may expire on reconnection.
        remembered_faults_.fetch_and(~faults_seen_unplugged_, std::memory_order_acq_rel);
        faults_seen_unplugged_ = 0U;
        if (!policy_applied_) {
            ArmPolicyTimer();
        }
    }
    previous_vbus_ = vbus;
}

void BatteryPeripheral::NoteLatchedFaults(uint32_t bits) {
    bits &= kChargeFaultInterrupts;
    if (bits == 0U) {
        return;
    }
    faults_seen_unplugged_ &= ~bits;
    const uint32_t before = remembered_faults_.fetch_or(bits, std::memory_order_acq_rel);
    if ((before & bits) != bits) {
        ESP_LOGW(kTag, "charge faults 0x%06" PRIx32 " acknowledged on the PMU; a current raise stays blocked", bits);
    }
}

void BatteryPeripheral::PolicyStepOnExecutor() {
    if (policy_applied_) {
        (void)esp_timer_stop(policy_timer_);
        return;
    }
    drivers::Tg28Esp& pmu = pmic_.chip();
    Tg28EspStatus status{};
    Tg28EspCharger charger{};
    uint32_t interrupts = 0U;
    esp_err_t result = pmu.ReadStatus(status);
    if (result == ESP_OK) {
        result = pmu.ReadCharger(charger);
    }
    uint32_t missing_fault_enables = 0U;
    if (result == ESP_OK && charger.current_ma < kChargeCurrentMa) {
        // TG28 section 6.12.1 guarantees fault latching only for enabled interrupt sources.
        uint32_t enables = 0U;
        result = pmu.ReadInterruptEnables(enables);
        if (result == ESP_OK) {
            missing_fault_enables = kChargeFaultInterrupts & ~enables;
        }
    }
    if (result == ESP_OK && missing_fault_enables == 0U) {
        result = pmu.ReadInterrupts(interrupts);
    }
    // A fault acknowledged before a sleep still blocks a raise: the hardware bit is gone
    // but the condition it reported has not been shown to have cleared.
    interrupts |= remembered_faults_.load(std::memory_order_acquire);
    if (result != ESP_OK || missing_fault_enables != 0U || !ChargerHealthy(status, charger, interrupts)) {
        policy_stable_ = 0U;
    } else {
        if (charger.current_ma >= kChargeCurrentMa) {
            // Already at the board's current, or above it: a setpoint is never lowered.
            ESP_LOGI(kTag, "charge current %u mA needs no change", static_cast<unsigned>(charger.current_ma));
            policy_applied_ = true;
        } else {
            // The reading must hold still before anything is written.
            policy_stable_ = charger.current_ma == policy_previous_current_ ? policy_stable_ + 1U : 1U;
            policy_previous_current_ = charger.current_ma;
            if (policy_stable_ >= kPolicyStableSamples) {
                const uint16_t before = charger.current_ma;
                result = pmu.SetChargeCurrent(kChargeCurrentMa);
                uint16_t actual = 0U;
                if (result == ESP_OK) {
                    result = pmu.ReadChargeCurrent(actual);
                }
                if (result == ESP_OK && actual != kChargeCurrentMa) {
                    ESP_LOGE(kTag, "charge current read back %u mA, expected %u mA", static_cast<unsigned>(actual),
                             static_cast<unsigned>(kChargeCurrentMa));
                    result = ESP_ERR_INVALID_RESPONSE;
                }
                if (result == ESP_OK) {
                    ESP_LOGI(kTag, "charge current %u -> %u mA, read back %u mA", static_cast<unsigned>(before),
                             static_cast<unsigned>(kChargeCurrentMa), static_cast<unsigned>(actual));
                    policy_applied_ = true;
                } else {
                    // Put back what the PMU was set to, not a value assumed for it.
                    esp_err_t restore = pmu.SetChargeCurrent(before);
                    if (restore == ESP_OK) {
                        uint16_t restored = 0U;
                        restore = pmu.ReadChargeCurrent(restored);
                        if (restore == ESP_OK && restored != before) {
                            restore = ESP_ERR_INVALID_RESPONSE;
                        }
                    }
                    ESP_LOGE(kTag, "charge current update failed (%s); restore to %u mA: %s", esp_err_to_name(result),
                             static_cast<unsigned>(before), esp_err_to_name(restore));
                    policy_stable_ = 0U;
                }
            }
        }
    }
    if (policy_applied_) {
        (void)esp_timer_stop(policy_timer_);
        return;
    }
    if (++policy_ticks_ >= kPolicyMaxTicks) {
        (void)esp_timer_stop(policy_timer_);
        if (missing_fault_enables != 0U) {
            ESP_LOGW(kTag, "keeping charge current at %u mA: fault IRQ enables missing 0x%06" PRIx32,
                     static_cast<unsigned>(charger.current_ma), missing_fault_enables);
        } else if (result == ESP_OK && (interrupts & kChargeFaultInterrupts) != 0U) {
            ESP_LOGW(kTag, "charge current retained: TG28 fault events latched 0x%06" PRIx32,
                     interrupts & kChargeFaultInterrupts);
        } else if (result != ESP_OK) {
            ESP_LOGW(kTag, "guarded charge policy could not complete: %s", esp_err_to_name(result));
        } else {
            ESP_LOGW(kTag, "guarded %u mA charge policy not applied yet; retries when VBUS returns",
                     static_cast<unsigned>(kChargeCurrentMa));
        }
    }
}

void BatteryPeripheral::Publish(const device::BatterySnapshot& next) {
    portENTER_CRITICAL(&lock_);
    const device::BatterySnapshot previous = snapshot_;
    snapshot_ = next;
    const device::BatteryStateChangeSink sink = sink_;
    void* context = sink_context_;
    portEXIT_CRITICAL(&lock_);
    const bool changed = previous.percent != next.percent || previous.available != next.available ||
                         previous.charging != next.charging || previous.discharging != next.discharging ||
                         previous.charging_available != next.charging_available ||
                         previous.external_power_connected != next.external_power_connected ||
                         previous.external_power_available != next.external_power_available;
    if (changed && sink != nullptr) {
        sink(context);
    }
}

device::BatterySnapshot BatteryPeripheral::Snapshot() {
    portENTER_CRITICAL(&lock_);
    const device::BatterySnapshot current = snapshot_;
    portEXIT_CRITICAL(&lock_);
    return current;
}

void BatteryPeripheral::SetStateChangeSink(device::BatteryStateChangeSink sink, void* context) {
    portENTER_CRITICAL(&lock_);
    sink_ = sink;
    sink_context_ = context;
    portEXIT_CRITICAL(&lock_);
    if (sink != nullptr) {
        sink(context);
    }
}

}  // namespace micropixel::platform::candis
