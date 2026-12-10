// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "driver/i2c_master.h"
#include "esp_err.h"

namespace micropixel::platform::drivers {

// Power rails in the order of their enable bits. DCDC1 to DCDC4 are in REG80,
// the LDOs and the two switches in REG90 and REG91.
enum class Tg28EspRail : uint8_t {
    kDcdc1,
    kDcdc2,
    kDcdc3,
    kDcdc4,
    kAldo1,
    kAldo2,
    kAldo3,
    kAldo4,
    kBldo1,
    kBldo2,
    kCpusldo,
    // Switches that follow DCDC1 and DCDC4; they have no voltage register.
    kDc1sw,
    kDc4sw,
};

enum class Tg28EspBatteryDirection : uint8_t {
    kStandby,
    kCharging,
    kDischarging,
    kReserved,
};

enum class Tg28EspChargeState : uint8_t {
    kTrickle,
    kPrecharge,
    kConstantCurrent,
    kConstantVoltage,
    kDone,
    kNotCharging,
    // 110 and 111 are reserved in the controller; a reading never maps here.
    kUnknown,
};

enum class Tg28EspAdcChannel : uint8_t {
    kVbat = 1U << 0U,
    kTs = 1U << 1U,
    kVbus = 1U << 2U,
    kVsys = 1U << 3U,
    kDie = 1U << 4U,
    kGp = 1U << 5U,
};

enum class Tg28EspWatchdogAction : uint8_t {
    kIrq,
    kSystemReset,
    kSystemResetAndPwrokLow,
    kPowerCycleRails,
};

enum class Tg28EspChgledMode : uint8_t {
    kTypeA,
    kTypeB,
    kManual,
};

enum class Tg28EspChgledOutput : uint8_t {
    kHighImpedance,
    kBlink1Hz,
    kBlink4Hz,
    kLow,
};

struct Tg28EspStatus final {
    bool vbus_good{};
    bool batfet_open{};
    bool battery_present{};
    bool battery_active{};
    bool thermal_regulation{};
    bool input_current_limit{};
    Tg28EspBatteryDirection direction{};
    bool system_on{};
    bool input_voltage_limit{};
    Tg28EspChargeState charge_state{};
};

struct Tg28EspCharger final {
    uint16_t input_limit_ma{};
    uint16_t input_limit_mv{};
    uint16_t precharge_ma{};
    uint16_t current_ma{};
    uint16_t termination_ma{};
    uint16_t voltage_mv{};
    bool termination_enabled{};
    bool enabled{};
    bool detection_enabled{};
    bool ts_protection_selected{};
    bool jeita_enabled{};
    bool precharge_timer_enabled{};
    bool charge_timer_enabled{};
};

struct Tg28EspGaugeConfig final {
    bool enabled{};
    bool sram_selected{};
    bool parameter_access_enabled{};
};

struct Tg28EspPowerKeyTiming final {
    uint16_t on_ms{};
    uint16_t irq_ms{};
    uint16_t off_ms{};
};

struct Tg28EspSleepConfig final {
    bool irq_wakeup{};
    bool pull_pwrok_low{};
    bool restore_previous_voltage{};
};

struct Tg28EspChgled final {
    bool enabled{};
    Tg28EspChgledMode mode{};
    Tg28EspChgledOutput output{};
};

struct Tg28EspWatchdog final {
    bool enabled{};
    uint16_t seconds{};
    Tg28EspWatchdogAction action{};
};

struct Tg28EspSafetyTimer final {
    uint16_t precharge_min{};
    uint16_t charge_hr{};
    bool precharge_enabled{};
    bool charge_enabled{};
    bool slow_under_limiting{};
};

// REG10, beside the two power commands.
struct Tg28EspPowerControl final {
    // Internal off-discharge when an output is switched off.
    bool off_discharge_enabled{};
    // Pulling PWROK low restarts the system.
    bool pwrok_low_restarts{};
    // A power key held for 16 s shuts the PMU.
    bool power_key_16s_shuts_down{};
};

// REG13: the die temperature warning that precedes the 145 C shut-down.
struct Tg28EspDieProtection final {
    uint16_t warning_celsius{};
    bool enabled{};
};

// REG22: what switches the PMU off.
struct Tg28EspPowerOffPolicy final {
    bool die_over_temperature_enabled{};
    bool power_key_enabled{};
    // True restarts the system instead of powering off when the key is held.
    bool power_key_restarts{};
};

// REG23: the DCDC faults that switch the PMU off. The array is indexed by the
// DCDC number less one.
struct Tg28EspDcdcProtection final {
    bool over_voltage_powers_off{};
    std::array<bool, 4U> under_voltage_powers_off{};
};

// REG25.
struct Tg28EspPwrok final {
    // PWROK is checked 128 ms after every output is valid.
    bool pin_checked{};
    // Power-off follows the release of PWROK by 4 ms.
    bool power_off_delayed{};
    // Outputs are switched off in the reverse of the startup order.
    bool power_off_reversed{};
    // 8, 16, 32 or 64 ms.
    uint16_t delay_ms{};
};

// REG28 to REG2B: the startup step that raises each output when the fast sequence
// is used. Zero leaves the output out of the sequence.
struct Tg28EspFastPowerOn final {
    std::array<uint8_t, 13U> step{};
    bool enabled{};
    bool fast_wakeup{};
};

// REG50: what the TS pin does and the current source that biases a thermistor.
enum class Tg28EspTsCurrentSource : uint8_t {
    kOff,
    // On while the TS channel of the ADC is enabled.
    kWithAdcChannel,
    // On only while the TS channel is being converted.
    kOnlyWhileSampling,
    kAlwaysOn,
};

struct Tg28EspTsControl final {
    // True when TS is a plain input that does not affect the charger.
    bool fixed_input{};
    Tg28EspTsCurrentSource current_source{};
    uint8_t current_ua{};
};

// REG52 to REG57: the TS voltages at which charging and working stop, in millivolts.
struct Tg28EspTemperatureThresholds final {
    uint16_t rise_hysteresis_mv{};
    uint16_t fall_hysteresis_mv{};
    uint16_t charge_low_mv{};
    uint16_t charge_high_mv{};
    uint16_t work_low_mv{};
    uint16_t work_high_mv{};
};

// REG58 to REG5B: the JEITA profile, in the TS voltages of the cool and warm points.
struct Tg28EspJeita final {
    bool enabled{};
    bool warm_current_halved{};
    bool cool_current_halved{};
    // 0, 1 or 2 charge-voltage steps below the programmed one.
    uint8_t warm_voltage_steps{};
    uint8_t cool_voltage_steps{};
    uint16_t cool_mv{};
    uint16_t warm_mv{};
};

// One register whose value is not the power-on value of the datasheet.
struct Tg28EspPowerOnDifference final {
    uint8_t address{};
    uint8_t expected{};
    uint8_t actual{};
    // True when every differing bit is one the one-time configuration programs:
    // a customized chip, rather than a setting changed since power-on.
    bool programmed{};
};

// Interrupt flags of the three status banks, bank 0 in bits 0 to 7, bank 1 in
// bits 8 to 15 and bank 2 in bits 16 to 23.
enum Tg28EspInterrupt : uint32_t {
    kBatteryColdWork = 1U << 0U,
    kBatteryHotWork = 1U << 1U,
    kBatteryColdCharge = 1U << 2U,
    kBatteryHotCharge = 1U << 3U,
    kNewStateOfCharge = 1U << 4U,
    kGaugeWatchdog = 1U << 5U,
    kStateOfChargeLevel1 = 1U << 6U,
    kStateOfChargeLevel2 = 1U << 7U,
    kPowerOnRising = 1U << 8U,
    kPowerOnFalling = 1U << 9U,
    kPowerOnLong = 1U << 10U,
    kPowerOnShort = 1U << 11U,
    kBatteryRemove = 1U << 12U,
    kBatteryInsert = 1U << 13U,
    kVbusRemove = 1U << 14U,
    kVbusInsert = 1U << 15U,
    kBatteryOverVoltage = 1U << 16U,
    kChargerTimeout = 1U << 17U,
    kDieHot = 1U << 18U,
    kChargeStart = 1U << 19U,
    kChargeDone = 1U << 20U,
    kLdoOverCurrent = 1U << 22U,
    kWatchdogExpire = 1U << 23U,
};
// Bit 21 of the status is reserved and must stay 0 in every write.
inline constexpr uint32_t kTg28EspInterruptAll = 0xdfffffU;

// Sources that switched the PMU on, in REG20.
enum Tg28EspPowerOnSource : uint8_t {
    kPowerOnKeyHeld = 1U << 0U,         // POWERON low for the on level
    kPowerOnIrqPin = 1U << 1U,          // IRQ pin pulled down
    kPowerOnVbus = 1U << 2U,            // VBUS inserted and good
    kPowerOnBatteryVoltage = 1U << 3U,  // battery above 3.3 V while charging
    kPowerOnBatteryInsert = 1U << 4U,   // battery inserted and good
    kPowerOnEnablePin = 1U << 5U,       // POWERON held high in EN mode
};

// Sources that switched the PMU off, in REG21.
enum Tg28EspPowerOffSource : uint8_t {
    kPowerOffKeyHeld = 1U << 0U,    // POWERON pulled down for the off level
    kPowerOffSoftware = 1U << 1U,   // REG10[0] or REG10[1]
    kPowerOffEnablePin = 1U << 2U,  // POWERON held low in EN mode
    kPowerOffVsysLow = 1U << 3U,    // VSYS below the power-off threshold
    kPowerOffVbusOverVoltage = 1U << 4U,
    kPowerOffDcdcUnderVoltage = 1U << 5U,
    kPowerOffDcdcOverVoltage = 1U << 6U,
    kPowerOffDieOverTemperature = 1U << 7U,
};

// Domains of the datasheet's power-on configuration, for FindPowerOnDifferences()
// and RestorePowerOn().
enum Tg28EspDomain : uint32_t {
    kPowerControlDomain = 1U << 0U,        // REG10, REG12 to REG14
    kChargerDomain = 1U << 1U,             // REG15, REG16, REG18, REG61 to REG65, REG67 to REG6A
    kGaugeDomain = 1U << 2U,               // REG1A, REG A2
    kWatchdogDomain = 1U << 3U,            // REG19
    kPowerKeyDomain = 1U << 4U,            // REG22 to REG25, REG27
    kSleepDomain = 1U << 5U,               // REG26
    kFastPowerOnDomain = 1U << 6U,         // REG28 to REG2B
    kAdcDomain = 1U << 7U,                 // REG30
    kInterruptDomain = 1U << 8U,           // REG40 to REG42
    kBatteryTemperatureDomain = 1U << 9U,  // REG50 to REG5C
    kDcdcControlDomain = 1U << 10U,        // REG80[6:5], REG81
    // Every LDO and switch off, as at power-on. The DCDCs that feed the MCU are
    // never part of it.
    kOutputsDomain = 1U << 11U,  // REG90, REG91
    // The converters that power the MCU and the PMU bus. FindPowerOnDifferences()
    // reports them; RestorePowerOn() refuses to write them whatever it is asked.
    kSystemConvertersDomain = 1U << 12U,  // REG80[3:0], REG82, REG85
    // Every domain but the output switches. Whether each one may be written is
    // still the caller's decision: the power key domain holds the power-off policy.
    kAllDomainsExceptOutputs = kPowerControlDomain | kChargerDomain | kGaugeDomain | kWatchdogDomain | kPowerKeyDomain |
                               kSleepDomain | kFastPowerOnDomain | kAdcDomain | kInterruptDomain |
                               kBatteryTemperatureDomain | kDcdcControlDomain,
};

// The power-on configuration of TG28-ESP, register by register, from the Reset
// and Default columns of TG28-ESP datasheet V1.0 section 6.13.2.
//
// Two kinds of bits make up a register's power-on value:
//   - fixed bits, whose reset value the datasheet states;
//   - bits the chip's one-time configuration programs, marked EFUSE in the
//     datasheet. A standard TG28-ESP holds the values of Table 6-3 and Table 6-4;
//     a customized chip can hold others.
// Read-only registers, status registers and command-only registers are not listed.
namespace tg28_esp_defaults {

inline constexpr uint8_t kChipId = 0x4aU;
inline constexpr uint8_t kI2cAddress = 0x34U;

struct Register final {
    uint8_t address{};
    // The power-on value of every bit in `mask`.
    uint8_t value{};
    // The bits this entry covers: those that are writable and have a power-on value.
    uint8_t mask{};
    // The subset of `mask` the one-time configuration programs.
    uint8_t programmed{};
    Tg28EspDomain domain{};
};

inline constexpr Register kRegisters[]{
    {0x04U, 0x00U, 0xffU, 0x00U, kPowerControlDomain},  // REG04 to REG07 data buffer
    {0x10U, 0x30U, 0xffU, 0x00U, kPowerControlDomain},  // off-discharge on, PWROK restarts
    {0x12U, 0x00U, 0x08U, 0x00U, kPowerControlDomain},  // BATFET off when powered off
    {0x13U, 0x03U, 0x07U, 0x00U, kPowerControlDomain},  // die warning 125 C, detect on
    {0x14U, 0x05U, 0x07U, 0x00U, kPowerControlDomain},  // minimum system voltage 3.7 V
    {0x15U, 0x06U, 0x0fU, 0x00U, kChargerDomain},       // VINDPM 4.36 V
    {0x16U, 0x04U, 0x07U, 0x00U, kChargerDomain},       // input limit 1500 mA
    {0x18U, 0x0aU, 0x0fU, 0x00U, kChargerDomain},       // cell charge and gauge on
    {0x19U, 0x06U, 0x3fU, 0x00U, kWatchdogDomain},      // off, 64 s, interrupt only
    {0x1aU, 0xa1U, 0xffU, 0x00U, kGaugeDomain},         // warnings at 15 % and 1 %
    {0x1bU, 0x00U, 0x0cU, 0x00U, kPowerControlDomain},  // GPIO1 high impedance
    {0x22U, 0x06U, 0x07U, 0x00U, kPowerKeyDomain},      // die and key power-off on, key powers off
    {0x23U, 0x3fU, 0x3fU, 0x00U, kPowerKeyDomain},      // DCDC over and under voltage power off
    {0x24U, 0x00U, 0x07U, 0x07U, kPowerKeyDomain},      // VSYS power-off threshold: EFUSE
    {0x25U, 0x18U, 0x1cU, 0x00U, kPowerKeyDomain},      // PWROK checked, power-off delayed
    {0x25U, 0x00U, 0x03U, 0x03U, kPowerKeyDomain},      // PWROK delay: EFUSE
    {0x26U, 0x08U, 0x1fU, 0x00U, kSleepDomain},         // PWROK low on wake
    {0x27U, 0x15U, 0x3fU, 0x00U, kPowerKeyDomain},      // 512 ms on, 1.5 s irq, 6 s off
    {0x28U, 0x00U, 0xffU, 0x00U, kFastPowerOnDomain},   // no fast sequence
    {0x29U, 0x00U, 0xffU, 0x00U, kFastPowerOnDomain},
    {0x2aU, 0x00U, 0xffU, 0x00U, kFastPowerOnDomain},
    {0x2bU, 0x00U, 0xcfU, 0x00U, kFastPowerOnDomain},
    {0x30U, 0x03U, 0x3fU, 0x00U, kAdcDomain},  // VBAT and TS channels on
    {0x40U, 0xffU, 0xffU, 0x00U, kInterruptDomain},
    {0x41U, 0xfcU, 0xffU, 0x00U, kInterruptDomain},           // PWRON edges off
    {0x42U, 0x5fU, 0xdfU, 0x00U, kInterruptDomain},           // LDO over-current on, watchdog off; bit 5 is reserved
    {0x50U, 0x02U, 0x03U, 0x00U, kBatteryTemperatureDomain},  // 50 uA into TS
    {0x50U, 0x00U, 0x1cU, 0x1cU, kBatteryTemperatureDomain},  // TS function and source: EFUSE
    {0x52U, 0x02U, 0xffU, 0x00U, kBatteryTemperatureDomain},  // 32 mV hysteresis rising
    {0x53U, 0x01U, 0xffU, 0x00U, kBatteryTemperatureDomain},  // 4 mV hysteresis falling
    {0x54U, 0x29U, 0xffU, 0x00U, kBatteryTemperatureDomain},  // charge low threshold
    {0x55U, 0x58U, 0xffU, 0x00U, kBatteryTemperatureDomain},  // charge high threshold
    {0x56U, 0x3eU, 0xffU, 0x00U, kBatteryTemperatureDomain},  // work low threshold
    {0x57U, 0x4cU, 0xffU, 0x00U, kBatteryTemperatureDomain},  // work high threshold
    {0x58U, 0x00U, 0x01U, 0x01U, kBatteryTemperatureDomain},  // JEITA: EFUSE
    {0x59U, 0x14U, 0x5fU, 0x00U, kBatteryTemperatureDomain},  // cool current halved, warm voltage one gear down
    {0x5aU, 0x37U, 0xffU, 0x00U, kBatteryTemperatureDomain},  // cool at about 10 C
    {0x5bU, 0x1eU, 0xffU, 0x00U, kBatteryTemperatureDomain},  // warm at about 45 C
    {0x5cU, 0x02U, 0x3fU, 0x00U, kBatteryTemperatureDomain},
    {0x61U, 0x05U, 0x0fU, 0x00U, kChargerDomain},           // precharge 125 mA
    {0x62U, 0x09U, 0x1fU, 0x1fU, kChargerDomain},           // 300 mA: Table 6-4, EFUSE
    {0x63U, 0x15U, 0x1fU, 0x00U, kChargerDomain},           // termination 125 mA, enabled
    {0x64U, 0x03U, 0x07U, 0x00U, kChargerDomain},           // 4.2 V
    {0x65U, 0x02U, 0x03U, 0x00U, kChargerDomain},           // thermal regulation at 100 C
    {0x67U, 0xd4U, 0xf7U, 0x00U, kChargerDomain},           // 12 h, 60 min, both timers on; bit 3 is reserved
    {0x68U, 0x01U, 0x01U, 0x00U, kChargerDomain},           // battery detection on
    {0x69U, 0x01U, 0x37U, 0x00U, kChargerDomain},           // CHGLED on, type A
    {0x6aU, 0x03U, 0x07U, 0x00U, kChargerDomain},           // button battery 2.9 V
    {0x80U, 0x09U, 0x0fU, 0x0fU, kSystemConvertersDomain},  // DCDC1 and DCDC4 on: Table 6-3, EFUSE
    {0x80U, 0x00U, 0x60U, 0x00U, kDcdcControlDomain},       // auto mode, 15.625 us ramp
    {0x81U, 0x00U, 0xffU, 0x00U, kDcdcControlDomain},       // spread off, PWM by load, 60 us UVP
    {0x82U, 0x12U, 0x1fU, 0x1fU, kSystemConvertersDomain},  // DCDC1 3.3 V: Table 6-3, EFUSE
    {0x83U, 0x00U, 0x80U, 0x00U, kDcdcControlDomain},       // DCDC2 DVM off
    {0x84U, 0x00U, 0x80U, 0x00U, kDcdcControlDomain},       // DCDC3 DVM off
    {0x85U, 0x64U, 0x7fU, 0x7fU, kSystemConvertersDomain},  // DCDC4 1.8 V: Table 6-3, EFUSE
    {0x90U, 0x00U, 0xffU, 0xffU, kOutputsDomain},           // every LDO and switch off: Table 6-3, EFUSE
    {0x91U, 0x00U, 0x01U, 0x01U, kOutputsDomain},
    {0xa2U, 0x00U, 0x21U, 0x00U, kGaugeDomain},  // gauge model from ROM, writer closed
};

// The same configuration as the values the coded interfaces use.
inline constexpr uint16_t kChargeCurrentMa = 300U;          // Table 6-4
inline constexpr uint16_t kChargeVoltageMv = 4200U;         // Table 6-4
inline constexpr uint16_t kPrechargeCurrentMa = 125U;       // Table 6-4
inline constexpr uint16_t kTerminationCurrentMa = 125U;     // Table 6-4
inline constexpr uint16_t kChargeSafetyTimerHr = 12U;       // REG67[5:4] = 10b
inline constexpr uint16_t kPrechargeSafetyTimerMin = 60U;   // REG67[1:0] = 10b
inline constexpr uint16_t kInputCurrentLimitMa = 1500U;     // REG16
inline constexpr uint16_t kInputVoltageLimitMv = 4360U;     // REG15
inline constexpr uint16_t kMinimumSystemVoltageMv = 3700U;  // REG14
inline constexpr uint16_t kButtonBatteryVoltageMv = 2900U;  // REG6A
// REG24 holds the VSYS power-off threshold, 2.6 to 3.3 V. Its power-on value is
// EFUSE and is not in the datasheet, so there is no constant for it here.

inline constexpr uint16_t kPowerOnMs = 512U;    // REG27
inline constexpr uint16_t kPowerIrqMs = 1500U;  // REG27
inline constexpr uint16_t kPowerOffMs = 6000U;  // REG27

inline constexpr uint8_t kStateOfChargeLevel1 = 1U;   // REG1A
inline constexpr uint8_t kStateOfChargeLevel2 = 15U;  // REG1A

inline constexpr uint16_t kWatchdogSeconds = 64U;  // REG19

inline constexpr uint16_t kDcdc1Mv = 3300U;  // Table 6-3
inline constexpr uint16_t kDcdc4Mv = 1800U;  // Table 6-3

}  // namespace tg28_esp_defaults

// Bounded TG28-ESP register driver. Register semantics follow the TG28-ESP
// datasheet V1.0 section 6.13 and its companion FAQ V1.0; the decoded values
// are the ones the Candis board was validated with on hardware. Battery
// semantics (what a percentage means, when to raise the charge current) stay
// with the Board.
//
// Every register of the datasheet has a typed accessor. The ones that change a
// protection (the safety timers, the JEITA and TS profile, the die and DCDC
// protection, the power-off policy, the fast startup sequence) and the power
// commands are "protected": they fail with ESP_ERR_INVALID_STATE until the
// Config allows protection changes. The registers that hold a battery model
// (REG A1) and the TS value the MCU may substitute (REG5C, REG5D) have no typed
// accessor; ReadRegister and WriteRegister reach them.
//
// The driver keeps no lock: every call is serialized by the caller, on the
// Candis boards through the shared I2C executor.
class Tg28Esp final {
   public:
    struct Config final {
        uint8_t address{tg28_esp_defaults::kI2cAddress};
        uint32_t scl_speed_hz{100000U};
        int timeout_ms{100};
        // Off: the protected setters answer ESP_ERR_INVALID_STATE and nothing is written.
        bool allow_protection_changes{false};
    };

