// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/pmic.hpp"

#include <array>
#include <cinttypes>
#include <cstddef>
#include <span>

#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_pmic";
constexpr uint32_t kVoltageSettleMs = 10U;
constexpr uint32_t kChipIdAttempts = 3U;
// Indexed by Rail, for the logs.
constexpr std::array kRailNames{"ALDO1 display", "ALDO2 audio", "DC1SW expansion", "BLDO2 motor"};

using drivers::Tg28EspRail;

// Executor-side work for one rail transition. The state rides on the caller's stack; the
// executor only borrows it for the duration of an operation.
struct RailRequest final {
    drivers::Tg28Esp* pmu{};
    const RailSpec* spec{};
    uint16_t previous_millivolts{};
    bool already_enabled{};
    bool enable_attempted{};
    bool voltage_changed{};
};

// Reads the rail and programs the voltage while the
// output is still off. Enabling is a separate step so the caller can let a new setpoint
// settle without holding the I2C worker.
esp_err_t ProgramRail(void* argument) {
    auto& request = *static_cast<RailRequest*>(argument);
    bool enabled = false;
    ESP_RETURN_ON_ERROR(request.pmu->ReadRailEnabled(request.spec->rail, enabled), kTag, "read rail");
    request.already_enabled = enabled;
    if (request.spec->millivolts == 0U) {
        return ESP_OK;
    }
    uint16_t millivolts = 0U;
    ESP_RETURN_ON_ERROR(request.pmu->ReadRailMillivolts(request.spec->rail, millivolts), kTag, "read rail voltage");
    request.previous_millivolts = millivolts;
    if (enabled) {
        // A live rail is adopted only at the wanted setpoint; it is never re-programmed.
        return millivolts == request.spec->millivolts ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    if (millivolts == request.spec->millivolts) {
        return ESP_OK;
    }
    // Record the restore obligation before the write. A write that reached the chip but
    // whose I2C transaction then timed out would otherwise look like "nothing changed",
    // and the original setpoint would be lost for the rest of the boot. On an error the
    // rail is read back: if the new value landed, the obligation stands; if the readback
    // says the old value is still there, nothing was changed; and if the readback fails
    // too, the obligation stands as well — an unknown state is treated as "may have
    // landed", so the rollback tries the restore rather than skipping it.
    request.previous_millivolts = millivolts;
    esp_err_t status = request.pmu->SetRailMillivolts(request.spec->rail, request.spec->millivolts);
    if (status == ESP_OK) {
        request.voltage_changed = true;
        return ESP_OK;
    }
    uint16_t readback = 0U;
    if (request.pmu->ReadRailMillivolts(request.spec->rail, readback) == ESP_OK &&
        readback == request.previous_millivolts) {
        request.previous_millivolts = 0U;  // confirmed: the write did not land
    } else {
        request.voltage_changed = true;
        ESP_LOGW(kTag, "rail voltage write reported %s; treating the setpoint as changed", esp_err_to_name(status));
    }
    return status;
}

// Apply the BSP sequencing rule in the same I2C operation as the switch write.
esp_err_t CheckSwitchAllowed(const RailRequest& request) {
    if (request.spec->requires_aldo3_off) {
        bool aldo3_enabled = false;
        ESP_RETURN_ON_ERROR(request.pmu->ReadRailEnabled(Tg28EspRail::kAldo3, aldo3_enabled), kTag, "read ALDO3");
        ESP_RETURN_ON_FALSE(!aldo3_enabled, ESP_ERR_INVALID_STATE, kTag, "cannot switch DC1SW while ALDO3 is on");
    }
    return ESP_OK;
}

esp_err_t SwitchRailOn(void* argument) {
    auto& request = *static_cast<RailRequest*>(argument);
    if (request.already_enabled) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(CheckSwitchAllowed(request), kTag, "enable rail");
    request.enable_attempted = true;
    return request.pmu->SetRailEnabled(request.spec->rail, true);
}

esp_err_t VerifyRail(void* argument) {
    const auto& request = *static_cast<RailRequest*>(argument);
    bool enabled = false;
    ESP_RETURN_ON_ERROR(request.pmu->ReadRailEnabled(request.spec->rail, enabled), kTag, "read rail");
    ESP_RETURN_ON_FALSE(enabled, ESP_ERR_INVALID_RESPONSE, kTag, "rail did not enable");
    if (request.spec->millivolts == 0U) {
        return ESP_OK;
    }
    uint16_t millivolts = 0U;
    ESP_RETURN_ON_ERROR(request.pmu->ReadRailMillivolts(request.spec->rail, millivolts), kTag, "read rail voltage");
    ESP_RETURN_ON_FALSE(millivolts == request.spec->millivolts, ESP_ERR_INVALID_RESPONSE, kTag,
                        "rail setpoint is %" PRIu16 " mV, wanted %" PRIu16 " mV", millivolts, request.spec->millivolts);
    return ESP_OK;
}

// Restores the previous setpoint only once the output is confirmed off. Writing a voltage
// to a rail that may still be enabled programs a live output for a load it no longer
// serves; the old setpoint stays in the ledger and DisableRail applies it later.
esp_err_t SwitchRailOff(void* argument) {
    const auto& request = *static_cast<RailRequest*>(argument);
    ESP_RETURN_ON_ERROR(CheckSwitchAllowed(request), kTag, "disable rail");
    esp_err_t status = request.pmu->SetRailEnabled(request.spec->rail, false);
    if (status != ESP_OK) {
        return status;
    }
    bool enabled = true;
    ESP_RETURN_ON_ERROR(request.pmu->ReadRailEnabled(request.spec->rail, enabled), kTag, "read rail after disable");
    ESP_RETURN_ON_FALSE(!enabled, ESP_ERR_INVALID_RESPONSE, kTag, "rail did not disable");
    if (request.voltage_changed) {
        status = request.pmu->SetRailMillivolts(request.spec->rail, request.previous_millivolts);
    }
    return status;
}

}  // namespace

