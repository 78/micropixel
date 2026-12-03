#pragma once

#include <array>
#include <cstdint>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "platform/audio/audio_power_controller.hpp"
#include "platform/buses/i2c_executor.hpp"
#include "platform/drivers/power/tg28_esp.hpp"

namespace micropixel::platform::candis {

// TG28 REG40[3:0] and REG42[2:0]. These IRQ sources must be observable before a charge-current increase.
inline constexpr uint32_t kChargeFaultInterrupts =
    drivers::kBatteryColdWork | drivers::kBatteryHotWork | drivers::kBatteryColdCharge | drivers::kBatteryHotCharge |
    drivers::kBatteryOverVoltage | drivers::kChargerTimeout | drivers::kDieHot;

// One session with the TG28 PMU. The driver keeps no lock of its own, so every register
// access is submitted to the shared I2C executor: the single worker makes each
// read-modify-write sequence atomic with respect to all other PMU callers.
class Pmic final {
   public:
    using Priority = buses::I2cExecutor::Priority;
    using Operation = buses::I2cExecutor::Operation;

    [[nodiscard]] esp_err_t Attach(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor);
    [[nodiscard]] bool attached() const { return executor_ != nullptr; }
    // Blocking. `operation` runs on the executor; only that code may call chip().
    [[nodiscard]] esp_err_t Invoke(Priority priority, Operation operation, void* context);
    [[nodiscard]] bool Post(Priority priority, Operation operation, void* context);
    // I2C executor only.
    [[nodiscard]] drivers::Tg28Esp& chip() { return chip_; }
    // The supply may drop before the transaction is acknowledged.
    [[nodiscard]] esp_err_t RequestPowerOff();

   private:
    drivers::Tg28Esp chip_{};
    buses::I2cExecutor* executor_{};
};

enum class Rail : uint8_t { kDisplay, kAudio, kExpansion, kMotor };

struct RailSpec final {
    drivers::Tg28EspRail rail;
    // Zero for a switch that follows its upstream converter.
    uint16_t millivolts;
    uint32_t settle_ms;
    // The rule the Candis BSP keeps for the expansion switch: it is not switched on
    // while ALDO3 is on, and not switched off while ALDO3 is on. The datasheet does not
    // state the rule; this board keeps it as the BSP validated it.
    bool requires_aldo3_off;
};

inline constexpr std::array kRails{
    RailSpec{drivers::Tg28EspRail::kAldo1, 3300U, 150U, false},  // display and touch
    RailSpec{drivers::Tg28EspRail::kAldo2, 3300U, 100U, false},  // ES8389 codec
    RailSpec{drivers::Tg28EspRail::kDc1sw, 0U, 20U, true},       // Dock EEPROM, BMI270, card, module slots
    RailSpec{drivers::Tg28EspRail::kBldo2, 2700U, 20U, false},   // Dock motor
};

// Board power rails. Enable/Disable are idempotent: a rail that is already at its setpoint
// is adopted, not re-programmed, and only a rail this controller raised is lowered again.
// Settling delays run on the calling task, never on the I2C worker, so touch and IMU
// traffic is not held behind a rail ramp.
class PowerController final : public audio::AudioPowerController {
   public:
    PowerController() = default;
    PowerController(const PowerController&) = delete;
    PowerController& operator=(const PowerController&) = delete;
    ~PowerController();

    [[nodiscard]] esp_err_t Attach(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor);
    [[nodiscard]] Pmic& pmic() { return pmic_; }
    [[nodiscard]] esp_err_t EnableRail(Rail rail);
    [[nodiscard]] esp_err_t DisableRail(Rail rail);
    [[nodiscard]] esp_err_t RequestPowerOff() { return pmic_.RequestPowerOff(); }
    // Reads and logs the PMU configuration once, without writing anything:
    // supply and charger state, rails, gauge, interrupt masks and key timing.
    // The log is what a battery or charging question is answered from.
    void LogDiagnostics();
    // Call once at boot, before the first rail is enabled. The output enables of the PMU
    // survive a reset of the SoC, so a reboot, or a flash followed by a reset, starts with
    // the rails the previous firmware left on. This switches every LDO and switch off, the
    // power-on state of the datasheet, and logs what was found on.
    [[nodiscard]] esp_err_t RestoreOutputDefaults();

    // The audio engine treats one failure here as fatal for the whole boot (it latches
    // kFailed and every App start then fails until a reboot), so the audio rail is
    // re-attempted as a whole before a failure is ever reported.
    [[nodiscard]] esp_err_t PowerOnAudio() override;
    [[nodiscard]] esp_err_t PowerOffAudio() override { return DisableRail(Rail::kAudio); }

   private:
    [[nodiscard]] esp_err_t Run(buses::I2cExecutor::Priority priority, Pmic::Operation operation, void* context);
    // Run with a short retry on the executor's queue-full error. Invoke() reports a full
    // per-priority job queue as ESP_ERR_NO_MEM, which is transient backpressure and must
    // never be mistaken for a real allocation failure by callers (the audio engine latches
    // its whole subsystem off when EnableRail reports that error).
    [[nodiscard]] esp_err_t RunRetry(buses::I2cExecutor::Priority priority, Pmic::Operation operation, void* context);
    static esp_err_t DiagnosticsEntry(void* context);
    static esp_err_t RestoreOutputsEntry(void* context);
    // I2C executor only.
    void LogDiagnosticsOnExecutor();
    [[nodiscard]] esp_err_t RestoreOutputsOnExecutor();

    Pmic pmic_{};
    SemaphoreHandle_t lock_{};
    // Bit per Rail: this controller raised the rail and may lower it again.
    uint8_t raised_mask_{};
    uint8_t cleanup_pending_mask_{};
    [[nodiscard]] esp_err_t DisableRailLocked(size_t index);
    // Setpoint each raised rail had before it was re-programmed, zero when unchanged.
    std::array<uint16_t, kRails.size()> previous_millivolts_{};
};

}  // namespace micropixel::platform::candis