    Tg28Esp() = default;
    Tg28Esp(const Tg28Esp&) = delete;
    Tg28Esp& operator=(const Tg28Esp&) = delete;
    ~Tg28Esp();

    // Attaches at the datasheet's 7-bit address with a 100 kHz bus and a 100 ms timeout.
    [[nodiscard]] esp_err_t Attach(i2c_master_bus_handle_t bus);
    [[nodiscard]] esp_err_t Attach(i2c_master_bus_handle_t bus, const Config& config);
    [[nodiscard]] bool attached() const { return device_ != nullptr; }

    // REG03. The datasheet has no register description for it; the value is the
    // one TG28-ESP answers on hardware.
    [[nodiscard]] esp_err_t ReadChipId(uint8_t& chip_id) const;

    [[nodiscard]] esp_err_t ReadStatus(Tg28EspStatus& status) const;
    // REG20 and REG21: the sources that switched the PMU on and off.
    [[nodiscard]] esp_err_t ReadPowerSources(uint8_t& power_on, uint8_t& power_off) const;

    [[nodiscard]] esp_err_t ReadPowerControl(Tg28EspPowerControl& control) const;
    [[nodiscard]] esp_err_t SetPowerControl(const Tg28EspPowerControl& control);
    // REG12[3]: keeps BATFET closed while the PMU is off on battery only.
    [[nodiscard]] esp_err_t ReadBatfetOnWhenPoweredOff(bool& enabled) const;
    [[nodiscard]] esp_err_t SetBatfetOnWhenPoweredOff(bool enabled);
    [[nodiscard]] esp_err_t ReadDieProtection(Tg28EspDieProtection& protection) const;
    // 115, 125 or 135 degrees Celsius.
    [[nodiscard]] esp_err_t SetDieProtection(const Tg28EspDieProtection& protection);
    // REG14: 3200 to 3900 mV in 100 mV steps.
    [[nodiscard]] esp_err_t ReadMinimumSystemVoltage(uint16_t& millivolts) const;
    [[nodiscard]] esp_err_t SetMinimumSystemVoltage(uint16_t millivolts);
    [[nodiscard]] esp_err_t ReadPowerOffPolicy(Tg28EspPowerOffPolicy& policy) const;
    [[nodiscard]] esp_err_t SetPowerOffPolicy(const Tg28EspPowerOffPolicy& policy);
    [[nodiscard]] esp_err_t ReadDcdcProtection(Tg28EspDcdcProtection& protection) const;
    [[nodiscard]] esp_err_t SetDcdcProtection(const Tg28EspDcdcProtection& protection);
    // REG24: the battery voltage below which the PMU powers off, 2600 to 3300 mV
    // in 100 mV steps. The datasheet gives no power-on value: it is EFUSE.
    [[nodiscard]] esp_err_t ReadPowerOffVoltage(uint16_t& millivolts) const;
    [[nodiscard]] esp_err_t SetPowerOffVoltage(uint16_t millivolts);
    [[nodiscard]] esp_err_t ReadPwrok(Tg28EspPwrok& pwrok) const;
    [[nodiscard]] esp_err_t SetPwrok(const Tg28EspPwrok& pwrok);
    // REG28 to REG2B.
    [[nodiscard]] esp_err_t ReadFastPowerOn(Tg28EspFastPowerOn& sequence) const;
    // A step is 1, 2, 3 or 0 to leave the output out of the sequence.
    [[nodiscard]] esp_err_t SetFastPowerOn(const Tg28EspFastPowerOn& sequence);

