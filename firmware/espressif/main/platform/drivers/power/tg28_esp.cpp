// SPDX-License-Identifier: Apache-2.0
#include "platform/drivers/power/tg28_esp.hpp"

#include <array>
#include <cstdint>

#include "driver/i2c_master.h"
#include "esp_err.h"

namespace micropixel::platform::drivers {
namespace {

// Register addresses, with the section of TG28-ESP datasheet V1.0 that defines them.
constexpr uint8_t kRegisterStatus = 0x00U;                // 6.13.2.1 and 6.13.2.2
constexpr uint8_t kRegisterChipId = 0x03U;                // not in the register list
constexpr uint8_t kRegisterDataBuffer = 0x04U;            // 6.13.2.3 to 6.13.2.6
constexpr uint8_t kRegisterPowerControl = 0x10U;          // 6.13.2.7
constexpr uint8_t kRegisterBatfetControl = 0x12U;         // 6.13.2.8
constexpr uint8_t kRegisterDieControl = 0x13U;            // 6.13.2.9
constexpr uint8_t kRegisterMinimumSystemVoltage = 0x14U;  // 6.13.2.10
constexpr uint8_t kRegisterInputVoltageLimit = 0x15U;     // 6.13.2.11
constexpr uint8_t kRegisterInputCurrentLimit = 0x16U;     // 6.13.2.12
constexpr uint8_t kRegisterGaugeReset = 0x17U;            // 6.13.2.13
constexpr uint8_t kRegisterModuleControl = 0x18U;         // 6.13.2.14
constexpr uint8_t kRegisterWatchdogControl = 0x19U;       // 6.13.2.15
constexpr uint8_t kRegisterStateOfChargeLevels = 0x1aU;   // 6.13.2.16
constexpr uint8_t kRegisterGpio1 = 0x1bU;                 // 6.13.2.17
constexpr uint8_t kRegisterPowerOnSource = 0x20U;         // 6.13.2.18
constexpr uint8_t kRegisterPowerOffSource = 0x21U;        // 6.13.2.19
constexpr uint8_t kRegisterPowerOffEnable = 0x22U;        // 6.13.2.20
constexpr uint8_t kRegisterDcdcFaultControl = 0x23U;      // 6.13.2.21
constexpr uint8_t kRegisterPowerOffVoltage = 0x24U;       // 6.13.2.22
constexpr uint8_t kRegisterPwrok = 0x25U;                 // 6.13.2.23
constexpr uint8_t kRegisterSleep = 0x26U;                 // 6.13.2.24
constexpr uint8_t kRegisterPowerKey = 0x27U;              // 6.13.2.25
constexpr uint8_t kRegisterFastPowerOn0 = 0x28U;          // 6.13.2.26 to 6.13.2.29
constexpr uint8_t kRegisterAdcEnable = 0x30U;             // 6.13.2.30
constexpr uint8_t kRegisterInterruptEnable = 0x40U;       // 6.13.2.41 to 6.13.2.43
constexpr uint8_t kRegisterInterruptStatus = 0x48U;       // 6.13.2.44 to 6.13.2.46
constexpr uint8_t kRegisterTsControl = 0x50U;             // 6.13.2.47
constexpr uint8_t kRegisterTsThresholds = 0x52U;          // 6.13.2.48 to 6.13.2.53
constexpr uint8_t kRegisterJeita = 0x58U;                 // 6.13.2.54 to 6.13.2.57
constexpr uint8_t kRegisterChargeProfile = 0x61U;         // 6.13.2.60 to 6.13.2.63
constexpr uint8_t kRegisterChargeCurrent = 0x62U;         // 6.13.2.61
constexpr uint8_t kRegisterChargeTermination = 0x63U;     // 6.13.2.62
constexpr uint8_t kRegisterChargeVoltage = 0x64U;         // 6.13.2.63
constexpr uint8_t kRegisterThermalRegulation = 0x65U;     // 6.13.2.64
constexpr uint8_t kRegisterChargeProtection = 0x67U;      // 6.13.2.65
constexpr uint8_t kRegisterBatteryDetection = 0x68U;      // 6.13.2.66
constexpr uint8_t kRegisterChgled = 0x69U;                // 6.13.2.67
constexpr uint8_t kRegisterButtonBatteryVoltage = 0x6aU;  // 6.13.2.68
constexpr uint8_t kRegisterDcdcControl = 0x80U;           // 6.13.2.69
constexpr uint8_t kRegisterDcdcPwm = 0x81U;               // 6.13.2.70
constexpr uint8_t kRegisterGaugeControl = 0xa2U;          // 6.13.2.87
constexpr uint8_t kRegisterBatteryPercent = 0xa4U;        // 6.13.2.88
constexpr uint8_t kRegisterBatteryModel = 0xa1U;          // 6.13.2.86

constexpr size_t kStatusBytes = 2U;
constexpr size_t kChargeProfileBytes = 4U;
constexpr size_t kChargeProtectionBytes = 2U;
constexpr size_t kDataBufferBytes = 4U;
constexpr size_t kInterruptBanks = 3U;
constexpr size_t kFastPowerOnBytes = 4U;
constexpr size_t kTsThresholdBytes = 6U;

constexpr uint8_t kStatusVbusGood = 1U << 5U;
constexpr uint8_t kStatusBatfetOpen = 1U << 4U;
constexpr uint8_t kStatusBatteryPresent = 1U << 3U;
constexpr uint8_t kStatusBatteryActive = 1U << 2U;
constexpr uint8_t kStatusThermalRegulation = 1U << 1U;
constexpr uint8_t kStatusInputCurrentLimit = 1U << 0U;
constexpr uint8_t kStatusDirectionShift = 5U;
constexpr uint8_t kStatusDirectionMask = 0x03U;
constexpr uint8_t kStatusSystemOn = 1U << 4U;
constexpr uint8_t kStatusInputVoltageLimit = 1U << 3U;
constexpr uint8_t kStatusChargeStateMask = 0x07U;

constexpr uint8_t kPowerControlRestart = 1U << 1U;
constexpr uint8_t kPowerControlSoftPowerOff = 1U << 0U;
// The configuration bits of REG10; bits 1 and 0 are the commands.
constexpr uint8_t kPowerControlOffDischarge = 1U << 5U;
constexpr uint8_t kPowerControlPwrokRestarts = 1U << 4U;
constexpr uint8_t kPowerControlKey16s = 1U << 2U;
constexpr uint8_t kPowerControlMask = 0x34U;

constexpr uint8_t kBatfetOnWhenPoweredOff = 1U << 3U;

// REG13
constexpr uint8_t kDieDetectEnabled = 1U << 0U;
constexpr uint8_t kDieWarningShift = 1U;
constexpr uint8_t kDieWarningMask = 0x03U;
constexpr uint8_t kDieWarningMaximumCode = 2U;
constexpr uint16_t kDieWarningBaseCelsius = 115U;
constexpr uint16_t kDieWarningStepCelsius = 10U;

// REG14, REG24 and REG6A: 3.2, 2.6 and 2.6 V plus 100 mV per code, eight steps.
constexpr uint16_t kMinimumSystemVoltageBaseMv = 3200U;
constexpr uint16_t kPowerOffVoltageBaseMv = 2600U;
constexpr uint16_t kButtonBatteryVoltageBaseMv = 2600U;
constexpr uint16_t kHundredMillivoltStepMv = 100U;
constexpr uint8_t kThreeBitMask = 0x07U;
constexpr uint8_t kThreeBitMaximumCode = 7U;

// REG22, the enables of the power-off sources. They are not the status flags of REG21,
// which carry the same names in the Tg28EspPowerOffSource enumeration.
constexpr uint8_t kEnableDiePowerOff = 1U << 2U;
constexpr uint8_t kEnablePowerKeyPowerOff = 1U << 1U;
constexpr uint8_t kPowerKeyRestarts = 1U << 0U;

// REG23
constexpr uint8_t kDcdcOverVoltagePowersOff = 1U << 5U;
// Bit 0 is DCDC1, bit 3 is DCDC4.
constexpr uint8_t kDcdcUnderVoltagePowersOffMask = 0x0fU;

// REG25
constexpr uint8_t kPwrokPinChecked = 1U << 4U;
constexpr uint8_t kPwrokPowerOffDelayed = 1U << 3U;
constexpr uint8_t kPwrokPowerOffReversed = 1U << 2U;
constexpr uint8_t kPwrokDelayMask = 0x03U;
constexpr std::array<uint16_t, 4U> kPwrokDelaysMs{8U, 16U, 32U, 64U};

// REG18
constexpr uint8_t kModuleWatchdog = 1U << 0U;
constexpr uint8_t kModuleCellCharge = 1U << 1U;
constexpr uint8_t kModuleButtonCharge = 1U << 2U;
constexpr uint8_t kModuleGauge = 1U << 3U;

// REG50
constexpr uint8_t kTsFixedInput = 1U << 4U;
constexpr uint8_t kTsSourceShift = 2U;
constexpr uint8_t kTsSourceMask = 0x03U;
constexpr uint8_t kTsCurrentMask = 0x03U;
constexpr std::array<uint8_t, 4U> kTsCurrentsUa{20U, 40U, 50U, 60U};

// REG52 to REG57, in millivolts per code.
constexpr uint16_t kTsRiseHysteresisStepMv = 16U;
constexpr uint16_t kTsFallHysteresisStepMv = 4U;
constexpr uint16_t kTsLowThresholdStepMv = 32U;
constexpr uint16_t kTsHighThresholdStepMv = 2U;

// REG58 and REG59
constexpr uint8_t kJeitaEnabled = 1U << 0U;
constexpr uint8_t kJeitaWarmCurrentHalved = 1U << 6U;
constexpr uint8_t kJeitaCoolCurrentHalved = 1U << 4U;
constexpr uint8_t kJeitaWarmVoltageShift = 2U;
constexpr uint8_t kJeitaVoltageStepsMask = 0x03U;
constexpr uint8_t kJeitaMaximumSteps = 2U;
// REG5A and REG5B, in millivolts per code.
constexpr uint16_t kJeitaCoolStepMv = 16U;
constexpr uint16_t kJeitaWarmStepMv = 8U;

// REG65
constexpr uint8_t kThermalRegulationMask = 0x03U;
constexpr std::array<uint16_t, 4U> kThermalRegulationCelsius{60U, 80U, 100U, 120U};

// REG80 and REG81
constexpr uint8_t kDcdcContinuousConduction = 1U << 6U;
constexpr uint8_t kDcdcSlowRamp = 1U << 5U;
constexpr uint32_t kDcdcRampFastNs = 15625U;
constexpr uint32_t kDcdcRampSlowNs = 31250U;
constexpr uint8_t kDcdcGradualVoltageBit = 1U << 7U;
constexpr uint8_t kDcdcSpreadEnabled = 1U << 7U;
constexpr uint8_t kDcdcSpreadWide = 1U << 6U;
constexpr uint8_t kDcdcUnderVoltageDelayMask = 0x03U;
constexpr std::array<uint16_t, 4U> kDcdcUnderVoltageDelaysUs{60U, 120U, 180U, 240U};

constexpr uint8_t kGaugeReset = 1U << 3U;

constexpr uint16_t kChargeCurrentFineMaxMa = 200U;
constexpr uint16_t kChargeCurrentFineStepMa = 25U;
constexpr uint16_t kChargeCurrentCoarseStepMa = 100U;
constexpr uint8_t kChargeCurrentMaxCode = 21U;
constexpr uint8_t kChargeCurrentMask = 0x1fU;
constexpr uint8_t kSmallCurrentMaxCode = 8U;
constexpr uint8_t kSmallCurrentMask = 0x0fU;

constexpr uint8_t kInputCurrentLimitMask = 0x07U;
// REG16, codes 0 to 5. Codes 6 and 7 are reserved.
constexpr std::array<uint16_t, 6U> kInputCurrentLimitsMa{100U, 500U, 900U, 1000U, 1500U, 2000U};
constexpr uint16_t kInputVoltageLimitBaseMv = 3880U;
constexpr uint16_t kInputVoltageLimitStepMv = 80U;
constexpr uint8_t kInputVoltageLimitMask = 0x0fU;

// REG64, codes 1 to 5. Code 0 is reserved.
constexpr std::array<uint16_t, 6U> kChargeVoltagesMv{0U, 4000U, 4100U, 4200U, 4350U, 4400U};
constexpr uint8_t kChargeVoltageMask = 0x07U;

constexpr uint8_t kChargeTerminationEnabled = 1U << 4U;

constexpr uint8_t kChargeTimerEnabled = 1U << 6U;
constexpr uint8_t kChargeTimerSlowUnderLimiting = 1U << 7U;
constexpr uint8_t kPrechargeTimerEnabled = 1U << 2U;
constexpr uint8_t kChargeTimerShift = 4U;
constexpr uint8_t kTimerMask = 0x03U;
// Every writable bit of REG67: bit 3 is read only.
constexpr uint8_t kChargeTimerMask = 0xf7U;
constexpr std::array<uint16_t, 4U> kChargeTimerHours{5U, 8U, 12U, 20U};
constexpr uint16_t kPrechargeTimerBaseMin = 40U;
constexpr uint16_t kPrechargeTimerStepMin = 10U;

constexpr uint8_t kBatteryDetectionEnabled = 1U << 0U;

constexpr uint8_t kStateOfChargeLevel2Shift = 4U;
constexpr uint8_t kStateOfChargeLevel1Shift = 0U;
constexpr uint8_t kStateOfChargeLevel2Base = 5U;
constexpr uint8_t kStateOfChargeLevelMask = 0x0fU;

constexpr uint8_t kGaugeControlSramSelected = 1U << 4U;
constexpr uint8_t kGaugeControlParameterAccess = 1U << 0U;

// REG34 to REG3D hold one 14-bit code per channel, high byte first. The order is
// VBAT, TS, VBUS, VSYS, DIE (6.13.2.31 to 6.13.2.40).
constexpr uint8_t kAdcDataFirst = 0x34U;
constexpr uint8_t kAdcDataStride = 2U;
constexpr uint8_t kAdcHighByteMask = 0x3fU;
// One code, per channel: VBAT, VBUS and VSYS in millivolts, TS in half millivolts,
// DIE in tenths of a millivolt (Table 6-7, FAQ 2.9).
constexpr uint32_t kAdcMillivoltScaleMicrovolts = 1000U;
constexpr uint32_t kAdcHalfMillivoltScaleMicrovolts = 500U;
constexpr uint32_t kAdcTenthMillivoltScaleMicrovolts = 100U;
// FAQ V1.0 section 2.12: a TS code above this is an overflow reading.
constexpr uint16_t kTsOverflowCode = 0x2000U;

// The channel's place in the ADC data registers. The bits of REG30 number the
// channels in the same order, so the enable bit is also the index.
uint8_t AdcDataRegister(Tg28EspAdcChannel channel) {
    const uint8_t index =
        static_cast<uint8_t>(channel) == 0U ? 0U : static_cast<uint8_t>(__builtin_ctz(static_cast<unsigned>(channel)));
    return static_cast<uint8_t>(kAdcDataFirst + index * kAdcDataStride);
}

uint16_t DecodeChargeCurrent(uint8_t code) {
    return static_cast<uint16_t>(code <= kSmallCurrentMaxCode
                                     ? code * kChargeCurrentFineStepMa
                                     : kChargeCurrentFineMaxMa +
                                           (code - kSmallCurrentMaxCode) * kChargeCurrentCoarseStepMa);
}

// The highest current REG62 can encode, the same way the decode works it out.
constexpr uint16_t kChargeCurrentMaxMa =
    kChargeCurrentFineMaxMa + (kChargeCurrentMaxCode - kSmallCurrentMaxCode) * kChargeCurrentCoarseStepMa;

uint8_t EncodeChargeCurrent(uint16_t milliamps, bool& valid) {
    valid = true;
    if (milliamps <= kChargeCurrentFineMaxMa && milliamps % kChargeCurrentFineStepMa == 0U) {
        return static_cast<uint8_t>(milliamps / kChargeCurrentFineStepMa);
    }
    if (milliamps > kChargeCurrentFineMaxMa && milliamps % kChargeCurrentCoarseStepMa == 0U &&
        milliamps <= kChargeCurrentMaxMa) {
        return static_cast<uint8_t>(kSmallCurrentMaxCode +
                                    (milliamps - kChargeCurrentFineMaxMa) / kChargeCurrentCoarseStepMa);
    }
    valid = false;
    return 0U;
}

}  // namespace

Tg28Esp::~Tg28Esp() {
    if (device_ != nullptr) {
        (void)i2c_master_bus_rm_device(device_);
    }
}

esp_err_t Tg28Esp::Attach(i2c_master_bus_handle_t bus) { return Attach(bus, Config{}); }

esp_err_t Tg28Esp::Attach(i2c_master_bus_handle_t bus, const Config& config) {
    if (bus == nullptr || device_ != nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    i2c_device_config_t device{};
    device.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    device.device_address = config.address;
    device.scl_speed_hz = config.scl_speed_hz;
    i2c_master_dev_handle_t attached{};
    const esp_err_t status = i2c_master_bus_add_device(bus, &device, &attached);
    if (status != ESP_OK) {
        return status;
    }
    device_ = attached;
    timeout_ms_ = config.timeout_ms;
    allow_protection_changes_ = config.allow_protection_changes;
    return ESP_OK;
}

esp_err_t Tg28Esp::RequireProtectionOptIn() const {
    if (device_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return allow_protection_changes_ ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t Tg28Esp::ReadRegister(uint8_t reg, uint8_t& value) const {
    if (device_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(device_, &reg, sizeof(reg), &value, sizeof(value), timeout_ms_);
}

esp_err_t Tg28Esp::ReadRegisters(uint8_t reg, uint8_t* data, size_t size) const {
    if (device_ == nullptr || data == nullptr || size == 0U || size > 16U) {
        return device_ == nullptr ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_ARG;
    }
    return i2c_master_transmit_receive(device_, &reg, sizeof(reg), data, size, timeout_ms_);
}

esp_err_t Tg28Esp::WriteRegister(uint8_t reg, uint8_t value) const {
    if (device_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t bytes[]{reg, value};
    return i2c_master_transmit(device_, bytes, sizeof(bytes), timeout_ms_);
}

esp_err_t Tg28Esp::UpdateRegister(uint8_t reg, uint8_t mask, uint8_t value) const {
    uint8_t current = 0U;
    const esp_err_t status = ReadRegister(reg, current);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t next = static_cast<uint8_t>((current & static_cast<uint8_t>(~mask)) | (value & mask));
    return next == current ? ESP_OK : WriteRegister(reg, next);
}

esp_err_t Tg28Esp::ReadChipId(uint8_t& chip_id) const { return ReadRegister(kRegisterChipId, chip_id); }

esp_err_t Tg28Esp::ReadStatus(Tg28EspStatus& status) const {
    if (device_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    std::array<uint8_t, kStatusBytes> data{};
    const esp_err_t result = i2c_master_transmit_receive(device_, &kRegisterStatus, sizeof(kRegisterStatus),
                                                         data.data(), data.size(), timeout_ms_);
    if (result != ESP_OK) {
        return result;
    }
    const uint8_t phase = data[1] & kStatusChargeStateMask;
    status = Tg28EspStatus{
        .vbus_good = (data[0] & kStatusVbusGood) != 0U,
        .batfet_open = (data[0] & kStatusBatfetOpen) != 0U,
        .battery_present = (data[0] & kStatusBatteryPresent) != 0U,
        .battery_active = (data[0] & kStatusBatteryActive) != 0U,
        .thermal_regulation = (data[0] & kStatusThermalRegulation) != 0U,
        .input_current_limit = (data[0] & kStatusInputCurrentLimit) != 0U,
        .direction = static_cast<Tg28EspBatteryDirection>((data[1] >> kStatusDirectionShift) & kStatusDirectionMask),
        .system_on = (data[1] & kStatusSystemOn) != 0U,
        .input_voltage_limit = (data[1] & kStatusInputVoltageLimit) != 0U,
        .charge_state = phase <= static_cast<uint8_t>(Tg28EspChargeState::kNotCharging)
                            ? static_cast<Tg28EspChargeState>(phase)
                            : Tg28EspChargeState::kUnknown,
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::ReadPowerSources(uint8_t& power_on, uint8_t& power_off) const {
    esp_err_t status = ReadRegister(kRegisterPowerOnSource, power_on);
    if (status == ESP_OK) {
        status = ReadRegister(kRegisterPowerOffSource, power_off);
    }
    return status;
}

esp_err_t Tg28Esp::ReadChargeCurrent(uint16_t& milliamps) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterChargeCurrent, value);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t code = value & kChargeCurrentMask;
    if (code > kChargeCurrentMaxCode) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    milliamps = DecodeChargeCurrent(code);
    return ESP_OK;
}

esp_err_t Tg28Esp::SetChargeCurrent(uint16_t milliamps) {
    bool valid = false;
    const uint8_t code = EncodeChargeCurrent(milliamps, valid);
    return valid ? UpdateRegister(kRegisterChargeCurrent, kChargeCurrentMask, code) : ESP_ERR_INVALID_ARG;
}

esp_err_t Tg28Esp::SetChargerEnabled(bool enabled) {
    return UpdateRegister(kRegisterModuleControl, kModuleCellCharge, enabled ? kModuleCellCharge : 0U);
}

esp_err_t Tg28Esp::SetInputCurrentLimit(uint16_t milliamps) {
    uint8_t code = 0U;
    bool found = false;
    for (size_t index = 0U; index < kInputCurrentLimitsMa.size(); ++index) {
        if (kInputCurrentLimitsMa[index] == milliamps) {
            code = static_cast<uint8_t>(index);
            found = true;
        }
    }
    return found ? UpdateRegister(kRegisterInputCurrentLimit, kInputCurrentLimitMask, code) : ESP_ERR_INVALID_ARG;
}

esp_err_t Tg28Esp::SetInputVoltageLimit(uint16_t millivolts) {
    if (millivolts < kInputVoltageLimitBaseMv ||
        millivolts > kInputVoltageLimitBaseMv + 15U * kInputVoltageLimitStepMv ||
        (millivolts - kInputVoltageLimitBaseMv) % kInputVoltageLimitStepMv != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t code = static_cast<uint8_t>((millivolts - kInputVoltageLimitBaseMv) / kInputVoltageLimitStepMv);
    return UpdateRegister(kRegisterInputVoltageLimit, kInputVoltageLimitMask, code);
}

esp_err_t Tg28Esp::SetPrechargeCurrent(uint16_t milliamps) {
    if (milliamps > kSmallCurrentMaxCode * kChargeCurrentFineStepMa || milliamps % kChargeCurrentFineStepMa != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    return UpdateRegister(kRegisterChargeProfile, kSmallCurrentMask,
                          static_cast<uint8_t>(milliamps / kChargeCurrentFineStepMa));
}

esp_err_t Tg28Esp::SetChargeTermination(uint16_t milliamps, bool enabled) {
    if (milliamps > kSmallCurrentMaxCode * kChargeCurrentFineStepMa || milliamps % kChargeCurrentFineStepMa != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t value =
        static_cast<uint8_t>((enabled ? kChargeTerminationEnabled : 0U) | (milliamps / kChargeCurrentFineStepMa));
    return UpdateRegister(kRegisterChargeTermination, kSmallCurrentMask | kChargeTerminationEnabled, value);
}

esp_err_t Tg28Esp::SetChargeVoltage(uint16_t millivolts) {
    uint8_t code = 0U;
    bool found = false;
    for (size_t index = 1U; index < kChargeVoltagesMv.size(); ++index) {
        if (kChargeVoltagesMv[index] == millivolts) {
            code = static_cast<uint8_t>(index);
            found = true;
        }
    }
    return found ? UpdateRegister(kRegisterChargeVoltage, kChargeVoltageMask, code) : ESP_ERR_INVALID_ARG;
}

esp_err_t Tg28Esp::SetBatteryDetection(bool enabled) {
    return UpdateRegister(kRegisterBatteryDetection, kBatteryDetectionEnabled, enabled ? kBatteryDetectionEnabled : 0U);
}

esp_err_t Tg28Esp::ReadCharger(Tg28EspCharger& charger) const {
    if (device_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    std::array<uint8_t, 2U> input{};
    std::array<uint8_t, kChargeProfileBytes> profile{};
    std::array<uint8_t, kChargeProtectionBytes> protection{};
    uint8_t module = 0U;
    uint8_t ts = 0U;
    uint8_t jeita = 0U;
    esp_err_t status = ReadRegisters(kRegisterInputVoltageLimit, input.data(), input.size());
    if (status == ESP_OK) {
        status = ReadRegister(kRegisterModuleControl, module);
    }
    if (status == ESP_OK) {
        status = ReadRegister(kRegisterTsControl, ts);
    }
    if (status == ESP_OK) {
        status = ReadRegister(kRegisterJeita, jeita);
    }
    if (status == ESP_OK) {
        status = ReadRegisters(kRegisterChargeProfile, profile.data(), profile.size());
    }
    if (status == ESP_OK) {
        status = ReadRegisters(kRegisterChargeProtection, protection.data(), protection.size());
    }
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t input_code = input[1] & kInputCurrentLimitMask;
    const uint8_t precharge = profile[0] & kSmallCurrentMask;
    const uint8_t current = profile[1] & kChargeCurrentMask;
    const uint8_t termination = profile[2] & kSmallCurrentMask;
    const uint8_t voltage = profile[3] & kChargeVoltageMask;
    // A reserved code cannot be trusted as a setting.
    if (input_code >= kInputCurrentLimitsMa.size() || precharge > kSmallCurrentMaxCode ||
        current > kChargeCurrentMaxCode || termination > kSmallCurrentMaxCode || voltage == 0U ||
        voltage >= kChargeVoltagesMv.size()) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    charger = Tg28EspCharger{
        .input_limit_ma = kInputCurrentLimitsMa[input_code],
        .input_limit_mv = static_cast<uint16_t>(kInputVoltageLimitBaseMv +
                                                (input[0] & kInputVoltageLimitMask) * kInputVoltageLimitStepMv),
        .precharge_ma = static_cast<uint16_t>(precharge * kChargeCurrentFineStepMa),
        .current_ma = DecodeChargeCurrent(current),
        .termination_ma = static_cast<uint16_t>(termination * kChargeCurrentFineStepMa),
        .voltage_mv = kChargeVoltagesMv[voltage],
        .termination_enabled = (profile[2] & kChargeTerminationEnabled) != 0U,
        .enabled = (module & kModuleCellCharge) != 0U,
        .detection_enabled = (protection[1] & kBatteryDetectionEnabled) != 0U,
        // 1 selects the fixed input, which is when the pin stops protecting the charger.
        .ts_protection_selected = (ts & 0x10U) == 0U,
        .jeita_enabled = (jeita & 0x01U) != 0U,
        .precharge_timer_enabled = (protection[0] & kPrechargeTimerEnabled) != 0U,
        .charge_timer_enabled = (protection[0] & kChargeTimerEnabled) != 0U,
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::ReadSafetyTimer(Tg28EspSafetyTimer& timer) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterChargeProtection, value);
    if (status != ESP_OK) {
        return status;
    }
    timer = Tg28EspSafetyTimer{
        .precharge_min = static_cast<uint16_t>(kPrechargeTimerBaseMin + (value & kTimerMask) * kPrechargeTimerStepMin),
        .charge_hr = kChargeTimerHours[(value >> kChargeTimerShift) & kTimerMask],
        .precharge_enabled = (value & kPrechargeTimerEnabled) != 0U,
        .charge_enabled = (value & kChargeTimerEnabled) != 0U,
        .slow_under_limiting = (value & kChargeTimerSlowUnderLimiting) != 0U,
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::SetSafetyTimer(const Tg28EspSafetyTimer& timer) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    if (timer.precharge_min < kPrechargeTimerBaseMin ||
        timer.precharge_min > kPrechargeTimerBaseMin + 3U * kPrechargeTimerStepMin ||
        (timer.precharge_min - kPrechargeTimerBaseMin) % kPrechargeTimerStepMin != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t hours = 0U;
    bool found = false;
    for (size_t index = 0U; index < kChargeTimerHours.size(); ++index) {
        if (kChargeTimerHours[index] == timer.charge_hr) {
            hours = static_cast<uint8_t>(index);
            found = true;
        }
    }
    if (!found) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t value =
        static_cast<uint8_t>((timer.slow_under_limiting ? kChargeTimerSlowUnderLimiting : 0U) |
                             (timer.charge_enabled ? kChargeTimerEnabled : 0U) | (hours << kChargeTimerShift) |
                             (timer.precharge_enabled ? kPrechargeTimerEnabled : 0U) |
                             ((timer.precharge_min - kPrechargeTimerBaseMin) / kPrechargeTimerStepMin));
    // Bit 3 of REG67 is read only; every other bit belongs to the timer settings.
    return UpdateRegister(kRegisterChargeProtection, kChargeTimerMask, value);
}

esp_err_t Tg28Esp::ReadGaugeConfig(Tg28EspGaugeConfig& config) const {
    uint8_t module = 0U;
    uint8_t control = 0U;
    esp_err_t status = ReadRegister(kRegisterModuleControl, module);
    if (status == ESP_OK) {
        status = ReadRegister(kRegisterGaugeControl, control);
    }
    if (status != ESP_OK) {
        return status;
    }
    config = Tg28EspGaugeConfig{
        .enabled = (module & kModuleGauge) != 0U,
        .sram_selected = (control & kGaugeControlSramSelected) != 0U,
        .parameter_access_enabled = (control & kGaugeControlParameterAccess) != 0U,
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::SetFuelGaugeEnabled(bool enabled) {
    return UpdateRegister(kRegisterModuleControl, kModuleGauge, enabled ? kModuleGauge : 0U);
}

esp_err_t Tg28Esp::ReadStateOfCharge(uint8_t& percent) const {
    uint8_t module = 0U;
    esp_err_t status = ReadRegister(kRegisterModuleControl, module);
    if (status != ESP_OK) {
        return status;
    }
    if ((module & kModuleGauge) == 0U) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t value = 0U;
    status = ReadRegister(kRegisterBatteryPercent, value);
    if (status != ESP_OK) {
        return status;
    }
    if (value > 100U) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    percent = value;
    return ESP_OK;
}

esp_err_t Tg28Esp::ReadStateOfChargeThresholds(uint8_t& level1, uint8_t& level2) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterStateOfChargeLevels, value);
    if (status != ESP_OK) {
        return status;
    }
    level1 = value & kStateOfChargeLevelMask;
    level2 = static_cast<uint8_t>(kStateOfChargeLevel2Base +
                                  ((value >> kStateOfChargeLevel2Shift) & kStateOfChargeLevelMask));
    return ESP_OK;
}

esp_err_t Tg28Esp::SetStateOfChargeThresholds(uint8_t level1, uint8_t level2) {
    if (level1 > kStateOfChargeLevelMask || level2 < kStateOfChargeLevel2Base ||
        level2 > kStateOfChargeLevel2Base + kStateOfChargeLevelMask) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t value = static_cast<uint8_t>(((level2 - kStateOfChargeLevel2Base) << kStateOfChargeLevel2Shift) |
                                               (level1 << kStateOfChargeLevel1Shift));
    return UpdateRegister(kRegisterStateOfChargeLevels, 0xffU, value);
}

esp_err_t Tg28Esp::ResetFuelGauge() {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    // This is a command, not a setting. Never replay the register reset command.
    return WriteRegister(kRegisterGaugeReset, kGaugeReset);
}

esp_err_t Tg28Esp::ReadAdcEnabled(uint8_t& enabled) const { return ReadRegister(kRegisterAdcEnable, enabled); }

esp_err_t Tg28Esp::SetAdcEnabled(Tg28EspAdcChannel channel, bool enabled) {
    const uint8_t mask = static_cast<uint8_t>(channel);
    if (mask == 0U || (mask & ~0x3fU) != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    return UpdateRegister(kRegisterAdcEnable, mask, enabled ? mask : 0U);
}

esp_err_t Tg28Esp::ReadAdcCode(Tg28EspAdcChannel channel, uint16_t& code) const {
    // The general purpose channel has no documented data register in V1.0.
    if (channel == Tg28EspAdcChannel::kGp) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    const uint8_t mask = static_cast<uint8_t>(channel);
    if (mask == 0U || (mask & (mask - 1U)) != 0U || mask > static_cast<uint8_t>(Tg28EspAdcChannel::kDie)) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t enable = 0U;
    esp_err_t status = ReadRegister(kRegisterAdcEnable, enable);
    if (status != ESP_OK) {
        return status;
    }
    // The ADC only converts an enabled channel; a disabled one would answer a stale code.
    if ((enable & mask) == 0U) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t high_register = AdcDataRegister(channel);
    std::array<uint8_t, 2U> data{};
    status = ReadRegisters(high_register, data.data(), data.size());
    if (status != ESP_OK) {
        return status;
    }
    code = static_cast<uint16_t>((static_cast<uint16_t>(data[0] & kAdcHighByteMask) << 8U) | data[1]);
    return ESP_OK;
}

esp_err_t Tg28Esp::ReadAdcMicrovolts(Tg28EspAdcChannel channel, uint32_t& microvolts) const {
    uint16_t code = 0U;
    const esp_err_t status = ReadAdcCode(channel, code);
    if (status != ESP_OK) {
        return status;
    }
    uint32_t scale = kAdcMillivoltScaleMicrovolts;
    switch (channel) {
        case Tg28EspAdcChannel::kTs:
            if (code > kTsOverflowCode) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            scale = kAdcHalfMillivoltScaleMicrovolts;
            break;
        case Tg28EspAdcChannel::kDie:
            scale = kAdcTenthMillivoltScaleMicrovolts;
            break;
        case Tg28EspAdcChannel::kVbat:
        case Tg28EspAdcChannel::kVbus:
        case Tg28EspAdcChannel::kVsys:
        default:
            break;
    }
    microvolts = static_cast<uint32_t>(code) * scale;
    return ESP_OK;
}

esp_err_t Tg28Esp::ReadDieTemperature(int32_t& millicelsius) const {
    uint16_t code = 0U;
    const esp_err_t status = ReadAdcCode(Tg28EspAdcChannel::kDie, code);
    if (status != ESP_OK) {
        return status;
    }
    // T = 22 + (7274 - ADC) / 20 degrees Celsius.
    millicelsius = 22000 + (7274 - static_cast<int32_t>(code)) * 50;
    return ESP_OK;
}

uint16_t Tg28Esp::DecodeRailMillivolts(const RailInfo& rail, uint8_t code) {
    switch (rail.law) {
        case RailLaw::kDcdc1:
            return static_cast<uint16_t>(1500U + code * 100U);
        case RailLaw::kDcdcFine:
            // Codes up to 70 are 10 mV apart; from 71 on they are 20 mV apart.
            return code < 71U ? static_cast<uint16_t>(500U + code * 10U)
                              : static_cast<uint16_t>(1200U + (code - 70U) * 20U);
        case RailLaw::kHalf:
            return static_cast<uint16_t>(500U + code * 50U);
        case RailLaw::kLdo:
        default:
            return static_cast<uint16_t>(500U + code * 100U);
    }
}

uint32_t Tg28Esp::EncodeRailCode(const RailInfo& rail, uint16_t millivolts) {
    uint16_t base = 500U;
    uint16_t step = 100U;
    uint8_t first = 0U;
    switch (rail.law) {
        case RailLaw::kDcdc1:
            base = 1500U;
            break;
        case RailLaw::kHalf:
            step = 50U;
            break;
        case RailLaw::kDcdcFine:
            if (millivolts > 1200U) {
                base = 1200U;
                step = 20U;
                first = 70U;
            } else {
                step = 10U;
            }
            break;
        case RailLaw::kLdo:
            break;
        case RailLaw::kSwitch:
            return 0xffU;
    }
    if (millivolts < base || (millivolts - base) % step != 0U) {
        return 0xffU;
    }
    return first + (static_cast<uint32_t>(millivolts) - base) / step;
}

esp_err_t Tg28Esp::ReadRailEnabled(Tg28EspRail rail, bool& enabled) const {
    const size_t index = static_cast<size_t>(rail);
    if (index >= kRails.size()) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRails[index].enable_reg, value);
    if (status != ESP_OK) {
        return status;
    }
    enabled = (value & kRails[index].enable_bit) != 0U;
    return ESP_OK;
}

esp_err_t Tg28Esp::SetRailEnabled(Tg28EspRail rail, bool enabled) {
    const size_t index = static_cast<size_t>(rail);
    if (index >= kRails.size()) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t bit = kRails[index].enable_bit;
    return UpdateRegister(kRails[index].enable_reg, bit, enabled ? bit : 0U);
}

esp_err_t Tg28Esp::ReadOutputEnables(uint8_t& enables) const {
    return ReadRegister(kRails[static_cast<size_t>(Tg28EspRail::kDc1sw)].enable_reg, enables);
}

esp_err_t Tg28Esp::ReadRailMillivolts(Tg28EspRail rail, uint16_t& millivolts) const {
    const size_t index = static_cast<size_t>(rail);
    if (index >= kRails.size()) {
        return ESP_ERR_INVALID_ARG;
    }
    const RailInfo& info = kRails[index];
    if (info.voltage_reg == 0U) {
        // A switch passes the output of its upstream converter through.
        return ReadRailMillivolts(info.upstream, millivolts);
    }
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(info.voltage_reg, value);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t code = value & info.voltage_mask;
    if (code > info.maximum_code) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    millivolts = DecodeRailMillivolts(info, code);
    return ESP_OK;
}

esp_err_t Tg28Esp::SetRailMillivolts(Tg28EspRail rail, uint16_t millivolts) {
    const size_t index = static_cast<size_t>(rail);
    if (index >= kRails.size()) {
        return ESP_ERR_INVALID_ARG;
    }
    const RailInfo& info = kRails[index];
    if (info.voltage_reg == 0U) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    const uint32_t code = EncodeRailCode(info, millivolts);
    if (code > info.maximum_code) {
        return ESP_ERR_INVALID_ARG;
    }
    return UpdateRegister(info.voltage_reg, info.voltage_mask, static_cast<uint8_t>(code));
}

esp_err_t Tg28Esp::ReadDcdcForcedPwm(Tg28EspRail rail, bool& forced) const {
    // REG81[5:2] hold DCDC4 to DCDC1, in that order.
    if (rail > Tg28EspRail::kDcdc4) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterDcdcPwm, value);
    if (status != ESP_OK) {
        return status;
    }
    forced = (value & (1U << (static_cast<uint32_t>(rail) + 2U))) != 0U;
    return ESP_OK;
}

esp_err_t Tg28Esp::SetDcdcForcedPwm(Tg28EspRail rail, bool forced) {
    if (rail > Tg28EspRail::kDcdc4) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t bit = static_cast<uint8_t>(1U << (static_cast<uint32_t>(rail) + 2U));
    return UpdateRegister(kRegisterDcdcPwm, bit, forced ? bit : 0U);
}

esp_err_t Tg28Esp::ReadInterruptBanks(uint8_t reg, uint32_t& flags) const {
    std::array<uint8_t, kInterruptBanks> banks{};
    const esp_err_t status = ReadRegisters(reg, banks.data(), banks.size());
    flags = status == ESP_OK ? static_cast<uint32_t>(banks[0]) | static_cast<uint32_t>(banks[1]) << 8U |
                                   static_cast<uint32_t>(banks[2]) << 16U
                             : 0U;
    return status;
}

esp_err_t Tg28Esp::WriteInterruptBanks(uint8_t reg, uint32_t flags) const {
    if (device_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    // Bit 21 is reserved and must stay 0 in a write.
    if ((flags & ~kTg28EspInterruptAll) != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t data[]{reg, static_cast<uint8_t>(flags), static_cast<uint8_t>(flags >> 8U),
                         static_cast<uint8_t>(flags >> 16U)};
    return i2c_master_transmit(device_, data, sizeof(data), timeout_ms_);
}

esp_err_t Tg28Esp::ReadInterrupts(uint32_t& flags) const { return ReadInterruptBanks(kRegisterInterruptStatus, flags); }

esp_err_t Tg28Esp::ReadInterruptEnables(uint32_t& enables) const {
    return ReadInterruptBanks(kRegisterInterruptEnable, enables);
}

esp_err_t Tg28Esp::SetInterruptEnables(uint32_t enables) {
    return WriteInterruptBanks(kRegisterInterruptEnable, enables);
}

esp_err_t Tg28Esp::ClearInterrupts(uint32_t flags) { return WriteInterruptBanks(kRegisterInterruptStatus, flags); }

esp_err_t Tg28Esp::ReadPowerKeyTiming(Tg28EspPowerKeyTiming& timing) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterPowerKey, value);
    if (status != ESP_OK) {
        return status;
    }
    // ONLEVEL 128/512/1000/2000 ms, IRQLEVEL 1 to 2.5 s in 0.5 s steps, OFFLEVEL 4 to 10 s in 2 s steps.
    static constexpr std::array<uint16_t, 4U> kOnMilliseconds{128U, 512U, 1000U, 2000U};
    timing = Tg28EspPowerKeyTiming{
        .on_ms = kOnMilliseconds[value & 0x03U],
        .irq_ms = static_cast<uint16_t>(1000U + ((value >> 4U) & 0x03U) * 500U),
        .off_ms = static_cast<uint16_t>(4000U + ((value >> 2U) & 0x03U) * 2000U),
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::SetPowerKeyTiming(const Tg28EspPowerKeyTiming& timing) {
    if (timing.irq_ms < 1000U || timing.irq_ms > 2500U || timing.irq_ms % 500U != 0U || timing.off_ms < 4000U ||
        timing.off_ms > 10000U || timing.off_ms % 2000U != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    static constexpr std::array<uint16_t, 4U> kOnMilliseconds{128U, 512U, 1000U, 2000U};
    uint8_t on = 0U;
    bool found = false;
    for (size_t index = 0U; index < kOnMilliseconds.size(); ++index) {
        if (kOnMilliseconds[index] == timing.on_ms) {
            on = static_cast<uint8_t>(index);
            found = true;
        }
    }
    if (!found) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t value =
        static_cast<uint8_t>(((timing.irq_ms - 1000U) / 500U << 4U) | ((timing.off_ms - 4000U) / 2000U << 2U) | on);
    return UpdateRegister(kRegisterPowerKey, 0x3fU, value);
}

esp_err_t Tg28Esp::ReadSleepConfig(Tg28EspSleepConfig& config) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterSleep, value);
    if (status != ESP_OK) {
        return status;
    }
    config = Tg28EspSleepConfig{
        .irq_wakeup = (value & 0x10U) != 0U,
        .pull_pwrok_low = (value & 0x08U) != 0U,
        .restore_previous_voltage = (value & 0x04U) != 0U,
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::ReadSleepControls(bool& sleep, bool& wake) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterSleep, value);
    if (status != ESP_OK) {
        return status;
    }
    sleep = (value & 0x01U) != 0U;
    wake = (value & 0x02U) != 0U;
    return ESP_OK;
}

esp_err_t Tg28Esp::SleepCommand(const Tg28EspSleepConfig& config, uint8_t command) const {
    const uint8_t value = static_cast<uint8_t>((config.irq_wakeup ? 0x10U : 0U) | (config.pull_pwrok_low ? 0x08U : 0U) |
                                               (config.restore_previous_voltage ? 0x04U : 0U) | command);
    return WriteRegister(kRegisterSleep, value);
}

esp_err_t Tg28Esp::EnterSleep(const Tg28EspSleepConfig& config) { return SleepCommand(config, 0x01U); }

esp_err_t Tg28Esp::RequestWakeup(const Tg28EspSleepConfig& config) {
    bool sleep = false;
    bool wake = false;
    const esp_err_t status = ReadSleepControls(sleep, wake);
    if (status != ESP_OK) {
        return status;
    }
    // The PMU wakes from an armed sleep only; SLEEP_EN stays asserted in the write.
    return sleep ? SleepCommand(config, 0x03U) : ESP_ERR_INVALID_STATE;
}

esp_err_t Tg28Esp::ReadWatchdog(Tg28EspWatchdog& watchdog) const {
    uint8_t module = 0U;
    uint8_t control = 0U;
    esp_err_t status = ReadRegister(kRegisterModuleControl, module);
    if (status == ESP_OK) {
        status = ReadRegister(kRegisterWatchdogControl, control);
    }
    if (status != ESP_OK) {
        return status;
    }
    watchdog = Tg28EspWatchdog{
        .enabled = (module & kModuleWatchdog) != 0U,
        // 1, 2, 4 ... 128 s.
        .seconds = static_cast<uint16_t>(1U << (control & 0x07U)),
        .action = static_cast<Tg28EspWatchdogAction>((control >> 4U) & 0x03U),
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::ConfigureWatchdog(uint16_t seconds, Tg28EspWatchdogAction action) {
    // A watchdog that resets the system or cycles the rails is a protection change;
    // one that only interrupts is not.
    if (action != Tg28EspWatchdogAction::kIrq) {
        const esp_err_t allowed = RequireProtectionOptIn();
        if (allowed != ESP_OK) {
            return allowed;
        }
    }
    if (seconds == 0U || seconds > 128U || (seconds & (seconds - 1U)) != 0U ||
        action > Tg28EspWatchdogAction::kPowerCycleRails) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t code = 0U;
    for (uint16_t value = seconds; value > 1U; value >>= 1U) {
        ++code;
    }
    return UpdateRegister(kRegisterWatchdogControl, 0x3fU,
                          static_cast<uint8_t>((static_cast<uint8_t>(action) << 4U) | code));
}

esp_err_t Tg28Esp::SetWatchdogEnabled(bool enabled) {
    if (enabled) {
        // Enabling a watchdog that is set to reset the system is a protection change.
        uint8_t control = 0U;
        const esp_err_t status = ReadRegister(kRegisterWatchdogControl, control);
        if (status != ESP_OK) {
            return status;
        }
        if ((control & 0x30U) != 0U) {
            const esp_err_t allowed = RequireProtectionOptIn();
            if (allowed != ESP_OK) {
                return allowed;
            }
        }
    }
    return UpdateRegister(kRegisterModuleControl, kModuleWatchdog, enabled ? kModuleWatchdog : 0U);
}

esp_err_t Tg28Esp::FeedWatchdog() {
    uint8_t control = 0U;
    const esp_err_t status = ReadRegister(kRegisterWatchdogControl, control);
    if (status != ESP_OK) {
        return status;
    }
    return WriteRegister(kRegisterWatchdogControl, static_cast<uint8_t>(control | 0x08U));
}

esp_err_t Tg28Esp::ReadChgled(Tg28EspChgled& led) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterChgled, value);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t mode = (value >> 1U) & 0x03U;
    if (mode > static_cast<uint8_t>(Tg28EspChgledMode::kManual)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    led = Tg28EspChgled{
        .enabled = (value & 0x01U) != 0U,
        .mode = static_cast<Tg28EspChgledMode>(mode),
        .output = static_cast<Tg28EspChgledOutput>((value >> 4U) & 0x03U),
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::SetChgled(const Tg28EspChgled& led) {
    if (led.mode > Tg28EspChgledMode::kManual || led.output > Tg28EspChgledOutput::kLow) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t value = static_cast<uint8_t>((static_cast<uint8_t>(led.output) << 4U) |
                                               (static_cast<uint8_t>(led.mode) << 1U) | (led.enabled ? 0x01U : 0U));
    return UpdateRegister(kRegisterChgled, 0x37U, value);
}

esp_err_t Tg28Esp::ReadDataBuffer(std::array<uint8_t, 4U>& data) const {
    return ReadRegisters(kRegisterDataBuffer, data.data(), data.size());
}

esp_err_t Tg28Esp::WriteDataBuffer(const std::array<uint8_t, 4U>& data) {
    if (device_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const std::array<uint8_t, kDataBufferBytes + 1U> packet{kRegisterDataBuffer, data[0], data[1], data[2], data[3]};
    return i2c_master_transmit(device_, packet.data(), packet.size(), timeout_ms_);
}

esp_err_t Tg28Esp::ReadGpio1(bool& drive_low) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterGpio1, value);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t mode = (value >> 2U) & 0x03U;
    if (mode > 1U) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    drive_low = mode == 1U;
    return ESP_OK;
}

esp_err_t Tg28Esp::SetGpio1(bool drive_low) { return UpdateRegister(kRegisterGpio1, 0x0cU, drive_low ? 0x04U : 0U); }

esp_err_t Tg28Esp::RequestPowerOff() {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterPowerControl, value);
    if (status != ESP_OK) {
        return status;
    }
    // Bit 1 restarts the system; it must never be replayed alongside the power-off.
    return WriteRegister(kRegisterPowerControl, static_cast<uint8_t>((value & ~0x03U) | kPowerControlSoftPowerOff));
}

esp_err_t Tg28Esp::RequestRestart() {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterPowerControl, value);
    if (status != ESP_OK) {
        return status;
    }
    // Bit 0 powers the PMU off; it must never be replayed alongside the restart.
    return WriteRegister(kRegisterPowerControl, static_cast<uint8_t>((value & ~0x03U) | kPowerControlRestart));
}

esp_err_t Tg28Esp::ReadBatfetAtPowerOff(bool& enabled) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterBatfetControl, value);
    enabled = (value & kBatfetOnWhenPoweredOff) != 0U;
    return status;
}

esp_err_t Tg28Esp::SetBatfetAtPowerOff(bool enabled) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    return UpdateRegister(kRegisterBatfetControl, kBatfetOnWhenPoweredOff, enabled ? kBatfetOnWhenPoweredOff : 0U);
}

esp_err_t Tg28Esp::ReadPowerControl(Tg28EspPowerControl& control) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterPowerControl, value);
    if (status != ESP_OK) {
        return status;
    }
    control = Tg28EspPowerControl{
        .off_discharge_enabled = (value & kPowerControlOffDischarge) != 0U,
        .pwrok_low_restarts = (value & kPowerControlPwrokRestarts) != 0U,
        .power_key_16s_shuts_down = (value & kPowerControlKey16s) != 0U,
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::SetPowerControl(const Tg28EspPowerControl& control) {
    // The two command bits of REG10 are left alone.
    const uint8_t value = static_cast<uint8_t>((control.off_discharge_enabled ? kPowerControlOffDischarge : 0U) |
                                               (control.pwrok_low_restarts ? kPowerControlPwrokRestarts : 0U) |
                                               (control.power_key_16s_shuts_down ? kPowerControlKey16s : 0U));
    return UpdateRegister(kRegisterPowerControl, kPowerControlMask, value);
}

esp_err_t Tg28Esp::ReadDieProtection(Tg28EspDieProtection& protection) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterDieControl, value);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t code = (value >> kDieWarningShift) & kDieWarningMask;
    if (code > kDieWarningMaximumCode) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    protection.warning_celsius = static_cast<uint16_t>(kDieWarningBaseCelsius + code * kDieWarningStepCelsius);
    protection.enabled = (value & kDieDetectEnabled) != 0U;
    return ESP_OK;
}

esp_err_t Tg28Esp::SetDieProtection(const Tg28EspDieProtection& protection) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    if (protection.warning_celsius < kDieWarningBaseCelsius ||
        protection.warning_celsius > kDieWarningBaseCelsius + kDieWarningMaximumCode * kDieWarningStepCelsius ||
        (protection.warning_celsius - kDieWarningBaseCelsius) % kDieWarningStepCelsius != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t code =
        static_cast<uint8_t>((protection.warning_celsius - kDieWarningBaseCelsius) / kDieWarningStepCelsius);
    const uint8_t value =
        static_cast<uint8_t>((code << kDieWarningShift) | (protection.enabled ? kDieDetectEnabled : 0U));
    return UpdateRegister(kRegisterDieControl, kDieWarningMask << kDieWarningShift | kDieDetectEnabled, value);
}

// The three-bit voltage registers share one law.
namespace {

esp_err_t ReadThreeBitVoltage(const Tg28Esp& pmu, uint8_t reg, uint16_t base_mv, uint16_t& millivolts) {
    uint8_t value = 0U;
    const esp_err_t status = pmu.ReadRegister(reg, value);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t code = value & kThreeBitMask;
    if (code > kThreeBitMaximumCode) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    millivolts = static_cast<uint16_t>(base_mv + code * kHundredMillivoltStepMv);
    return ESP_OK;
}

}  // namespace

esp_err_t Tg28Esp::ReadMinimumSystemVoltage(uint16_t& millivolts) const {
    return ReadThreeBitVoltage(*this, kRegisterMinimumSystemVoltage, kMinimumSystemVoltageBaseMv, millivolts);
}

esp_err_t Tg28Esp::SetMinimumSystemVoltage(uint16_t millivolts) {
    if (millivolts < kMinimumSystemVoltageBaseMv ||
        millivolts > kMinimumSystemVoltageBaseMv + kThreeBitMaximumCode * kHundredMillivoltStepMv ||
        (millivolts - kMinimumSystemVoltageBaseMv) % kHundredMillivoltStepMv != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t code = static_cast<uint8_t>((millivolts - kMinimumSystemVoltageBaseMv) / kHundredMillivoltStepMv);
    return UpdateRegister(kRegisterMinimumSystemVoltage, kThreeBitMask, code);
}

esp_err_t Tg28Esp::ReadPowerOffPolicy(Tg28EspPowerOffPolicy& policy) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterPowerOffEnable, value);
    if (status != ESP_OK) {
        return status;
    }
    policy = Tg28EspPowerOffPolicy{
        .die_over_temperature_enabled = (value & kEnableDiePowerOff) != 0U,
        .power_key_enabled = (value & kEnablePowerKeyPowerOff) != 0U,
        .power_key_restarts = (value & kPowerKeyRestarts) != 0U,
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::SetPowerOffPolicy(const Tg28EspPowerOffPolicy& policy) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    const uint8_t value = static_cast<uint8_t>((policy.die_over_temperature_enabled ? kEnableDiePowerOff : 0U) |
                                               (policy.power_key_enabled ? kEnablePowerKeyPowerOff : 0U) |
                                               (policy.power_key_restarts ? kPowerKeyRestarts : 0U));
    return UpdateRegister(kRegisterPowerOffEnable, 0x07U, value);
}

esp_err_t Tg28Esp::ReadDcdcProtection(Tg28EspDcdcProtection& protection) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterDcdcFaultControl, value);
    if (status != ESP_OK) {
        return status;
    }
    protection.over_voltage_powers_off = (value & kDcdcOverVoltagePowersOff) != 0U;
    for (size_t index = 0U; index < protection.under_voltage_powers_off.size(); ++index) {
        protection.under_voltage_powers_off[index] = (value & (1U << index)) != 0U;
    }
    return ESP_OK;
}

esp_err_t Tg28Esp::SetDcdcProtection(const Tg28EspDcdcProtection& protection) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    uint8_t value = protection.over_voltage_powers_off ? kDcdcOverVoltagePowersOff : 0U;
    for (size_t index = 0U; index < protection.under_voltage_powers_off.size(); ++index) {
        if (protection.under_voltage_powers_off[index]) {
            value = static_cast<uint8_t>(value | (1U << index));
        }
    }
    // Bit 4 of REG23 is reserved and stays as it is.
    return UpdateRegister(kRegisterDcdcFaultControl, kDcdcOverVoltagePowersOff | kDcdcUnderVoltagePowersOffMask, value);
}

esp_err_t Tg28Esp::ReadPowerOffVoltage(uint16_t& millivolts) const {
    return ReadThreeBitVoltage(*this, kRegisterPowerOffVoltage, kPowerOffVoltageBaseMv, millivolts);
}

esp_err_t Tg28Esp::SetPowerOffVoltage(uint16_t millivolts) {
    if (millivolts < kPowerOffVoltageBaseMv ||
        millivolts > kPowerOffVoltageBaseMv + kThreeBitMaximumCode * kHundredMillivoltStepMv ||
        (millivolts - kPowerOffVoltageBaseMv) % kHundredMillivoltStepMv != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t code = static_cast<uint8_t>((millivolts - kPowerOffVoltageBaseMv) / kHundredMillivoltStepMv);
    return UpdateRegister(kRegisterPowerOffVoltage, kThreeBitMask, code);
}

esp_err_t Tg28Esp::ReadPwrok(Tg28EspPwrok& pwrok) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterPwrok, value);
    if (status != ESP_OK) {
        return status;
    }
    pwrok = Tg28EspPwrok{
        .pin_checked = (value & kPwrokPinChecked) != 0U,
        .power_off_delayed = (value & kPwrokPowerOffDelayed) != 0U,
        .power_off_reversed = (value & kPwrokPowerOffReversed) != 0U,
        .delay_ms = kPwrokDelaysMs[value & kPwrokDelayMask],
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::SetPwrok(const Tg28EspPwrok& pwrok) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    uint8_t delay = 0U;
    bool found = false;
    for (size_t index = 0U; index < kPwrokDelaysMs.size(); ++index) {
        if (kPwrokDelaysMs[index] == pwrok.delay_ms) {
            delay = static_cast<uint8_t>(index);
            found = true;
        }
    }
    if (!found) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t value = static_cast<uint8_t>((pwrok.pin_checked ? kPwrokPinChecked : 0U) |
                                               (pwrok.power_off_delayed ? kPwrokPowerOffDelayed : 0U) |
                                               (pwrok.power_off_reversed ? kPwrokPowerOffReversed : 0U) | delay);
    return UpdateRegister(kRegisterPwrok, 0x1fU, value);
}

// The two-bit field of each output in the fast power-on registers, in the order of
// Tg28EspRail. A field is eight times the register's distance from REG28 plus its
// lowest bit.
constexpr std::array<uint8_t, 13U> kFastPowerOnFields{
    0U,  2U,  4U,  6U,   // DCDC1 to DCDC4: REG28 bits 1:0 up to 7:6
    10U, 12U, 14U, 16U,  // ALDO1 to ALDO3: REG29 bits 3:2 up to 7:6; ALDO4: REG2A bits 1:0
    18U, 20U, 22U, 24U,  // BLDO1 and BLDO2: REG2A bits 3:2 and 5:4; CPUSLDO: REG2A bits 7:6; DC1SW: REG2B bits 1:0
    26U,                 // DC4SW: REG2B bits 3:2
};

esp_err_t Tg28Esp::ReadFastPowerOn(Tg28EspFastPowerOn& sequence) const {
    // One read per register, as with the writes: the datasheet does not say that a
    // read of REG28 continues into the registers after it.
    std::array<uint8_t, kFastPowerOnBytes> data{};
    for (size_t index = 0U; index < data.size(); ++index) {
        const esp_err_t status = ReadRegister(static_cast<uint8_t>(kRegisterFastPowerOn0 + index), data[index]);
        if (status != ESP_OK) {
            return status;
        }
    }
    sequence = Tg28EspFastPowerOn{};
    for (size_t rail = 0U; rail < kFastPowerOnFields.size(); ++rail) {
        const uint8_t field = kFastPowerOnFields[rail];
        const uint8_t code = (data[field / 8U] >> (field % 8U)) & 0x03U;
        // 00 to 10 are the startup steps 1 to 3; 11 takes the output out of the sequence.
        sequence.step[rail] = code == 3U ? 0U : static_cast<uint8_t>(code + 1U);
    }
    sequence.enabled = (data[3U] & 0x80U) != 0U;
    sequence.fast_wakeup = (data[3U] & 0x40U) != 0U;
    return ESP_OK;
}

esp_err_t Tg28Esp::SetFastPowerOn(const Tg28EspFastPowerOn& sequence) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    for (const uint8_t step : sequence.step) {
        if (step > 3U) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    // One read-modify-write per register: the datasheet does not say that a write
    // to REG28 continues into the registers after it.
    for (size_t rail = 0U; rail < kFastPowerOnFields.size(); ++rail) {
        const uint8_t field = kFastPowerOnFields[rail];
        const uint8_t shift = static_cast<uint8_t>(field % 8U);
        const uint8_t register_address = static_cast<uint8_t>(kRegisterFastPowerOn0 + field / 8U);
        // 00 to 10 are the startup steps 1 to 3; 11 takes the output out of the sequence.
        const uint8_t code = sequence.step[rail] == 0U ? 3U : static_cast<uint8_t>(sequence.step[rail] - 1U);
        const esp_err_t status =
            UpdateRegister(register_address, static_cast<uint8_t>(0x03U << shift), static_cast<uint8_t>(code << shift));
        if (status != ESP_OK) {
            return status;
        }
    }
    // An earlier write can have landed when a later one fails: the caller then sees the
    // error with the sequence half updated.
    return UpdateRegister(kRegisterFastPowerOn0 + 3U, 0xc0U,
                          static_cast<uint8_t>((sequence.enabled ? 0x80U : 0U) | (sequence.fast_wakeup ? 0x40U : 0U)));
}

esp_err_t Tg28Esp::ReadTsControl(Tg28EspTsControl& control) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterTsControl, value);
    if (status != ESP_OK) {
        return status;
    }
    control.fixed_input = (value & kTsFixedInput) != 0U;
    control.current_source = static_cast<Tg28EspTsCurrentSource>((value >> kTsSourceShift) & kTsSourceMask);
    control.current_ua = kTsCurrentsUa[value & kTsCurrentMask];
    return ESP_OK;
}

esp_err_t Tg28Esp::SetTsControl(const Tg28EspTsControl& control) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    if (control.current_source > Tg28EspTsCurrentSource::kAlwaysOn) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t current = 0U;
    bool found = false;
    for (size_t index = 0U; index < kTsCurrentsUa.size(); ++index) {
        if (kTsCurrentsUa[index] == control.current_ua) {
            current = static_cast<uint8_t>(index);
            found = true;
        }
    }
    if (!found) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t value =
        static_cast<uint8_t>((control.fixed_input ? kTsFixedInput : 0U) |
                             (static_cast<uint8_t>(control.current_source) << kTsSourceShift) | current);
    return UpdateRegister(kRegisterTsControl, 0x1fU, value);
}

esp_err_t Tg28Esp::ReadTemperatureThresholds(Tg28EspTemperatureThresholds& thresholds) const {
    std::array<uint8_t, kTsThresholdBytes> data{};
    const esp_err_t status = ReadRegisters(kRegisterTsThresholds, data.data(), data.size());
    if (status != ESP_OK) {
        return status;
    }
    thresholds = Tg28EspTemperatureThresholds{
        .rise_hysteresis_mv = static_cast<uint16_t>(data[0] * kTsRiseHysteresisStepMv),
        .fall_hysteresis_mv = static_cast<uint16_t>(data[1] * kTsFallHysteresisStepMv),
        .charge_low_mv = static_cast<uint16_t>(data[2] * kTsLowThresholdStepMv),
        .charge_high_mv = static_cast<uint16_t>(data[3] * kTsHighThresholdStepMv),
        .work_low_mv = static_cast<uint16_t>(data[4] * kTsLowThresholdStepMv),
        .work_high_mv = static_cast<uint16_t>(data[5] * kTsHighThresholdStepMv),
    };
    return ESP_OK;
}

esp_err_t Tg28Esp::SetTemperatureThresholds(const Tg28EspTemperatureThresholds& thresholds) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    // Every field is checked before the first write, so a bad one leaves the profile whole.
    const std::array<uint16_t, 6U> kValues{thresholds.rise_hysteresis_mv, thresholds.fall_hysteresis_mv,
                                           thresholds.charge_low_mv,      thresholds.charge_high_mv,
                                           thresholds.work_low_mv,        thresholds.work_high_mv};
    const std::array<uint16_t, 6U> kSteps{kTsRiseHysteresisStepMv, kTsFallHysteresisStepMv, kTsLowThresholdStepMv,
                                          kTsHighThresholdStepMv,  kTsLowThresholdStepMv,   kTsHighThresholdStepMv};
    std::array<uint8_t, kTsThresholdBytes> data{};
    for (size_t index = 0U; index < kValues.size(); ++index) {
        if (kValues[index] % kSteps[index] != 0U || kValues[index] / kSteps[index] > 0xffU) {
            return ESP_ERR_INVALID_ARG;
        }
        data[index] = static_cast<uint8_t>(kValues[index] / kSteps[index]);
    }
    for (size_t index = 0U; index < data.size(); ++index) {
        const esp_err_t status = WriteRegister(static_cast<uint8_t>(kRegisterTsThresholds + index), data[index]);
        if (status != ESP_OK) {
            return status;
        }
    }
    return ESP_OK;
}

esp_err_t Tg28Esp::ReadJeita(Tg28EspJeita& jeita) const {
    uint8_t enable = 0U;
    esp_err_t status = ReadRegister(kRegisterJeita, enable);
    if (status != ESP_OK) {
        return status;
    }
    std::array<uint8_t, 3U> data{};
    status = ReadRegisters(kRegisterJeita + 1U, data.data(), data.size());
    if (status != ESP_OK) {
        return status;
    }
    jeita = Tg28EspJeita{
        .enabled = (enable & kJeitaEnabled) != 0U,
        .warm_current_halved = (data[0] & kJeitaWarmCurrentHalved) != 0U,
        .cool_current_halved = (data[0] & kJeitaCoolCurrentHalved) != 0U,
        .warm_voltage_steps = static_cast<uint8_t>((data[0] >> kJeitaWarmVoltageShift) & kJeitaVoltageStepsMask),
        .cool_voltage_steps = static_cast<uint8_t>(data[0] & kJeitaVoltageStepsMask),
        .cool_mv = static_cast<uint16_t>(data[1] * kJeitaCoolStepMv),
        .warm_mv = static_cast<uint16_t>(data[2] * kJeitaWarmStepMv),
    };
    if (jeita.warm_voltage_steps > kJeitaMaximumSteps || jeita.cool_voltage_steps > kJeitaMaximumSteps) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

esp_err_t Tg28Esp::SetJeita(const Tg28EspJeita& jeita) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    if (jeita.warm_voltage_steps > kJeitaMaximumSteps || jeita.cool_voltage_steps > kJeitaMaximumSteps ||
        jeita.cool_mv % kJeitaCoolStepMv != 0U || jeita.cool_mv / kJeitaCoolStepMv > 0xffU ||
        jeita.warm_mv % kJeitaWarmStepMv != 0U || jeita.warm_mv / kJeitaWarmStepMv > 0xffU) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t profile =
        static_cast<uint8_t>((jeita.warm_current_halved ? kJeitaWarmCurrentHalved : 0U) |
                             (jeita.cool_current_halved ? kJeitaCoolCurrentHalved : 0U) |
                             (jeita.warm_voltage_steps << kJeitaWarmVoltageShift) | jeita.cool_voltage_steps);
    const uint8_t values[]{profile, static_cast<uint8_t>(jeita.cool_mv / kJeitaCoolStepMv),
                           static_cast<uint8_t>(jeita.warm_mv / kJeitaWarmStepMv)};
    // Keep JEITA off until the entire profile has been committed to the PMU.
    esp_err_t status = UpdateRegister(kRegisterJeita, kJeitaEnabled, 0U);
    if (status != ESP_OK) {
        return status;
    }
    for (size_t index = 0U; index < sizeof(values); ++index) {
        const uint8_t mask = index == 0U ? 0x5fU : 0xffU;
        status = UpdateRegister(static_cast<uint8_t>(kRegisterJeita + 1U + index), mask, values[index]);
        if (status != ESP_OK) {
            return status;
        }
    }
    return jeita.enabled ? UpdateRegister(kRegisterJeita, kJeitaEnabled, kJeitaEnabled) : ESP_OK;
}

esp_err_t Tg28Esp::ReadThermalRegulation(uint16_t& celsius) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterThermalRegulation, value);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t code = value & kThermalRegulationMask;
    if (code >= kThermalRegulationCelsius.size()) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    celsius = kThermalRegulationCelsius[code];
    return ESP_OK;
}