esp_err_t Pmic::Attach(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor) {
    if (bus == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (executor_ != nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    // The datasheet's bus settings, and the permission the board needs for its one
    // protected operation: the power-off the Host asks for. Nothing else in the
    // charger or protection configuration is changed by this board.
    drivers::Tg28Esp::Config config{};
    config.allow_protection_changes = true;
    ESP_RETURN_ON_ERROR(chip_.Attach(bus, config), kTag, "attach TG28");
    // The first transfer after a power-on can NACK. Nothing has been written yet, so a
    // retry is safe.
    esp_err_t status = ESP_FAIL;
    uint8_t chip_id = 0U;
    for (uint32_t attempt = 0U; attempt < kChipIdAttempts; ++attempt) {
        chip_id = 0U;
        status = chip_.ReadChipId(chip_id);
        if (status == ESP_OK && chip_id != drivers::tg28_esp_defaults::kChipId) {
            status = ESP_ERR_INVALID_RESPONSE;
        }
        if (status == ESP_OK) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10U));
    }
    if (status != ESP_OK) {
        // The log keeps the bus error, so a silent chip is told apart from a foreign one.
        ESP_LOGE(kTag, "no TG28 at I2C 0x%02x: %s (id 0x%02x)", drivers::tg28_esp_defaults::kI2cAddress,
                 esp_err_to_name(status), chip_id);
        return status;
    }
    executor_ = &executor;
    ESP_LOGI(kTag, "TG28 identity verified at I2C 0x%02x", drivers::tg28_esp_defaults::kI2cAddress);
    return ESP_OK;
}