    [[nodiscard]] esp_err_t ReadCharger(Tg28EspCharger& charger) const;
    [[nodiscard]] esp_err_t ReadChargeCurrent(uint16_t& milliamps) const;
    // 0 to 200 mA in 25 mA steps, then 300 to 1500 mA in 100 mA steps.
    [[nodiscard]] esp_err_t SetChargeCurrent(uint16_t milliamps);
    [[nodiscard]] esp_err_t SetChargerEnabled(bool enabled);
    [[nodiscard]] esp_err_t SetInputCurrentLimit(uint16_t milliamps);
    // 3880 to 5080 mV in 80 mV steps.
    [[nodiscard]] esp_err_t SetInputVoltageLimit(uint16_t millivolts);
    // 0 to 200 mA in 25 mA steps.
    [[nodiscard]] esp_err_t SetPrechargeCurrent(uint16_t milliamps);
    // 0 to 200 mA in 25 mA steps.
    [[nodiscard]] esp_err_t SetChargeTermination(uint16_t milliamps, bool enabled);
    // 4000, 4100, 4200, 4350 or 4400 mV.
    [[nodiscard]] esp_err_t SetChargeVoltage(uint16_t millivolts);
    [[nodiscard]] esp_err_t SetBatteryDetection(bool enabled);
    [[nodiscard]] esp_err_t ReadSafetyTimer(Tg28EspSafetyTimer& timer) const;
    // 40 to 70 min in 10 min steps; 5, 8, 12 or 20 hours.
    [[nodiscard]] esp_err_t SetSafetyTimer(const Tg28EspSafetyTimer& timer);
    // REG18[2]: charges the button battery from the backup pin.
    [[nodiscard]] esp_err_t ReadButtonBatteryChargeEnabled(bool& enabled) const;
    [[nodiscard]] esp_err_t SetButtonBatteryChargeEnabled(bool enabled);
    // REG65: 60, 80, 100 or 120 degrees Celsius.
    [[nodiscard]] esp_err_t ReadThermalRegulation(uint16_t& celsius) const;
    [[nodiscard]] esp_err_t SetThermalRegulation(uint16_t celsius);
    // REG6A: 2600 to 3300 mV in 100 mV steps.
    [[nodiscard]] esp_err_t ReadButtonBatteryVoltage(uint16_t& millivolts) const;
    [[nodiscard]] esp_err_t SetButtonBatteryVoltage(uint16_t millivolts);
    // REG50 to REG5B.
    [[nodiscard]] esp_err_t ReadTsControl(Tg28EspTsControl& control) const;
    // 20, 40, 50 or 60 uA.
    [[nodiscard]] esp_err_t SetTsControl(const Tg28EspTsControl& control);
    [[nodiscard]] esp_err_t ReadTemperatureThresholds(Tg28EspTemperatureThresholds& thresholds) const;
    // Every field must be an exact multiple of its step: rise hysteresis 16 mV,
    // fall hysteresis 4 mV, low thresholds 32 mV, high thresholds 2 mV. Nothing is
    // written unless every field is.
    [[nodiscard]] esp_err_t SetTemperatureThresholds(const Tg28EspTemperatureThresholds& thresholds);
    [[nodiscard]] esp_err_t ReadJeita(Tg28EspJeita& jeita) const;
    // Cool is 0 to 4080 mV in 16 mV steps, warm 0 to 4040 mV in 8 mV steps.
    [[nodiscard]] esp_err_t SetJeita(const Tg28EspJeita& jeita);