esp_err_t Tg28Esp::SetThermalRegulation(uint16_t celsius) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    uint8_t code = 0U;
    bool found = false;
    for (size_t index = 0U; index < kThermalRegulationCelsius.size(); ++index) {
        if (kThermalRegulationCelsius[index] == celsius) {
            code = static_cast<uint8_t>(index);
            found = true;
        }
    }
    return found ? UpdateRegister(kRegisterThermalRegulation, kThermalRegulationMask, code) : ESP_ERR_INVALID_ARG;
}

esp_err_t Tg28Esp::ReadButtonBatteryChargeEnabled(bool& enabled) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterModuleControl, value);
    enabled = status == ESP_OK && (value & kModuleButtonCharge) != 0U;
    return status;
}

esp_err_t Tg28Esp::SetButtonBatteryChargeEnabled(bool enabled) {
    return UpdateRegister(kRegisterModuleControl, kModuleButtonCharge, enabled ? kModuleButtonCharge : 0U);
}

esp_err_t Tg28Esp::ReadButtonBatteryVoltage(uint16_t& millivolts) const {
    return ReadThreeBitVoltage(*this, kRegisterButtonBatteryVoltage, kButtonBatteryVoltageBaseMv, millivolts);
}

esp_err_t Tg28Esp::SetButtonBatteryVoltage(uint16_t millivolts) {
    if (millivolts < kButtonBatteryVoltageBaseMv ||
        millivolts > kButtonBatteryVoltageBaseMv + kThreeBitMaximumCode * kHundredMillivoltStepMv ||
        (millivolts - kButtonBatteryVoltageBaseMv) % kHundredMillivoltStepMv != 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t code = static_cast<uint8_t>((millivolts - kButtonBatteryVoltageBaseMv) / kHundredMillivoltStepMv);
    return UpdateRegister(kRegisterButtonBatteryVoltage, kThreeBitMask, code);
}

esp_err_t Tg28Esp::SetGaugeModelSource(bool sram) {
    return UpdateRegister(kRegisterGaugeControl, kGaugeControlSramSelected, sram ? kGaugeControlSramSelected : 0U);
}

esp_err_t Tg28Esp::SetGaugeModelWritable(bool writable) {
    return UpdateRegister(kRegisterGaugeControl, kGaugeControlParameterAccess,
                          writable ? kGaugeControlParameterAccess : 0U);
}

esp_err_t Tg28Esp::ReadBatteryModel(uint8_t& model) const { return ReadRegister(kRegisterBatteryModel, model); }

esp_err_t Tg28Esp::SetSleepConfig(const Tg28EspSleepConfig& config) {
    // The configuration bits alone: the sleep and wake commands are left as they are.
    const uint8_t value = static_cast<uint8_t>((config.irq_wakeup ? 0x10U : 0U) | (config.pull_pwrok_low ? 0x08U : 0U) |
                                               (config.restore_previous_voltage ? 0x04U : 0U));
    return UpdateRegister(kRegisterSleep, 0x1cU, value);
}

esp_err_t Tg28Esp::ReadDcdcContinuousConduction(bool& enabled) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterDcdcControl, value);
    enabled = status == ESP_OK && (value & kDcdcContinuousConduction) != 0U;
    return status;
}