esp_err_t Pmic::Invoke(Priority priority, Operation operation, void* context) {
    if (executor_ == nullptr || operation == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return executor_->Invoke(priority, operation, context);
}

bool Pmic::Post(Priority priority, Operation operation, void* context) {
    return executor_ != nullptr && operation != nullptr && executor_->Post(priority, operation, context);
}

namespace {

esp_err_t PowerOffOnExecutor(void* argument) { return static_cast<Pmic*>(argument)->chip().RequestPowerOff(); }

}  // namespace

esp_err_t Pmic::RequestPowerOff() {
    if (executor_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return Invoke(Priority::kNormal, PowerOffOnExecutor, this);
}

PowerController::~PowerController() {
    if (lock_ != nullptr) {
        vSemaphoreDelete(lock_);
    }
}

esp_err_t PowerController::Attach(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor) {
    if (lock_ == nullptr) {
        lock_ = xSemaphoreCreateMutex();
        if (lock_ == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }
    return pmic_.Attach(bus, executor);
}

esp_err_t PowerController::Run(buses::I2cExecutor::Priority priority, Pmic::Operation operation, void* context) {
    return pmic_.Invoke(priority, operation, context);
}

esp_err_t PowerController::RunRetry(buses::I2cExecutor::Priority priority, Pmic::Operation operation, void* context) {
    // A full executor queue surfaces as ESP_ERR_NO_MEM. Rail switching is a couple of
    // I2C transactions and the queue drains in microseconds, so retrying is both safe
    // and much cheaper than letting a caller conclude the rail hardware is unavailable.
    constexpr uint32_t kAttempts = 4U;
    esp_err_t status = ESP_FAIL;
    for (uint32_t attempt = 0U; attempt < kAttempts; ++attempt) {
        status = Run(priority, operation, context);
        if (status != ESP_ERR_NO_MEM) {
            return status;
        }
        vTaskDelay(pdMS_TO_TICKS(2U));
    }
    return status;
}

esp_err_t PowerController::EnableRail(Rail rail) {
    const size_t index = static_cast<size_t>(rail);
    ESP_RETURN_ON_FALSE(index < kRails.size(), ESP_ERR_INVALID_ARG, kTag, "unknown rail");
    ESP_RETURN_ON_FALSE(lock_ != nullptr, ESP_ERR_INVALID_STATE, kTag, "PMIC is not attached");
    const uint8_t bit = static_cast<uint8_t>(1U << index);
    const RailSpec& spec = kRails[index];
    drivers::Tg28Esp* pmu = &pmic_.chip();

    esp_err_t status = xSemaphoreTake(lock_, portMAX_DELAY) == pdTRUE ? ESP_OK : ESP_FAIL;
    if (status != ESP_OK) {
        return status;
    }
    if ((cleanup_pending_mask_ & bit) != 0U) {
        status = DisableRailLocked(index);
        if (status != ESP_OK) {
            (void)xSemaphoreGive(lock_);
            return status;
        }
    }
    RailRequest request{.pmu = pmu, .spec = &spec};
    status = RunRetry(buses::I2cExecutor::Priority::kNormal, ProgramRail, &request);
    if (status == ESP_OK && request.voltage_changed) {
        vTaskDelay(pdMS_TO_TICKS(kVoltageSettleMs));
    }
    bool switched_on = false;
    if (status == ESP_OK) {
        status = RunRetry(buses::I2cExecutor::Priority::kNormal, SwitchRailOn, &request);
        if (request.enable_attempted && !request.already_enabled) {
            // Book the rail the moment the enable was written, before verification. A bus
            // error after a write that reached the chip leaves the output on with no record,
            // and DisableRail only lowers rails on record — that is exactly how an audio
            // rail stays up through sleep. Over-recording is harmless: disable is idempotent.
            raised_mask_ |= bit;
            previous_millivolts_[index] = request.voltage_changed ? request.previous_millivolts : 0U;
            switched_on = true;
            if (status == ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(spec.settle_ms));
            }
        }
    }
    if (status == ESP_OK) {
        status = RunRetry(buses::I2cExecutor::Priority::kNormal, VerifyRail, &request);
    }
    if (status != ESP_OK) {
        if (request.enable_attempted || request.voltage_changed || switched_on) {
            const esp_err_t lowered = RunRetry(buses::I2cExecutor::Priority::kNormal, SwitchRailOff, &request);
            if (lowered != ESP_OK) {
                // Keep the ledger entry when the rollback could not finish. Clearing it
                // would hide a possibly live output, or a setpoint still waiting to be
                // restored, from DisableRail — which only touches rails on record. The
                // next DisableRail retries the shutdown and the restore together.
                raised_mask_ |= bit;
                cleanup_pending_mask_ |= bit;
                previous_millivolts_[index] =
                    request.voltage_changed ? request.previous_millivolts : previous_millivolts_[index];
                ESP_LOGE(kTag, "%s rollback incomplete: %s; it stays recorded for the next disable", kRailNames[index],
                         esp_err_to_name(lowered));
                (void)xSemaphoreGive(lock_);
                return status;
            }
        }
        if (switched_on) {
            raised_mask_ &= static_cast<uint8_t>(~bit);
            previous_millivolts_[index] = 0U;
        }
        (void)xSemaphoreGive(lock_);
        return status;
    }
    if (switched_on) {
        ESP_LOGI(kTag, "%s enabled (%u mV setpoint)", kRailNames[index], static_cast<unsigned>(spec.millivolts));
    }
    (void)xSemaphoreGive(lock_);
    return ESP_OK;
}

esp_err_t PowerController::PowerOnAudio() {
    // The whole rail sequence is retried, not just each I2C transaction: a rail that is
    // ramping can verify low once and fine the next time, and the cost of a retry is a
    // few milliseconds while the cost of a reported failure is audio for the whole boot.
    constexpr uint32_t kAttempts = 3U;
    esp_err_t status = ESP_FAIL;
    for (uint32_t attempt = 1U; attempt <= kAttempts; ++attempt) {
        status = EnableRail(Rail::kAudio);
        if (status == ESP_OK) {
            return ESP_OK;
        }
        ESP_LOGW(kTag, "audio rail attempt %" PRIu32 "/%" PRIu32 " failed: %s", attempt, kAttempts,
                 esp_err_to_name(status));
        vTaskDelay(pdMS_TO_TICKS(10U));
    }
    return status;
}

esp_err_t PowerController::DisableRail(Rail rail) {
    const size_t index = static_cast<size_t>(rail);
    ESP_RETURN_ON_FALSE(index < kRails.size(), ESP_ERR_INVALID_ARG, kTag, "unknown rail");
    ESP_RETURN_ON_FALSE(lock_ != nullptr, ESP_ERR_INVALID_STATE, kTag, "PMIC is not attached");
    if (xSemaphoreTake(lock_, portMAX_DELAY) != pdTRUE) {
        return ESP_FAIL;
    }
    const esp_err_t status = DisableRailLocked(index);
    (void)xSemaphoreGive(lock_);
    return status;
}

esp_err_t PowerController::DisableRailLocked(size_t index) {
    const uint8_t bit = static_cast<uint8_t>(1U << index);
    if ((raised_mask_ & bit) == 0U) {
        return ESP_OK;
    }
    RailRequest request{.pmu = &pmic_.chip(),
                        .spec = &kRails[index],
                        .previous_millivolts = previous_millivolts_[index],
                        .voltage_changed = previous_millivolts_[index] != 0U};
    const esp_err_t status = RunRetry(buses::I2cExecutor::Priority::kNormal, SwitchRailOff, &request);
    if (status != ESP_OK) {
        cleanup_pending_mask_ |= bit;
        return status;
    }
    raised_mask_ &= static_cast<uint8_t>(~bit);
    cleanup_pending_mask_ &= static_cast<uint8_t>(~bit);
    previous_millivolts_[index] = 0U;
    ESP_LOGI(kTag, "%s disabled", kRailNames[index]);
    return ESP_OK;
}

esp_err_t PowerController::RestoreOutputsEntry(void* context) {
    return static_cast<PowerController*>(context)->RestoreOutputsOnExecutor();
}

// I2C executor only. What was found on is logged before anything is switched, so a
// restore that fails still leaves the evidence in the log.
esp_err_t PowerController::RestoreOutputsOnExecutor() {
    drivers::Tg28Esp& chip = pmic_.chip();
    uint8_t outputs = 0U;
    bool second_switch_on = false;
    ESP_RETURN_ON_ERROR(chip.ReadOutputEnables(outputs), kTag, "read output enables");
    ESP_RETURN_ON_ERROR(chip.ReadRailEnabled(Tg28EspRail::kDc4sw, second_switch_on), kTag, "read DC4SW");
    if (outputs == 0U && !second_switch_on) {
        return ESP_OK;
    }
    ESP_LOGW(kTag, "outputs left on by the previous run: REG90 0x%02x, DC4SW %s", outputs,
             second_switch_on ? "on" : "off");
    // The supplies a camera on the Dock uses go off in the reverse of the order the BSP
    // brings them up, and ALDO3 goes off before the expansion switch: the BSP does not
    // switch DC1SW off while ALDO3 is on.
    constexpr Tg28EspRail kCameraSupplies[]{Tg28EspRail::kAldo4, Tg28EspRail::kAldo3, Tg28EspRail::kBldo1};
    for (const Tg28EspRail rail : kCameraSupplies) {
        ESP_RETURN_ON_ERROR(chip.SetRailEnabled(rail, false), kTag, "disable camera rail %u",
                            static_cast<unsigned>(rail));
        bool enabled = true;
        ESP_RETURN_ON_ERROR(chip.ReadRailEnabled(rail, enabled), kTag, "read camera rail %u",
                            static_cast<unsigned>(rail));
        ESP_RETURN_ON_FALSE(!enabled, ESP_ERR_INVALID_RESPONSE, kTag, "camera rail %u is still on",
                            static_cast<unsigned>(rail));
    }
    ESP_RETURN_ON_ERROR(chip.RestorePowerOn(drivers::kOutputsDomain), kTag, "disable remaining outputs");
    ESP_RETURN_ON_ERROR(chip.ReadOutputEnables(outputs), kTag, "verify output enables");
    ESP_RETURN_ON_ERROR(chip.ReadRailEnabled(Tg28EspRail::kDc4sw, second_switch_on), kTag, "verify DC4SW");
    ESP_RETURN_ON_FALSE(outputs == 0U && !second_switch_on, ESP_ERR_INVALID_RESPONSE, kTag,
                        "outputs still enabled: REG90 0x%02x, DC4SW %d", outputs, second_switch_on);
    ESP_LOGI(kTag, "every LDO and switch is off, the power-on state");
    return ESP_OK;
}

esp_err_t PowerController::RestoreOutputDefaults() {
    return Run(buses::I2cExecutor::Priority::kNormal, RestoreOutputsEntry, this);
}

}  // namespace micropixel::platform::candis