    [[nodiscard]] esp_err_t ReadGaugeConfig(Tg28EspGaugeConfig& config) const;
    [[nodiscard]] esp_err_t SetFuelGaugeEnabled(bool enabled);
    // REG A2[4] and [0]: where the gauge reads the battery model, and whether the
    // model registers accept writes. Selecting SRAM does not validate its contents.
    [[nodiscard]] esp_err_t SetGaugeModelSource(bool sram);
    [[nodiscard]] esp_err_t SetGaugeModelWritable(bool writable);
    // REG A1: the battery parameter the gauge is running with.
    [[nodiscard]] esp_err_t ReadBatteryModel(uint8_t& model) const;
    // Fails with ESP_ERR_INVALID_STATE while the gauge module is disabled and
    // with ESP_ERR_INVALID_RESPONSE for a percentage above 100.
    [[nodiscard]] esp_err_t ReadStateOfCharge(uint8_t& percent) const;
    // Level 1 is 0 to 15 percent, level 2 is 5 to 20 percent.
    [[nodiscard]] esp_err_t ReadStateOfChargeThresholds(uint8_t& level1, uint8_t& level2) const;
    [[nodiscard]] esp_err_t SetStateOfChargeThresholds(uint8_t level1, uint8_t level2);
    // Resets the gauge's learned state. The battery model is not touched.
    [[nodiscard]] esp_err_t ResetFuelGauge();