esp_err_t Tg28Esp::SetDcdcContinuousConduction(bool enabled) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    return UpdateRegister(kRegisterDcdcControl, kDcdcContinuousConduction, enabled ? kDcdcContinuousConduction : 0U);
}

esp_err_t Tg28Esp::ReadDcdcVoltageRampNs(uint32_t& nanoseconds) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterDcdcControl, value);
    if (status != ESP_OK) {
        return status;
    }
    // The datasheet gives 15.625 and 31.250 us; nanoseconds keep both exactly.
    nanoseconds = (value & kDcdcSlowRamp) != 0U ? kDcdcRampSlowNs : kDcdcRampFastNs;
    return ESP_OK;
}

esp_err_t Tg28Esp::SetDcdcVoltageRampNs(uint32_t nanoseconds) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    if (nanoseconds != kDcdcRampFastNs && nanoseconds != kDcdcRampSlowNs) {
        return ESP_ERR_INVALID_ARG;
    }
    return UpdateRegister(kRegisterDcdcControl, kDcdcSlowRamp, nanoseconds == kDcdcRampSlowNs ? kDcdcSlowRamp : 0U);
}

esp_err_t Tg28Esp::ReadDcdcGradualVoltage(Tg28EspRail rail, bool& enabled) const {
    // Only DCDC2 and DCDC3 change their voltage step by step; the bit is the top one of
    // their voltage register.
    if (rail != Tg28EspRail::kDcdc2 && rail != Tg28EspRail::kDcdc3) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRails[static_cast<size_t>(rail)].voltage_reg, value);
    enabled = status == ESP_OK && (value & kDcdcGradualVoltageBit) != 0U;
    return status;
}