    [[nodiscard]] esp_err_t ReadAdcEnabled(uint8_t& enabled) const;
    [[nodiscard]] esp_err_t SetAdcEnabled(Tg28EspAdcChannel channel, bool enabled);
    // The 14-bit code of an enabled channel. A disabled channel would answer a
    // stale code, so that fails with ESP_ERR_INVALID_STATE.
    [[nodiscard]] esp_err_t ReadAdcCode(Tg28EspAdcChannel channel, uint16_t& code) const;
    // Microvolts for the voltage channels. TS and DIE answer the sensor voltage.
    [[nodiscard]] esp_err_t ReadAdcMicrovolts(Tg28EspAdcChannel channel, uint32_t& microvolts) const;
    // Millidegrees Celsius, from the conversion in FAQ V1.0 section 2.8. An estimate.
    [[nodiscard]] esp_err_t ReadDieTemperature(int32_t& millicelsius) const;

    [[nodiscard]] esp_err_t ReadRailEnabled(Tg28EspRail rail, bool& enabled) const;
    // The caller owns supply sequencing and must know which rails feed the MCU
    // and the PMU bus.
    [[nodiscard]] esp_err_t SetRailEnabled(Tg28EspRail rail, bool enabled);
    // REG90 as the chip holds it: one bit per LDO and for the DC1SW switch, in the order
    // of Tg28EspRail from kAldo1 on. DC4SW is REG91 bit 0 and is not in it.
    [[nodiscard]] esp_err_t ReadOutputEnables(uint8_t& enables) const;
    // The programmed setpoint. A switch answers with its upstream converter's.
    [[nodiscard]] esp_err_t ReadRailMillivolts(Tg28EspRail rail, uint16_t& millivolts) const;
    // The exact setpoint, in the rail's own step. A switch follows its upstream
    // converter and cannot be set.
    [[nodiscard]] esp_err_t SetRailMillivolts(Tg28EspRail rail, uint16_t millivolts);
    // True when the DCDC is forced to PWM instead of switching by load.
    [[nodiscard]] esp_err_t ReadDcdcForcedPwm(Tg28EspRail rail, bool& forced) const;
    [[nodiscard]] esp_err_t SetDcdcForcedPwm(Tg28EspRail rail, bool forced);
    // REG80[6]: every DCDC runs in continuous conduction instead of switching by load.
    [[nodiscard]] esp_err_t ReadDcdcContinuousConduction(bool& enabled) const;
    [[nodiscard]] esp_err_t SetDcdcContinuousConduction(bool enabled);
    // REG80[5]: the step time of a dynamic voltage change of DCDC2 and DCDC3,
    // 15625 or 31250 nanoseconds.
    [[nodiscard]] esp_err_t ReadDcdcVoltageRampNs(uint32_t& nanoseconds) const;
    [[nodiscard]] esp_err_t SetDcdcVoltageRampNs(uint32_t nanoseconds);
    // REG83[7] and REG84[7]: DCDC2 and DCDC3 change their voltage step by step.
    [[nodiscard]] esp_err_t ReadDcdcGradualVoltage(Tg28EspRail rail, bool& enabled) const;
    [[nodiscard]] esp_err_t SetDcdcGradualVoltage(Tg28EspRail rail, bool enabled);
    // REG81[7:6]: the frequency spread of the DCDCs, off or 50 or 100 kHz wide.
    [[nodiscard]] esp_err_t ReadDcdcFrequencySpread(uint16_t& kilohertz) const;
    // Zero switches the spread off.
    [[nodiscard]] esp_err_t SetDcdcFrequencySpread(uint16_t kilohertz);
    // REG81[1:0]: how long a DCDC must stay under 85 percent before it counts,
    // 60, 120, 180 or 240 microseconds.
    [[nodiscard]] esp_err_t ReadDcdcUnderVoltageDelayUs(uint16_t& microseconds) const;
    [[nodiscard]] esp_err_t SetDcdcUnderVoltageDelayUs(uint16_t microseconds);

    [[nodiscard]] esp_err_t ReadInterrupts(uint32_t& flags) const;
    [[nodiscard]] esp_err_t ReadInterruptEnables(uint32_t& enables) const;
    [[nodiscard]] esp_err_t SetInterruptEnables(uint32_t enables);
    // Acknowledges only the flags that are set. Bits of a reserved position are
    // rejected.
    [[nodiscard]] esp_err_t ClearInterrupts(uint32_t flags);

    [[nodiscard]] esp_err_t ReadPowerKeyTiming(Tg28EspPowerKeyTiming& timing) const;
    [[nodiscard]] esp_err_t SetPowerKeyTiming(const Tg28EspPowerKeyTiming& timing);

    [[nodiscard]] esp_err_t ReadSleepConfig(Tg28EspSleepConfig& config) const;
    // The configuration bits alone, without the sleep or wake command.
    [[nodiscard]] esp_err_t SetSleepConfig(const Tg28EspSleepConfig& config);
    // The two latched control bits of REG26. They do not report the SoC.
    [[nodiscard]] esp_err_t ReadSleepControls(bool& sleep, bool& wake) const;
    // Latches the PMU sleep state. The caller orders this before shutting rails
    // and manages the SoC (FAQ V1.0 section 2.13).
    [[nodiscard]] esp_err_t EnterSleep(const Tg28EspSleepConfig& config);
    // Requests a wake from an armed PMU, keeping SLEEP_EN asserted in the write.
    [[nodiscard]] esp_err_t RequestWakeup(const Tg28EspSleepConfig& config);