esp_err_t Tg28Esp::SetDcdcGradualVoltage(Tg28EspRail rail, bool enabled) {
    if (rail != Tg28EspRail::kDcdc2 && rail != Tg28EspRail::kDcdc3) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    return UpdateRegister(kRails[static_cast<size_t>(rail)].voltage_reg, kDcdcGradualVoltageBit,
                          enabled ? kDcdcGradualVoltageBit : 0U);
}

esp_err_t Tg28Esp::ReadDcdcFrequencySpread(uint16_t& kilohertz) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterDcdcPwm, value);
    if (status != ESP_OK) {
        return status;
    }
    kilohertz = (value & kDcdcSpreadEnabled) == 0U ? 0U : ((value & kDcdcSpreadWide) != 0U ? 100U : 50U);
    return ESP_OK;
}

esp_err_t Tg28Esp::SetDcdcFrequencySpread(uint16_t kilohertz) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    if (kilohertz != 0U && kilohertz != 50U && kilohertz != 100U) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t value =
        kilohertz == 0U ? 0U : static_cast<uint8_t>(kDcdcSpreadEnabled | (kilohertz == 100U ? kDcdcSpreadWide : 0U));
    return UpdateRegister(kRegisterDcdcPwm, kDcdcSpreadEnabled | kDcdcSpreadWide, value);
}