    [[nodiscard]] esp_err_t ReadWatchdog(Tg28EspWatchdog& watchdog) const;
    // 1 to 128 s, a power of two. Configuring does not enable the watchdog.
    [[nodiscard]] esp_err_t ConfigureWatchdog(uint16_t seconds, Tg28EspWatchdogAction action);
    [[nodiscard]] esp_err_t SetWatchdogEnabled(bool enabled);
    [[nodiscard]] esp_err_t FeedWatchdog();

    [[nodiscard]] esp_err_t ReadChgled(Tg28EspChgled& led) const;
    [[nodiscard]] esp_err_t SetChgled(const Tg28EspChgled& led);

    // Four bytes of scratch storage that a PMU power-on reset clears.
    [[nodiscard]] esp_err_t ReadDataBuffer(std::array<uint8_t, 4U>& data) const;
    [[nodiscard]] esp_err_t WriteDataBuffer(const std::array<uint8_t, 4U>& data);
    // GPIO1 is an open-drain output; false selects high impedance.
    [[nodiscard]] esp_err_t ReadGpio1(bool& drive_low) const;
    [[nodiscard]] esp_err_t SetGpio1(bool drive_low);

    // Soft power-off through REG10[0]. The supply may drop before the transfer
    // is acknowledged.
    [[nodiscard]] esp_err_t RequestPowerOff();
    // Restarts the system through REG10[1].
    [[nodiscard]] esp_err_t RequestRestart();
    // REG12[3]: whether BATFET stays closed when the PMU is powered off on the battery
    // alone. With it open the battery is isolated from the system until the power key or
    // a supply is applied, which is the state to store a device in.
    [[nodiscard]] esp_err_t ReadBatfetAtPowerOff(bool& enabled) const;
    [[nodiscard]] esp_err_t SetBatfetAtPowerOff(bool enabled);

    // Compares the registers of `domains` with the power-on values of the datasheet.
    // `differences` receives one entry per register that differs and `count` their
    // number. When the list fills up before every register was compared, the function
    // answers ESP_ERR_INVALID_SIZE with `count` equal to the list's length. A register
    // that cannot be read ends the comparison with the bus error.
    [[nodiscard]] esp_err_t FindPowerOnDifferences(uint32_t domains, std::span<Tg28EspPowerOnDifference> differences,
                                                   size_t& count) const;
    // Writes the power-on values of the datasheet back into the registers of
    // `domains`, one register at a time; a write that fails leaves the registers
    // before it restored and the ones after it as they were. A register the one-time
    // configuration programs gets the standard TG28-ESP value, which replaces the
    // chip's own: on a customized chip that is not the state it powers on in.
    // kOutputsDomain switches every LDO and switch off. The converters that power the
    // MCU are never written: asking for kSystemConvertersDomain fails with
    // ESP_ERR_NOT_SUPPORTED and writes nothing.
    [[nodiscard]] esp_err_t RestorePowerOn(uint32_t domains);