esp_err_t Tg28Esp::ReadDcdcUnderVoltageDelayUs(uint16_t& microseconds) const {
    uint8_t value = 0U;
    const esp_err_t status = ReadRegister(kRegisterDcdcPwm, value);
    if (status != ESP_OK) {
        return status;
    }
    microseconds = kDcdcUnderVoltageDelaysUs[value & kDcdcUnderVoltageDelayMask];
    return ESP_OK;
}

esp_err_t Tg28Esp::SetDcdcUnderVoltageDelayUs(uint16_t microseconds) {
    const esp_err_t allowed = RequireProtectionOptIn();
    if (allowed != ESP_OK) {
        return allowed;
    }
    uint8_t code = 0U;
    bool found = false;
    for (size_t index = 0U; index < kDcdcUnderVoltageDelaysUs.size(); ++index) {
        if (kDcdcUnderVoltageDelaysUs[index] == microseconds) {
            code = static_cast<uint8_t>(index);
            found = true;
        }
    }
    return found ? UpdateRegister(kRegisterDcdcPwm, kDcdcUnderVoltageDelayMask, code) : ESP_ERR_INVALID_ARG;
}

esp_err_t Tg28Esp::FindPowerOnDifferences(uint32_t domains, std::span<Tg28EspPowerOnDifference> differences,
                                          size_t& count) const {
    count = 0U;
    namespace defaults = tg28_esp_defaults;
    // The power-on table has more than one row for a register whose fixed and programmed
    // bits are listed apart. The rows of one register are read once and reported once.
    for (size_t first = 0U; first < std::size(defaults::kRegisters);) {
        const uint8_t address = defaults::kRegisters[first].address;
        size_t last = first;
        uint8_t expected = 0U;
        uint8_t mask = 0U;
        uint8_t programmed = 0U;
        while (last < std::size(defaults::kRegisters) && defaults::kRegisters[last].address == address) {
            const defaults::Register& row = defaults::kRegisters[last];
            // Only the rows of the selected domains are compared: the other bits of the
            // register belong to a domain that was not asked for.
            if ((row.domain & domains) != 0U) {
                expected = static_cast<uint8_t>(expected | (row.value & row.mask));
                mask = static_cast<uint8_t>(mask | row.mask);
                programmed = static_cast<uint8_t>(programmed | row.programmed);
            }
            ++last;
        }
        first = last;
        if (mask == 0U) {
            continue;
        }
        uint8_t actual = 0U;
        const esp_err_t status = ReadRegister(address, actual);
        if (status != ESP_OK) {
            return status;
        }
        const uint8_t changed = static_cast<uint8_t>((actual ^ expected) & mask);
        if (changed == 0U) {
            continue;
        }
        if (count >= differences.size()) {
            // Every entry is used and at least one difference is left over.
            return ESP_ERR_INVALID_SIZE;
        }
        differences[count++] = Tg28EspPowerOnDifference{
            .address = address,
            .expected = static_cast<uint8_t>(expected & mask),
            .actual = static_cast<uint8_t>(actual & mask),
            .programmed = (changed & ~programmed) == 0U,
        };
    }
    return ESP_OK;
}

esp_err_t Tg28Esp::RestorePowerOn(uint32_t domains) {
    if ((domains & kSystemConvertersDomain) != 0U) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    // The domains that hold protections need the opt-in; the output switches do not.
    if ((domains & ~kOutputsDomain) != 0U) {
        const esp_err_t allowed = RequireProtectionOptIn();
        if (allowed != ESP_OK) {
            return allowed;
        }
    }
    namespace defaults = tg28_esp_defaults;
    for (size_t first = 0U; first < std::size(defaults::kRegisters);) {
        const uint8_t address = defaults::kRegisters[first].address;
        size_t last = first;
        uint8_t value = 0U;
        uint8_t mask = 0U;
        while (last < std::size(defaults::kRegisters) && defaults::kRegisters[last].address == address) {
            const defaults::Register& row = defaults::kRegisters[last];
            // Only the rows of the selected domains: a register can hold bits of a
            // domain that was not asked for, and those bits stay as they are.
            if ((row.domain & domains) != 0U) {
                value = static_cast<uint8_t>(value | (row.value & row.mask));
                mask = static_cast<uint8_t>(mask | row.mask);
            }
            ++last;
        }
        first = last;
        if (mask == 0U) {
            continue;
        }
        const esp_err_t status = UpdateRegister(address, mask, value);
        if (status != ESP_OK) {
            // The registers before this one are already at their power-on values.
            return status;
        }
    }
    return ESP_OK;
}

}  // namespace micropixel::platform::drivers