    // Raw access, for diagnostics and for registers this driver does not decode.
    [[nodiscard]] esp_err_t ReadRegister(uint8_t reg, uint8_t& value) const;
    [[nodiscard]] esp_err_t ReadRegisters(uint8_t reg, uint8_t* data, size_t size) const;
    [[nodiscard]] esp_err_t WriteRegister(uint8_t reg, uint8_t value) const;

   private:
    // ESP_ERR_INVALID_STATE unless the Config allows protection changes.
    [[nodiscard]] esp_err_t RequireProtectionOptIn() const;
    // How a voltage register turns codes into millivolts.
    enum class RailLaw : uint8_t {
        kLdo,       // 500 mV + 100 mV per code
        kHalf,      // 500 mV + 50 mV per code
        kDcdc1,     // 1500 mV + 100 mV per code
        kDcdcFine,  // 500 mV + 10 mV per code up to 1200 mV, then 20 mV per code
        kSwitch,    // no voltage register: the output follows its upstream converter
    };

    struct RailInfo final {
        // Register and bit of the enable control.
        uint8_t enable_reg{};
        uint8_t enable_bit{};
        // Voltage register, the mask of its code field and the highest code the
        // datasheet lists a voltage for. All three are zero for a switch.
        uint8_t voltage_reg{};
        uint8_t voltage_mask{};
        uint8_t maximum_code{};
        RailLaw law{};
        Tg28EspRail upstream{};
    };

    static constexpr uint8_t kLdoCodeMask = 0x1fU;
    static constexpr uint8_t kLdoMaximumCode = 30U;
    static constexpr uint8_t kFineCodeMask = 0x7fU;
    // REG98 lists 0.50 V to 1.40 V in 50 mV steps as 20 steps, which only
    // reaches code 18, yet marks code 19 as 1.40 V. The highest setpoint this
    // driver writes is the one both readings agree on.
    static constexpr uint8_t kCpusldoMaximumCode = 18U;

    // Indexed by Tg28EspRail. The datasheet describes DC1SW and DC4SW as switches
    // fed by DCDC1 and DCDC4, so they have no voltage of their own.
    static constexpr std::array<RailInfo, 13U> kRails{{
        {0x80U, 0x01U, 0x82U, kLdoCodeMask, 19U, RailLaw::kDcdc1, Tg28EspRail::kDcdc1},
        {0x80U, 0x02U, 0x83U, kFineCodeMask, 87U, RailLaw::kDcdcFine, Tg28EspRail::kDcdc2},
        {0x80U, 0x04U, 0x84U, kFineCodeMask, 87U, RailLaw::kDcdcFine, Tg28EspRail::kDcdc3},
        {0x80U, 0x08U, 0x85U, kFineCodeMask, 102U, RailLaw::kDcdcFine, Tg28EspRail::kDcdc4},
        {0x90U, 0x01U, 0x92U, kLdoCodeMask, kLdoMaximumCode, RailLaw::kLdo, Tg28EspRail::kAldo1},
        {0x90U, 0x02U, 0x93U, kLdoCodeMask, kLdoMaximumCode, RailLaw::kLdo, Tg28EspRail::kAldo2},
        {0x90U, 0x04U, 0x94U, kLdoCodeMask, kLdoMaximumCode, RailLaw::kLdo, Tg28EspRail::kAldo3},
        {0x90U, 0x08U, 0x95U, kLdoCodeMask, kLdoMaximumCode, RailLaw::kLdo, Tg28EspRail::kAldo4},
        {0x90U, 0x10U, 0x96U, kLdoCodeMask, kLdoMaximumCode, RailLaw::kLdo, Tg28EspRail::kBldo1},
        {0x90U, 0x20U, 0x97U, kLdoCodeMask, kLdoMaximumCode, RailLaw::kLdo, Tg28EspRail::kBldo2},
        {0x90U, 0x40U, 0x98U, kLdoCodeMask, kCpusldoMaximumCode, RailLaw::kHalf, Tg28EspRail::kCpusldo},
        {0x90U, 0x80U, 0x00U, 0x00U, 0U, RailLaw::kSwitch, Tg28EspRail::kDcdc1},
        {0x91U, 0x01U, 0x00U, 0x00U, 0U, RailLaw::kSwitch, Tg28EspRail::kDcdc4},
    }};

    // Reads the register and writes it back only when the masked field changes, so an
    // already correct setting costs no write.
    [[nodiscard]] esp_err_t UpdateRegister(uint8_t reg, uint8_t mask, uint8_t value) const;
    // Millivolts of one code of the rail's own voltage register.
    static uint16_t DecodeRailMillivolts(const RailInfo& rail, uint8_t code);
    // The code of an exact setpoint, or 0xff when the setpoint is not one of the
    // rail's steps.
    static uint8_t EncodeRailCode(const RailInfo& rail, uint16_t millivolts);
    // Packs the three interrupt banks into one word, bank 0 in the low byte.
    [[nodiscard]] esp_err_t ReadInterruptBanks(uint8_t reg, uint32_t& flags) const;
    [[nodiscard]] esp_err_t WriteInterruptBanks(uint8_t reg, uint32_t flags) const;
    // REG26 with the configuration bits and the two control bits of `command`.
    [[nodiscard]] esp_err_t SleepCommand(const Tg28EspSleepConfig& config, uint8_t command) const;

    i2c_master_bus_handle_t bus_{};
    i2c_master_dev_handle_t device_{};
    int timeout_ms_{100};
    bool allow_protection_changes_{false};
};

}  // namespace micropixel::platform::drivers
