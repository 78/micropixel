// SPDX-License-Identifier: Apache-2.0
//
// TG28-ESP driver regression against TG28-ESP datasheet V1.0: decoded fields
// and encoded settings are checked on the register codes the datasheet lists,
// reserved codes are rejected instead of decoded, and the read-modify-write and
// write-1-to-clear rules hold.
#include <array>
#include <cstdio>
#include <cstdlib>

#include "esp_err.h"
#include "fake_i2c_bus.hpp"
#include "platform/drivers/power/tg28_esp.hpp"

namespace {

using micropixel::platform::drivers::Tg28Esp;
using micropixel::platform::drivers::Tg28EspAdcChannel;
using micropixel::platform::drivers::Tg28EspBatteryDirection;
using micropixel::platform::drivers::Tg28EspCharger;
using micropixel::platform::drivers::Tg28EspChargeState;
using micropixel::platform::drivers::Tg28EspRail;
using micropixel::platform::drivers::Tg28EspStatus;
using micropixel::platform::drivers::Tg28EspWatchdogAction;
using micropixel::test::FakeClearBus;
using micropixel::test::FakeDevice;
using micropixel::test::FakeRegister8;
using micropixel::test::FakeSetRegister8;

constexpr uint16_t kAddress = micropixel::platform::drivers::tg28_esp_defaults::kI2cAddress;
void* const kBus = reinterpret_cast<void*>(1);

// Register addresses from the datasheet's register list.
constexpr uint8_t kRegStatus = 0x00U;
constexpr uint8_t kRegChipId = 0x03U;
constexpr uint8_t kRegInputVoltageLimit = 0x15U;
constexpr uint8_t kRegInputCurrentLimit = 0x16U;
constexpr uint8_t kRegModuleControl = 0x18U;
constexpr uint8_t kRegChargeProfile = 0x61U;
constexpr uint8_t kRegChargeCurrent = 0x62U;
constexpr uint8_t kRegChargeProtection = 0x67U;
constexpr uint8_t kRegGaugeReset = 0x17U;
constexpr uint8_t kRegStateOfChargeLevels = 0x1aU;
constexpr uint8_t kRegAdcEnable = 0x30U;
constexpr uint8_t kRegAdcVbat = 0x34U;
constexpr uint8_t kRegGaugeControl = 0xa2U;
constexpr uint8_t kRegBatteryPercent = 0xa4U;
constexpr uint8_t kRegDcdc1Voltage = 0x82U;
constexpr uint8_t kRegDcdc2Voltage = 0x83U;
constexpr uint8_t kRegDcdcPwm = 0x81U;
constexpr uint8_t kRegOutputEnable = 0x90U;
constexpr uint8_t kRegAldo1Voltage = 0x92U;
constexpr uint8_t kRegCpusldoVoltage = 0x98U;
constexpr uint8_t kRegDataBuffer = 0x04U;
constexpr uint8_t kRegPowerControl = 0x10U;
constexpr uint8_t kRegWatchdogControl = 0x19U;
constexpr uint8_t kRegGpio1 = 0x1bU;
constexpr uint8_t kRegSleep = 0x26U;
constexpr uint8_t kRegPowerKey = 0x27U;
constexpr uint8_t kRegInterruptStatus = 0x48U;
constexpr uint8_t kRegInterruptEnable = 0x40U;
constexpr uint8_t kRegBatfetControl = 0x12U;
constexpr uint8_t kRegDieControl = 0x13U;
constexpr uint8_t kRegMinimumSystemVoltage = 0x14U;
constexpr uint8_t kRegPowerOffEnable = 0x22U;
constexpr uint8_t kRegDcdcFaultControl = 0x23U;
constexpr uint8_t kRegPowerOffVoltage = 0x24U;
constexpr uint8_t kRegPwrok = 0x25U;
constexpr uint8_t kRegFastPowerOn = 0x28U;
constexpr uint8_t kRegTsThresholds = 0x52U;
constexpr uint8_t kRegThermalRegulation = 0x65U;
constexpr uint8_t kRegButtonBatteryVoltage = 0x6aU;
constexpr uint8_t kRegDcdcControl = 0x80U;
constexpr uint8_t kRegBatteryModel = 0xa1U;
constexpr uint8_t kRegChgled = 0x69U;
constexpr uint8_t kRegTsControl = 0x50U;
constexpr uint8_t kRegJeita = 0x58U;

void Check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

// Attaches `pmu` to the bus of the current test.
void Attach(Tg28Esp& pmu) { Check(pmu.Attach(kBus) == ESP_OK, "attach the PMU"); }

// Attaches with protection changes allowed, for the cases that exercise them.
void AttachAllowingProtection(Tg28Esp& pmu) {
    Tg28Esp::Config config{};
    config.allow_protection_changes = true;
    Check(pmu.Attach(kBus, config) == ESP_OK, "attach the PMU allowing protection changes");
}

void WriteCountIs(std::size_t expected, const char* message) {
    Check(FakeDevice(kAddress).writes.size() == expected, message);
}

void UnattachedDriverOwnsNoDevice() {
    FakeClearBus();
    Tg28Esp pmu;
    uint8_t value = 0U;
    Check(pmu.Attach(nullptr) == ESP_ERR_INVALID_ARG, "attaching without a bus is rejected");
    Check(pmu.ReadRegister(kRegStatus, value) == ESP_ERR_INVALID_STATE, "an unattached driver owns no device");
    Attach(pmu);
    Check(pmu.Attach(kBus) == ESP_ERR_INVALID_ARG, "a second attach is rejected");
}

void ChipIdIsReadFromRegister03() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegChipId, 0x4aU);
    Tg28Esp pmu;
    Attach(pmu);
    uint8_t id = 0U;
    Check(pmu.ReadChipId(id) == ESP_OK, "read the chip id");
    Check(id == 0x4aU, "the chip id register holds 0x4A");
}

void StatusDecodesTheDatasheetBits() {
    FakeClearBus();
    // VBUS good, battery present, thermal regulation, current limit.
    FakeSetRegister8(kAddress, kRegStatus, 0x2bU);
    // Direction 10, system on, VINDPM, phase 011.
    FakeSetRegister8(kAddress, kRegStatus + 1U, 0x5bU);
    Tg28Esp pmu;
    Attach(pmu);
    Tg28EspStatus status{};
    Check(pmu.ReadStatus(status) == ESP_OK, "read the status");
    Check(status.vbus_good && status.battery_present && status.thermal_regulation && status.input_current_limit,
          "status1 bits 5, 3, 1 and 0 decode");
    Check(!status.batfet_open && !status.battery_active, "status1 bits 4 and 2 decode");
    Check(status.direction == Tg28EspBatteryDirection::kDischarging, "direction 10 is discharging");
    Check(status.system_on && status.input_voltage_limit, "status2 bits 4 and 3 decode");
    Check(status.charge_state == Tg28EspChargeState::kConstantVoltage, "phase 011 is constant voltage");
}

void ReservedChargePhasesStayUnknown() {
    for (const uint8_t phase : {0x06U, 0x07U}) {
        FakeClearBus();
        FakeSetRegister8(kAddress, kRegStatus + 1U, phase);
        Tg28Esp pmu;
        Attach(pmu);
        Tg28EspStatus status{};
        Check(pmu.ReadStatus(status) == ESP_OK, "read a reserved phase");
        Check(status.charge_state == Tg28EspChargeState::kUnknown, "a reserved phase has no meaning");
    }
}

void ChargeCurrentDecodesInItsTwoSteps() {
    FakeClearBus();
    Tg28Esp pmu;
    Attach(pmu);
    uint16_t milliamps = 0U;
    const std::array<uint16_t, 5U> kExpected{0U, 25U, 200U, 300U, 1500U};
    const std::array<uint8_t, 5U> kCodes{0U, 1U, 8U, 9U, 21U};
    for (size_t index = 0U; index < kExpected.size(); ++index) {
        FakeSetRegister8(kAddress, kRegChargeCurrent, kCodes[index]);
        Check(pmu.ReadChargeCurrent(milliamps) == ESP_OK, "read the charge current");
        Check(milliamps == kExpected[index], "charge current decodes in its two steps");
    }
    FakeSetRegister8(kAddress, kRegChargeCurrent, 22U);
    Check(pmu.ReadChargeCurrent(milliamps) == ESP_ERR_INVALID_RESPONSE, "a reserved current code is rejected");
}

void ChargeCurrentWritesOnlyItsFieldAndOnlyOnChange() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegChargeCurrent, 0xe2U);
    Tg28Esp pmu;
    Attach(pmu);
    Check(pmu.SetChargeCurrent(200U) == ESP_OK, "set 200 mA");
    Check(FakeRegister8(kAddress, kRegChargeCurrent) == 0xe8U, "200 mA is code 8 and the other bits stay");
    WriteCountIs(1U, "one write for one change");
    Check(pmu.SetChargeCurrent(200U) == ESP_OK, "set 200 mA again");
    WriteCountIs(1U, "an unchanged setting costs no write");
    Check(pmu.SetChargeCurrent(225U) == ESP_ERR_INVALID_ARG, "225 mA is not a step");
    Check(pmu.SetChargeCurrent(250U) == ESP_ERR_INVALID_ARG, "250 mA is not a step");
    Check(pmu.SetChargeCurrent(1600U) == ESP_ERR_INVALID_ARG, "1600 mA is out of range");
    Check(pmu.SetChargeCurrent(300U) == ESP_OK, "set 300 mA");
    Check(FakeRegister8(kAddress, kRegChargeCurrent) == 0xe9U, "300 mA is code 9");
    Check(pmu.SetChargeCurrent(1500U) == ESP_OK, "set 1500 mA");
    Check(FakeRegister8(kAddress, kRegChargeCurrent) == 0xf5U, "1500 mA is code 21, the highest defined code");
    WriteCountIs(3U, "only the accepted settings were written");
}

void SafetyTimerRoundTripsAllChargeDurations() {
    FakeClearBus();
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    FakeSetRegister8(kAddress, kRegChargeProtection, 0x08U);
    for (const uint16_t hours : {8U, 20U, 5U, 12U}) {
        Check(pmu.SetSafetyTimer({.precharge_min = 50U, .charge_hr = hours, .charge_enabled = true}) == ESP_OK,
              "set the charge timer");
        micropixel::platform::drivers::Tg28EspSafetyTimer readback{};
        Check(pmu.ReadSafetyTimer(readback) == ESP_OK, "read the charge timer");
        Check(readback.charge_hr == hours && readback.charge_enabled, "charge timer duration round trips");
        Check((FakeRegister8(kAddress, kRegChargeProtection) & 0x08U) != 0U, "REG67 bit 3 is preserved");
    }
}

void ChargerSettingsDecodeFromTheDatasheetDefaults() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegInputVoltageLimit, 0x06U);
    FakeSetRegister8(kAddress, kRegInputCurrentLimit, 0x04U);
    FakeSetRegister8(kAddress, kRegModuleControl, 0x0aU);
    FakeSetRegister8(kAddress, kRegTsControl, 0x10U);
    FakeSetRegister8(kAddress, kRegJeita, 0x01U);
    FakeSetRegister8(kAddress, kRegChargeProfile + 0U, 0x05U);
    FakeSetRegister8(kAddress, kRegChargeProfile + 1U, 0x09U);
    FakeSetRegister8(kAddress, kRegChargeProfile + 2U, 0x15U);
    FakeSetRegister8(kAddress, kRegChargeProfile + 3U, 0x03U);
    FakeSetRegister8(kAddress, kRegChargeProtection + 0U, 0xd4U);
    FakeSetRegister8(kAddress, kRegChargeProtection + 1U, 0x01U);
    Tg28Esp pmu;
    Attach(pmu);
    Tg28EspCharger charger{};
    Check(pmu.ReadCharger(charger) == ESP_OK, "read the charger");
    Check(charger.input_limit_mv == 4360U, "VINDPM code 6 is 4.36 V");
    Check(charger.input_limit_ma == 1500U, "input limit code 4 is 1500 mA");
    Check(charger.precharge_ma == 125U, "precharge code 5 is 125 mA");
    Check(charger.current_ma == 300U, "charge current code 9 is 300 mA");
    Check(charger.termination_ma == 125U && charger.termination_enabled, "termination is 125 mA and enabled");
    Check(charger.voltage_mv == 4200U, "charge voltage code 3 is 4.2 V");
    Check(charger.enabled, "cell charging is enabled");
    Check(charger.detection_enabled, "battery detection is enabled");
    Check(!charger.ts_protection_selected, "TS is the fixed input");
    Check(charger.jeita_enabled, "JEITA is enabled");
    Check(charger.precharge_timer_enabled && charger.charge_timer_enabled, "both safety timers are enabled");
}

void ReservedChargerCodesAreRejected() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegInputVoltageLimit, 0x06U);
    FakeSetRegister8(kAddress, kRegInputCurrentLimit, 0x06U);
    Tg28Esp pmu;
    Attach(pmu);
    Tg28EspCharger charger{};
    Check(pmu.ReadCharger(charger) == ESP_ERR_INVALID_RESPONSE, "a reserved input limit code is rejected");
    FakeSetRegister8(kAddress, kRegInputCurrentLimit, 0x04U);
    FakeSetRegister8(kAddress, kRegChargeProfile + 3U, 0x00U);
    Check(pmu.ReadCharger(charger) == ESP_ERR_INVALID_RESPONSE, "the reserved charge voltage code is rejected");
}

void FuelGaugeReportsOnlyWhatTheModuleMeasured() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegModuleControl, 0x0aU);
    FakeSetRegister8(kAddress, kRegBatteryPercent, 57U);
    Tg28Esp pmu;
    Attach(pmu);
    uint8_t percent = 0U;
    Check(pmu.ReadStateOfCharge(percent) == ESP_OK, "read the state of charge");
    Check(percent == 57U, "the state of charge is the battery percentage register");
    FakeSetRegister8(kAddress, kRegBatteryPercent, 101U);
    Check(pmu.ReadStateOfCharge(percent) == ESP_ERR_INVALID_RESPONSE, "a percentage above 100 is not a reading");
    FakeSetRegister8(kAddress, kRegModuleControl, 0x02U);
    Check(pmu.ReadStateOfCharge(percent) == ESP_ERR_INVALID_STATE, "a disabled gauge module has no reading");
    WriteCountIs(0U, "reading the gauge writes nothing");
}

void GaugeConfigAndLevelsUseTheirOwnFields() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegModuleControl, 0x0aU);
    FakeSetRegister8(kAddress, kRegGaugeControl, 0x11U);
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    micropixel::platform::drivers::Tg28EspGaugeConfig config{};
    Check(pmu.ReadGaugeConfig(config) == ESP_OK, "read the gauge config");
    Check(config.enabled, "REG18 bit 3 enables the gauge");
    Check(config.sram_selected && config.parameter_access_enabled, "REG A2 bits 4 and 0 decode");
    FakeSetRegister8(kAddress, kRegStateOfChargeLevels, 0xa1U);
    uint8_t level1 = 0U;
    uint8_t level2 = 0U;
    Check(pmu.ReadStateOfChargeThresholds(level1, level2) == ESP_OK, "read the warning levels");
    Check(level1 == 1U, "warning level 1 is 1 percent at power-on");
    Check(level2 == 15U, "warning level 2 is 15 percent at power-on");
    Check(pmu.SetStateOfChargeThresholds(10U, 20U) == ESP_OK, "set the warning levels");
    Check(FakeRegister8(kAddress, kRegStateOfChargeLevels) == 0xfaU, "level 2 is stored as 20 minus 5, above level 1");
    Check(pmu.SetStateOfChargeThresholds(16U, 20U) == ESP_ERR_INVALID_ARG, "level 1 stops at 15 percent");
    Check(pmu.SetStateOfChargeThresholds(10U, 21U) == ESP_ERR_INVALID_ARG, "level 2 stops at 20 percent");
    Check(pmu.SetFuelGaugeEnabled(false) == ESP_OK, "disable the gauge module");
    Check(FakeRegister8(kAddress, kRegModuleControl) == 0x02U, "only the gauge bit of REG18 changes");
    FakeSetRegister8(kAddress, kRegGaugeReset, 0x00U);
    Check(pmu.ResetFuelGauge() == ESP_OK, "reset the gauge");
    Check(FakeRegister8(kAddress, kRegGaugeReset) == 0x08U,
          "the reset sets bit 3 only, never bit 2, which would also reset the registers");
}

void AdcReadsOnlyEnabledChannels() {
    FakeClearBus();
    // The power-on mask: VBAT and TS.
    FakeSetRegister8(kAddress, kRegAdcEnable, 0x03U);
    // 3.715 V: 0x0E83 in 14 bits.
    FakeSetRegister8(kAddress, kRegAdcVbat, 0x0eU);
    FakeSetRegister8(kAddress, kRegAdcVbat + 1U, 0x83U);
    Tg28Esp pmu;
    Attach(pmu);
    uint32_t microvolts = 0U;
    Check(pmu.ReadAdcMicrovolts(Tg28EspAdcChannel::kVbat, microvolts) == ESP_OK, "read VBAT");
    Check(microvolts == 3715000U, "VBAT codes are millivolts");
    Check(pmu.ReadAdcMicrovolts(Tg28EspAdcChannel::kVbus, microvolts) == ESP_ERR_INVALID_STATE,
          "a disabled channel would answer a stale code");
    uint16_t code = 0U;
    Check(pmu.ReadAdcCode(Tg28EspAdcChannel::kGp, code) == ESP_ERR_NOT_SUPPORTED,
          "the general purpose channel has no data register");
    Check(pmu.SetAdcEnabled(Tg28EspAdcChannel::kVbus, true) == ESP_OK, "enable VBUS");
    Check(FakeRegister8(kAddress, kRegAdcEnable) == 0x07U, "enabling VBUS adds its bit");
    Check(pmu.SetAdcEnabled(Tg28EspAdcChannel::kTs, false) == ESP_OK, "disable TS");
    Check(FakeRegister8(kAddress, kRegAdcEnable) == 0x05U, "disabling TS clears its bit");
}

void AdcChannelsReadTheirOwnRegisters() {
    // The datasheet names the data registers VBAT, TS, VBUS, VSYS, DIE in that order.
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegAdcEnable, 0x1fU);
    // One distinct 14-bit code per channel, each stored high byte first.
    const std::array<uint16_t, 5U> kCodes{0x0123U, 0x1a2bU, 0x0c0dU, 0x0e0fU, 0x0102U};
    Tg28Esp pmu;
    Attach(pmu);
    const std::array<Tg28EspAdcChannel, 5U> kChannels{Tg28EspAdcChannel::kVbat, Tg28EspAdcChannel::kTs,
                                                      Tg28EspAdcChannel::kVbus, Tg28EspAdcChannel::kVsys,
                                                      Tg28EspAdcChannel::kDie};
    for (size_t index = 0U; index < kChannels.size(); ++index) {
        FakeSetRegister8(kAddress, static_cast<uint8_t>(kRegAdcVbat + 2U * index),
                         static_cast<uint8_t>(kCodes[index] >> 8U));
        FakeSetRegister8(kAddress, static_cast<uint8_t>(kRegAdcVbat + 2U * index + 1U),
                         static_cast<uint8_t>(kCodes[index] & 0xffU));
    }
    uint16_t code = 0U;
    for (size_t index = 0U; index < kChannels.size(); ++index) {
        Check(pmu.ReadAdcCode(kChannels[index], code) == ESP_OK, "read an ADC channel");
        Check(code == kCodes[index], "each ADC channel reads its own data register");
    }
}

void DieTemperatureFollowsTheVendorConversion() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegAdcEnable, 0x10U);
    // 7274 is the code of 22 degrees.
    FakeSetRegister8(kAddress, kRegAdcVbat + 8U, 0x1cU);
    FakeSetRegister8(kAddress, kRegAdcVbat + 9U, 0x6aU);
    Tg28Esp pmu;
    Attach(pmu);
    int32_t millicelsius = 0;
    Check(pmu.ReadDieTemperature(millicelsius) == ESP_OK, "read the die temperature");
    Check(millicelsius == 22000, "code 7274 is 22 degrees");
    FakeSetRegister8(kAddress, kRegAdcVbat + 8U, 0x1cU);
    FakeSetRegister8(kAddress, kRegAdcVbat + 9U, 0x42U);
    Check(pmu.ReadDieTemperature(millicelsius) == ESP_OK, "read a warmer die");
    Check(millicelsius == 24000, "40 codes lower is 2 degrees warmer");
}

void TsOverflowIsNotAVoltage() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegAdcEnable, 0x02U);
    // One code above the full scale of the TS channel, in REG36 and REG37.
    FakeSetRegister8(kAddress, kRegAdcVbat + 2U, 0x20U);
    FakeSetRegister8(kAddress, kRegAdcVbat + 3U, 0x01U);
    Tg28Esp pmu;
    Attach(pmu);
    uint32_t microvolts = 0U;
    Check(pmu.ReadAdcMicrovolts(Tg28EspAdcChannel::kTs, microvolts) == ESP_ERR_INVALID_RESPONSE,
          "a TS code above 0x2000 is an overflow");
    FakeSetRegister8(kAddress, kRegAdcVbat + 2U, 0x0fU);
    FakeSetRegister8(kAddress, kRegAdcVbat + 3U, 0xd0U);
    Check(pmu.ReadAdcMicrovolts(Tg28EspAdcChannel::kTs, microvolts) == ESP_OK, "read TS in range");
    Check(microvolts == 2024000U, "code 4048 is 2.024 V at half a millivolt per code");
}

void RailsDecodeInTheirOwnSteps() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegDcdc1Voltage, 19U);
    FakeSetRegister8(kAddress, kRegDcdc2Voltage, 71U);
    FakeSetRegister8(kAddress, kRegDcdc2Voltage + 1U, 87U);
    FakeSetRegister8(kAddress, kRegDcdc2Voltage + 2U, 102U);
    FakeSetRegister8(kAddress, kRegAldo1Voltage, 28U);
    FakeSetRegister8(kAddress, kRegCpusldoVoltage, 18U);
    Tg28Esp pmu;
    Attach(pmu);
    uint16_t millivolts = 0U;
    Check(pmu.ReadRailMillivolts(Tg28EspRail::kDcdc1, millivolts) == ESP_OK, "read DCDC1");
    Check(millivolts == 3400U, "DCDC1 code 19 is 3.4 V, its highest step");
    Check(pmu.ReadRailMillivolts(Tg28EspRail::kDcdc2, millivolts) == ESP_OK, "read DCDC2");
    Check(millivolts == 1220U, "DCDC2 code 71 is the first 20 mV step");
    Check(pmu.ReadRailMillivolts(Tg28EspRail::kDcdc3, millivolts) == ESP_OK, "read DCDC3");
    Check(millivolts == 1540U, "DCDC3 code 87 is 1.54 V, its highest step");
    Check(pmu.ReadRailMillivolts(Tg28EspRail::kDcdc4, millivolts) == ESP_OK, "read DCDC4");
    Check(millivolts == 1840U, "DCDC4 code 102 is 1.84 V, its highest step");
    Check(pmu.ReadRailMillivolts(Tg28EspRail::kAldo1, millivolts) == ESP_OK, "read ALDO1");
    Check(millivolts == 3300U, "ALDO1 code 28 is 3.3 V");
    Check(pmu.ReadRailMillivolts(Tg28EspRail::kCpusldo, millivolts) == ESP_OK, "read CPUSLDO");
    Check(millivolts == 1400U, "CPUSLDO code 18 is 1.40 V");
    WriteCountIs(0U, "reading a rail writes nothing");
}

void FineDcdcChangesStepAt1200Millivolts() {
    FakeClearBus();
    Tg28Esp pmu;
    Attach(pmu);
    uint16_t millivolts = 0U;
    for (const uint16_t setpoint : {1190U, 1200U, 1220U, 1540U}) {
        Check(pmu.SetRailMillivolts(Tg28EspRail::kDcdc2, setpoint) == ESP_OK, "set a DCDC2 step");
        Check(pmu.ReadRailMillivolts(Tg28EspRail::kDcdc2, millivolts) == ESP_OK, "read DCDC2 back");
        Check(millivolts == setpoint, "DCDC2 answers the setpoint it was given");
    }
    Check(FakeRegister8(kAddress, kRegDcdc2Voltage) == 87U, "1540 mV is DCDC2 code 87");
    // 1201 mV and 1210 mV fall in the gap between the two steps.
    Check(pmu.SetRailMillivolts(Tg28EspRail::kDcdc2, 1210U) == ESP_ERR_INVALID_ARG, "1210 mV is not a DCDC2 step");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kDcdc2, 1560U) == ESP_ERR_INVALID_ARG, "1560 mV is above DCDC2");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kDcdc2, 6320U) == ESP_ERR_INVALID_ARG, "DCDC2 code must not wrap");
    WriteCountIs(4U, "only the four accepted steps were written");
}

void EveryRailStopsAtItsOwnLimits() {
    FakeClearBus();
    Tg28Esp pmu;
    Attach(pmu);
    Check(pmu.SetRailMillivolts(Tg28EspRail::kDcdc4, 1840U) == ESP_OK, "set DCDC4 to its highest step");
    Check(FakeRegister8(kAddress, kRegDcdc2Voltage + 2U) == 102U, "1.84 V is DCDC4 code 102");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kDcdc4, 1860U) == ESP_ERR_INVALID_ARG, "1860 mV is above DCDC4");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kDcdc1, 3400U) == ESP_OK, "set DCDC1 to its highest step");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kDcdc1, 1400U) == ESP_ERR_INVALID_ARG, "DCDC1 does not go below 1.5 V");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kAldo2, 3300U) == ESP_OK, "set ALDO2");
    Check(FakeRegister8(kAddress, kRegAldo1Voltage + 1U) == 28U, "3.3 V is LDO code 28");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kAldo2, 3550U) == ESP_ERR_INVALID_ARG, "an LDO stops at 3.5 V");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kAldo2, 3150U) == ESP_ERR_INVALID_ARG, "an LDO steps in 100 mV");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kCpusldo, 1400U) == ESP_OK, "set CPUSLDO");
    Check(FakeRegister8(kAddress, kRegCpusldoVoltage) == 18U, "1.4 V is CPUSLDO code 18");
    // The datasheet gives code 19 two readings; this driver never writes it.
    Check(pmu.SetRailMillivolts(Tg28EspRail::kCpusldo, 1450U) == ESP_ERR_INVALID_ARG,
          "the CPUSLDO setpoint stops at the 1.4 V the datasheet lists");
}

void ReservedRailCodesAreRejected() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegAldo1Voltage, 31U);
    FakeSetRegister8(kAddress, kRegDcdc1Voltage, 20U);
    Tg28Esp pmu;
    Attach(pmu);
    uint16_t millivolts = 0U;
    Check(pmu.ReadRailMillivolts(Tg28EspRail::kAldo1, millivolts) == ESP_ERR_INVALID_RESPONSE,
          "LDO code 31 is reserved");
    Check(pmu.ReadRailMillivolts(Tg28EspRail::kDcdc1, millivolts) == ESP_ERR_INVALID_RESPONSE,
          "DCDC1 code 20 is reserved");
}

void SwitchesFollowTheirUpstreamConverter() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegDcdc1Voltage, 18U);
    FakeSetRegister8(kAddress, kRegOutputEnable, 0x81U);
    Tg28Esp pmu;
    Attach(pmu);
    bool enabled = false;
    uint16_t millivolts = 0U;
    Check(pmu.ReadRailEnabled(Tg28EspRail::kDc1sw, enabled) == ESP_OK, "read the DC1SW enable");
    Check(enabled, "DC1SW is REG90 bit 7");
    Check(pmu.ReadRailEnabled(Tg28EspRail::kAldo1, enabled) == ESP_OK, "read the ALDO1 enable");
    Check(enabled, "ALDO1 is REG90 bit 0");
    Check(pmu.ReadRailEnabled(Tg28EspRail::kAldo2, enabled) == ESP_OK, "read the ALDO2 enable");
    Check(!enabled, "ALDO2 is off");
    Check(pmu.ReadRailMillivolts(Tg28EspRail::kDc1sw, millivolts) == ESP_OK, "read the DC1SW voltage");
    Check(millivolts == 3300U, "DC1SW answers the setpoint of DCDC1");
    Check(pmu.SetRailMillivolts(Tg28EspRail::kDc1sw, 3300U) == ESP_ERR_NOT_SUPPORTED, "a switch has no setpoint");
    Check(pmu.SetRailEnabled(Tg28EspRail::kDc1sw, false) == ESP_OK, "switch DC1SW off");
    Check(FakeRegister8(kAddress, kRegOutputEnable) == 0x01U, "only bit 7 of REG90 changes");
    Check(pmu.SetRailEnabled(Tg28EspRail::kDc4sw, true) == ESP_OK, "switch DC4SW on");
    Check(FakeRegister8(kAddress, kRegOutputEnable + 1U) == 0x01U, "DC4SW is REG91 bit 0");
    // The whole register at once, as a board reads it to find out what is on.
    uint8_t enables = 0U;
    Check(pmu.ReadOutputEnables(enables) == ESP_OK, "read the output enables");
    Check(enables == 0x01U, "REG90 holds ALDO1 on and nothing else; DC4SW is not in it");
}

void DcdcForcePwmUsesOneBitPerConverter() {
    FakeClearBus();
    Tg28Esp pmu;
    Attach(pmu);
    bool forced = false;
    Check(pmu.SetDcdcForcedPwm(Tg28EspRail::kDcdc1, true) == ESP_OK, "force DCDC1 to PWM");
    Check(FakeRegister8(kAddress, kRegDcdcPwm) == 0x04U, "DCDC1 is REG81 bit 2");
    Check(pmu.SetDcdcForcedPwm(Tg28EspRail::kDcdc4, true) == ESP_OK, "force DCDC4 to PWM");
    Check(FakeRegister8(kAddress, kRegDcdcPwm) == 0x24U, "DCDC4 is REG81 bit 5 and DCDC1 keeps bit 2");
    Check(pmu.ReadDcdcForcedPwm(Tg28EspRail::kDcdc2, forced) == ESP_OK, "read DCDC2");
    Check(!forced, "DCDC2 still switches by load");
    Check(pmu.ReadDcdcForcedPwm(Tg28EspRail::kDcdc4, forced) == ESP_OK, "read DCDC4");
    Check(forced, "DCDC4 is forced to PWM");
    Check(pmu.SetDcdcForcedPwm(Tg28EspRail::kDcdc1, false) == ESP_OK, "let DCDC1 switch by load again");
    Check(FakeRegister8(kAddress, kRegDcdcPwm) == 0x20U, "clearing DCDC1 leaves DCDC4 alone");
    Check(pmu.SetDcdcForcedPwm(Tg28EspRail::kAldo1, true) == ESP_ERR_INVALID_ARG, "only a DCDC can be forced");
    // 255 is past the last rail of the enumeration.
    const Tg28EspRail kUnknownRail = static_cast<Tg28EspRail>(0xffU);
    Check(pmu.ReadRailEnabled(kUnknownRail, forced) == ESP_ERR_INVALID_ARG, "an unknown rail has no enable");
    uint16_t millivolts = 0U;
    Check(pmu.ReadRailMillivolts(kUnknownRail, millivolts) == ESP_ERR_INVALID_ARG, "an unknown rail has no voltage");
    Check(pmu.SetRailEnabled(kUnknownRail, true) == ESP_ERR_INVALID_ARG, "an unknown rail cannot be enabled");
    Check(pmu.SetRailMillivolts(kUnknownRail, 3300U) == ESP_ERR_INVALID_ARG, "an unknown rail has no setpoint");
}

void InterruptsPackThreeBanksIntoOneWord() {
    FakeClearBus();
    // A level 1 warning, a short press of PWRON and charge done.
    FakeSetRegister8(kAddress, kRegInterruptStatus, 0x40U);
    FakeSetRegister8(kAddress, kRegInterruptStatus + 1U, 0x08U);
    FakeSetRegister8(kAddress, kRegInterruptStatus + 2U, 0x10U);
    Tg28Esp pmu;
    Attach(pmu);
    uint32_t flags = 0U;
    Check(pmu.ReadInterrupts(flags) == ESP_OK, "read the interrupt status");
    Check(flags == 0x100840U, "bank 0 is the low byte and bank 2 the third");
    Check((flags & micropixel::platform::drivers::Tg28EspInterrupt::kStateOfChargeLevel1) != 0U,
          "bank 0 bit 6 is the level 1 warning");
    Check((flags & micropixel::platform::drivers::Tg28EspInterrupt::kPowerOnShort) != 0U,
          "bank 1 bit 3 is a short press of PWRON");
    Check((flags & micropixel::platform::drivers::Tg28EspInterrupt::kChargeDone) != 0U, "bank 2 bit 4 is charge done");
    Check((flags & micropixel::platform::drivers::Tg28EspInterrupt::kVbusInsert) == 0U, "VBUS was not inserted");
    Check(pmu.ClearInterrupts(micropixel::platform::drivers::Tg28EspInterrupt::kPowerOnShort) == ESP_OK,
          "acknowledge the short press");
    Check(FakeDevice(kAddress).writes.size() == 1U, "one acknowledge is one write");
    // The fake bus keeps the register address apart from the data bytes.
    const micropixel::test::FakeI2cWrite& acknowledge = FakeDevice(kAddress).writes[0];
    Check(acknowledge.address == kRegInterruptStatus, "the acknowledge goes to the status banks");
    Check(acknowledge.data.size() == 3U, "the acknowledge carries all three banks");
    Check(acknowledge.data[0] == 0x00U && acknowledge.data[1] == 0x08U && acknowledge.data[2] == 0x00U,
          "only the short press is acknowledged");
    Check(pmu.ClearInterrupts(0x200000U) == ESP_ERR_INVALID_ARG, "the reserved status bit cannot be written");
    WriteCountIs(1U, "a rejected acknowledge writes nothing");
    FakeSetRegister8(kAddress, kRegInterruptEnable, 0xffU);
    FakeSetRegister8(kAddress, kRegInterruptEnable + 1U, 0xfcU);
    FakeSetRegister8(kAddress, kRegInterruptEnable + 2U, 0x5fU);
    uint32_t enables = 0U;
    Check(pmu.ReadInterruptEnables(enables) == ESP_OK, "read the interrupt enables");
    Check(enables == 0x5ffcffU, "the power-on enables leave out the PWRON edges and the watchdog");
}

void PowerKeyTimingRoundTripsInItsSteps() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegPowerKey, 0x15U);
    Tg28Esp pmu;
    Attach(pmu);
    micropixel::platform::drivers::Tg28EspPowerKeyTiming timing{};
    Check(pmu.ReadPowerKeyTiming(timing) == ESP_OK, "read the power key timing");
    Check(timing.on_ms == 512U && timing.irq_ms == 1500U && timing.off_ms == 6000U,
          "the power-on timing is 512 ms on, 1.5 s to interrupt, 6 s to power off");
    Check(pmu.SetPowerKeyTiming({.on_ms = 2000U, .irq_ms = 2500U, .off_ms = 10000U}) == ESP_OK,
          "set the longest timing");
    Check(FakeRegister8(kAddress, kRegPowerKey) == 0x3fU, "the longest timing is 0x3F");
    Check(pmu.SetPowerKeyTiming({.on_ms = 700U, .irq_ms = 1500U, .off_ms = 6000U}) == ESP_ERR_INVALID_ARG,
          "700 ms is not an on level");
    Check(pmu.SetPowerKeyTiming({.on_ms = 512U, .irq_ms = 1400U, .off_ms = 6000U}) == ESP_ERR_INVALID_ARG,
          "1.4 s is not an interrupt level");
}

void SleepWakesOnlyFromAnArmedSleep() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegSleep, 0x08U);
    Tg28Esp pmu;
    Attach(pmu);
    const micropixel::platform::drivers::Tg28EspSleepConfig kConfig{
        .irq_wakeup = true, .pull_pwrok_low = false, .restore_previous_voltage = true};
    bool sleep = true;
    bool wake = true;
    Check(pmu.ReadSleepControls(sleep, wake) == ESP_OK, "read the sleep controls");
    Check(!sleep && !wake, "the PMU is awake at power-on");
    Check(pmu.RequestWakeup(kConfig) == ESP_ERR_INVALID_STATE, "a PMU that is not asleep cannot be woken");
    Check(pmu.EnterSleep(kConfig) == ESP_OK, "put the PMU to sleep");
    Check(FakeRegister8(kAddress, kRegSleep) == 0x15U, "sleep sets bit 0 next to the configuration");
    Check(pmu.ReadSleepControls(sleep, wake) == ESP_OK, "read the sleep controls again");
    Check(sleep && !wake, "the PMU reports sleep armed");
    Check(pmu.RequestWakeup(kConfig) == ESP_OK, "wake the PMU");
    Check(FakeRegister8(kAddress, kRegSleep) == 0x17U, "waking keeps sleep asserted and sets bit 1");
    micropixel::platform::drivers::Tg28EspSleepConfig config{};
    Check(pmu.ReadSleepConfig(config) == ESP_OK, "read the sleep configuration");
    Check(config.irq_wakeup && config.restore_previous_voltage && !config.pull_pwrok_low,
          "the configuration bits decode");
}

void WatchdogConfiguresWithoutEnabling() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegModuleControl, 0x0aU);
    FakeSetRegister8(kAddress, kRegWatchdogControl, 0x06U);
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    micropixel::platform::drivers::Tg28EspWatchdog watchdog{};
    Check(pmu.ReadWatchdog(watchdog) == ESP_OK, "read the watchdog");
    Check(!watchdog.enabled && watchdog.seconds == 64U && watchdog.action == Tg28EspWatchdogAction::kIrq,
          "the power-on watchdog is off, 64 s and interrupts only");
    Check(pmu.ConfigureWatchdog(128U, Tg28EspWatchdogAction::kPowerCycleRails) == ESP_OK, "configure the watchdog");
    Check(FakeRegister8(kAddress, kRegWatchdogControl) == 0x37U, "128 s and power cycling is 0x37");
    Check(FakeRegister8(kAddress, kRegModuleControl) == 0x0aU, "configuring does not enable the watchdog");
    Check(pmu.ConfigureWatchdog(3U, Tg28EspWatchdogAction::kIrq) == ESP_ERR_INVALID_ARG, "3 s is not a power of two");
    Check(pmu.SetWatchdogEnabled(true) == ESP_OK, "enable the watchdog");
    Check(FakeRegister8(kAddress, kRegModuleControl) == 0x0bU, "the watchdog is REG18 bit 0");
    Check(pmu.FeedWatchdog() == ESP_OK, "feed the watchdog");
    Check(FakeDevice(kAddress).writes.back().data[0] == 0x3fU,
          "feeding sets the clear command beside the configuration");
}

void ChgledDecodesItsThreeFields() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegChgled, 0x35U);
    Tg28Esp pmu;
    Attach(pmu);
    micropixel::platform::drivers::Tg28EspChgled led{};
    Check(pmu.ReadChgled(led) == ESP_OK, "read the CHGLED setting");
    Check(led.enabled && led.mode == micropixel::platform::drivers::Tg28EspChgledMode::kManual &&
              led.output == micropixel::platform::drivers::Tg28EspChgledOutput::kLow,
          "enabled, register controlled and driven low");
    FakeSetRegister8(kAddress, kRegChgled, 0x06U);
    Check(pmu.ReadChgled(led) == ESP_ERR_INVALID_RESPONSE, "function 11 is reserved");
    Check(pmu.SetChgled({.enabled = true,
                         .mode = micropixel::platform::drivers::Tg28EspChgledMode::kTypeB,
                         .output = micropixel::platform::drivers::Tg28EspChgledOutput::kBlink1Hz}) == ESP_OK,
          "set the CHGLED");
    Check(FakeRegister8(kAddress, kRegChgled) == 0x13U, "type B and 1 Hz blink is 0x13");
    FakeSetRegister8(kAddress, kRegChgled, 0x80U);
    Check(pmu.SetChgled({.enabled = false,
                         .mode = micropixel::platform::drivers::Tg28EspChgledMode::kTypeA,
                         .output = micropixel::platform::drivers::Tg28EspChgledOutput::kHighImpedance}) == ESP_OK,
          "set the CHGLED off");
    Check(FakeRegister8(kAddress, kRegChgled) == 0x80U, "the read-only bit 7 is left alone");
}

void BufferAndGpio1ArePlainRegisters() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegDataBuffer, 0x11U);
    FakeSetRegister8(kAddress, kRegDataBuffer + 1U, 0x22U);
    FakeSetRegister8(kAddress, kRegDataBuffer + 2U, 0x33U);
    FakeSetRegister8(kAddress, kRegDataBuffer + 3U, 0x44U);
    Tg28Esp pmu;
    Attach(pmu);
    std::array<uint8_t, 4U> data{};
    Check(pmu.ReadDataBuffer(data) == ESP_OK, "read the data buffer");
    Check(data == std::array<uint8_t, 4U>{0x11U, 0x22U, 0x33U, 0x44U}, "the data buffer holds four bytes");
    Check(pmu.WriteDataBuffer({0xa1U, 0xa2U, 0xa3U, 0xa4U}) == ESP_OK, "write the data buffer");
    Check(FakeRegister8(kAddress, kRegDataBuffer + 2U) == 0xa3U, "the data buffer is written in one transfer");
    bool low = true;
    Check(pmu.ReadGpio1(low) == ESP_OK, "read GPIO1");
    Check(!low, "GPIO1 is high impedance at power-on");
    Check(pmu.SetGpio1(true) == ESP_OK, "drive GPIO1 low");
    Check(FakeRegister8(kAddress, kRegGpio1) == 0x04U, "low is REG1B bit 2");
    Check(pmu.SetGpio1(false) == ESP_OK, "release GPIO1");
    Check(FakeRegister8(kAddress, kRegGpio1) == 0x00U, "high impedance is REG1B bits 3:2 clear");
    FakeSetRegister8(kAddress, kRegGpio1, 0x08U);
    Check(pmu.ReadGpio1(low) == ESP_ERR_INVALID_RESPONSE, "10 is reserved for GPIO1");
}

void PowerCommandsNeverReplayEachOther() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegPowerControl, 0x22U);
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    Check(pmu.RequestPowerOff() == ESP_OK, "request a power-off");
    Check(FakeDevice(kAddress).writes.back().data[0] == 0x21U, "power-off sets bit 0 and clears the restart bit");
    FakeSetRegister8(kAddress, kRegPowerControl, 0x22U);
    Check(pmu.RequestRestart() == ESP_OK, "request a restart");
    Check(FakeDevice(kAddress).writes.back().data[0] == 0x22U, "restart sets bit 1 and clears the power-off bit");
}

// Every protected operation: refused, and the bus stays quiet, unless the driver was
// attached allowing protection changes.
void ProtectedOperationsNeedTheOptIn() {
    FakeClearBus();
    Tg28Esp pmu;
    Attach(pmu);
    struct Case final {
        const char* name;
        esp_err_t (*call)(Tg28Esp&);
    };
    const Case kCases[]{
        {"power-off", [](Tg28Esp& p) { return p.RequestPowerOff(); }},
        {"restart", [](Tg28Esp& p) { return p.RequestRestart(); }},
        {"gauge reset", [](Tg28Esp& p) { return p.ResetFuelGauge(); }},
        {"BATFET", [](Tg28Esp& p) { return p.SetBatfetAtPowerOff(false); }},
        {"safety timer", [](Tg28Esp& p) { return p.SetSafetyTimer({.precharge_min = 50U, .charge_hr = 12U}); }},
        {"watchdog that cycles the rails",
         [](Tg28Esp& p) { return p.ConfigureWatchdog(64U, Tg28EspWatchdogAction::kPowerCycleRails); }},
        {"die protection", [](Tg28Esp& p) { return p.SetDieProtection({.warning_celsius = 125U, .enabled = true}); }},
        {"power-off policy", [](Tg28Esp& p) { return p.SetPowerOffPolicy({}); }},
        {"DCDC fault enables", [](Tg28Esp& p) { return p.SetDcdcProtection({}); }},
        {"PWROK", [](Tg28Esp& p) { return p.SetPwrok({.delay_ms = 8U}); }},
        {"fast power-on", [](Tg28Esp& p) { return p.SetFastPowerOn({}); }},
    };
    for (const Case& item : kCases) {
        Check(item.call(pmu) == ESP_ERR_INVALID_STATE, item.name);
    }
    WriteCountIs(0U, "a refused protection change writes nothing");
    // A watchdog that only interrupts changes no protection.
    Check(pmu.ConfigureWatchdog(64U, Tg28EspWatchdogAction::kIrq) == ESP_OK,
          "an interrupt-only watchdog is not protected");
    Check(FakeRegister8(kAddress, kRegWatchdogControl) == 0x06U, "the watchdog is configured");
}

void PowerControlSettingsSitBesideTheCommands() {
    FakeClearBus();
    // Off-discharge, PWROK restart, the 16 s key shut-down, and a power-off command bit.
    FakeSetRegister8(kAddress, kRegPowerControl, 0x37U);
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    micropixel::platform::drivers::Tg28EspPowerControl control{};
    Check(pmu.ReadPowerControl(control) == ESP_OK, "read the power control");
    Check(control.off_discharge_enabled && control.pwrok_low_restarts && control.power_key_16s_shuts_down,
          "bits 5, 4 and 2 decode");
    Check(pmu.SetPowerControl(
              {.off_discharge_enabled = true, .pwrok_low_restarts = true, .power_key_16s_shuts_down = false}) == ESP_OK,
          "change the power control");
    Check(FakeRegister8(kAddress, kRegPowerControl) == 0x33U,
          "bit 2 clears and both command bits are left as they were");
    bool enabled = false;
    FakeSetRegister8(kAddress, kRegBatfetControl, 0x08U);
    Check(pmu.ReadBatfetAtPowerOff(enabled) == ESP_OK, "read the BATFET control");
    Check(enabled, "REG12 bit 3 keeps BATFET closed when powered off on battery");
    Check(pmu.SetBatfetAtPowerOff(false) == ESP_OK, "open BATFET when powered off");
    Check(FakeRegister8(kAddress, kRegBatfetControl) == 0x00U, "only bit 3 of REG12 changes");
}

void DieProtectionHasThreeLevels() {
    FakeClearBus();
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    for (const uint16_t celsius : {115U, 125U, 135U}) {
        Check(pmu.SetDieProtection({.warning_celsius = celsius, .enabled = true}) == ESP_OK,
              "set the die warning level");
        micropixel::platform::drivers::Tg28EspDieProtection protection{};
        Check(pmu.ReadDieProtection(protection) == ESP_OK, "read the die warning level");
        Check(protection.warning_celsius == celsius && protection.enabled, "the level reads back as set");
    }
    Check(FakeRegister8(kAddress, kRegDieControl) == 0x05U, "135 C and detection on is REG13 0x05");
    Check(pmu.SetDieProtection({.warning_celsius = 130U, .enabled = true}) == ESP_ERR_INVALID_ARG,
          "130 C is not a level");
    FakeSetRegister8(kAddress, kRegDieControl, 0x06U);
    micropixel::platform::drivers::Tg28EspDieProtection protection{};
    Check(pmu.ReadDieProtection(protection) == ESP_ERR_INVALID_RESPONSE, "level 11 is reserved");
}

void ThreeBitVoltagesShareOneLaw() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegMinimumSystemVoltage, 0x05U);
    FakeSetRegister8(kAddress, kRegPowerOffVoltage, 0x07U);
    Tg28Esp pmu;
    Attach(pmu);
    uint16_t millivolts = 0U;
    Check(pmu.ReadMinimumSystemVoltage(millivolts) == ESP_OK, "read the minimum system voltage");
    Check(millivolts == 3700U, "REG14 code 5 is 3.7 V, the power-on value");
    Check(pmu.ReadPowerOffVoltage(millivolts) == ESP_OK, "read the power-off voltage");
    Check(millivolts == 3300U, "REG24 code 7 is 3.3 V");
    Check(pmu.SetMinimumSystemVoltage(3900U) == ESP_OK, "set the minimum system voltage");
    Check(FakeRegister8(kAddress, kRegMinimumSystemVoltage) == 0x07U, "3.9 V is code 7");
    Check(pmu.SetMinimumSystemVoltage(3150U) == ESP_ERR_INVALID_ARG, "3.15 V is not a step");
    Check(pmu.SetMinimumSystemVoltage(4000U) == ESP_ERR_INVALID_ARG, "4.0 V is out of range");
    Check(pmu.SetPowerOffVoltage(3000U) == ESP_OK, "set the power-off voltage");
    Check(FakeRegister8(kAddress, kRegPowerOffVoltage) == 0x04U, "3.0 V is code 4");
    Check(pmu.SetPowerOffVoltage(2500U) == ESP_ERR_INVALID_ARG, "2.5 V is below the lowest step");
}

void PowerOffPolicyAndDcdcFaultsAreProtected() {
    FakeClearBus();
    Tg28Esp pmu;
    Attach(pmu);
    Check(pmu.SetPowerOffPolicy({}) == ESP_ERR_INVALID_STATE, "the power-off policy is protected");
    Check(pmu.SetDcdcProtection({}) == ESP_ERR_INVALID_STATE, "the DCDC fault enables are protected");
    Check(pmu.SetPwrok({.delay_ms = 8U}) == ESP_ERR_INVALID_STATE, "PWROK is protected");
    Check(pmu.SetDieProtection({.warning_celsius = 125U, .enabled = true}) == ESP_ERR_INVALID_STATE,
          "the die protection is protected");
    WriteCountIs(0U, "none of them wrote anything");
    FakeSetRegister8(kAddress, kRegPowerOffEnable, 0x06U);
    FakeSetRegister8(kAddress, kRegDcdcFaultControl, 0xffU);
    // Every PWROK option set, and the longest delay.
    FakeSetRegister8(kAddress, kRegPwrok, 0x1fU);
    micropixel::platform::drivers::Tg28EspPowerOffPolicy policy{};
    micropixel::platform::drivers::Tg28EspDcdcProtection faults{};
    micropixel::platform::drivers::Tg28EspPwrok pwrok{};
    Check(pmu.ReadPowerOffPolicy(policy) == ESP_OK, "read the power-off policy");
    Check(policy.die_over_temperature_enabled && policy.power_key_enabled && !policy.power_key_restarts,
          "the power-on policy lets the die and the key power off");
    Check(pmu.ReadDcdcProtection(faults) == ESP_OK, "read the DCDC fault enables");
    Check(faults.over_voltage_powers_off, "over voltage powers off");
    Check(faults.under_voltage_powers_off[0] && faults.under_voltage_powers_off[1] &&
              faults.under_voltage_powers_off[2] && faults.under_voltage_powers_off[3],
          "under voltage of any DCDC powers off");
    Check(pmu.ReadPwrok(pwrok) == ESP_OK, "read PWROK");
    Check(pwrok.pin_checked && pwrok.power_off_delayed && pwrok.power_off_reversed && pwrok.delay_ms == 64U,
          "PWROK decodes");
    Check(pmu.SetPowerOffVoltage(3000U) == ESP_OK, "the power-off threshold itself is not protected");
}

void PolicyAndPwrokWriteTheirOwnBits() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegPowerOffEnable, 0x06U);
    FakeSetRegister8(kAddress, kRegDcdcFaultControl, 0x10U);
    FakeSetRegister8(kAddress, kRegPwrok, 0x10U);
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    Check(pmu.SetPowerOffPolicy(
              {.die_over_temperature_enabled = true, .power_key_enabled = true, .power_key_restarts = true}) == ESP_OK,
          "make the key restart instead of powering off");
    Check(FakeRegister8(kAddress, kRegPowerOffEnable) == 0x07U, "the three enables of REG22");
    micropixel::platform::drivers::Tg28EspDcdcProtection faults{.over_voltage_powers_off = true,
                                                                .under_voltage_powers_off = {true, false, false, true}};
    Check(pmu.SetDcdcProtection(faults) == ESP_OK, "keep under-voltage power-off on DCDC1 and DCDC4 only");
    Check(FakeRegister8(kAddress, kRegDcdcFaultControl) == 0x39U,
          "bits 0 and 3 set, 1 and 2 cleared, the reserved bit 4 untouched");
    Check(pmu.SetPwrok(
              {.pin_checked = true, .power_off_delayed = true, .power_off_reversed = false, .delay_ms = 32U}) == ESP_OK,
          "set PWROK");
    Check(FakeRegister8(kAddress, kRegPwrok) == 0x1aU, "checked, delayed, 32 ms");
    Check(pmu.SetPwrok({.delay_ms = 20U}) == ESP_ERR_INVALID_ARG, "20 ms is not a PWROK delay");
}

void FastPowerOnMapsEveryOutputToItsField() {
    FakeClearBus();
    {
        Tg28Esp plain;
        Attach(plain);
        micropixel::platform::drivers::Tg28EspFastPowerOn sequence{};
        Check(plain.SetFastPowerOn(sequence) == ESP_ERR_INVALID_STATE, "the fast sequence is protected");
        WriteCountIs(0U, "a refused fast sequence writes nothing");
    }
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    micropixel::platform::drivers::Tg28EspFastPowerOn sequence{};
    // DCDC1 in step 1, BLDO1 in step 2, CPUSLDO in step 3; every other output stays out.
    sequence.step[static_cast<size_t>(Tg28EspRail::kDcdc1)] = 1U;
    sequence.step[static_cast<size_t>(Tg28EspRail::kBldo1)] = 2U;
    sequence.step[static_cast<size_t>(Tg28EspRail::kCpusldo)] = 3U;
    sequence.enabled = true;
    Check(pmu.SetFastPowerOn(sequence) == ESP_OK, "set the fast power-on sequence");
    // Every output that is not in the sequence keeps its field at 11.
    Check(FakeRegister8(kAddress, kRegFastPowerOn) == 0xfcU, "DCDC1 is REG28 bits 1:0, DCDC2 to DCDC4 left out");
    Check(FakeRegister8(kAddress, kRegFastPowerOn + 1U) == 0xfcU, "ALDO1 to ALDO4 left out, REG29 bits 1:0 untouched");
    Check(FakeRegister8(kAddress, kRegFastPowerOn + 2U) == 0xb7U,
          "ALDO4 left out, BLDO1 step 2, BLDO2 left out, CPUSLDO step 3");
    Check(FakeRegister8(kAddress, kRegFastPowerOn + 3U) == 0x8fU, "both switches left out, fast power-on enabled");
    micropixel::platform::drivers::Tg28EspFastPowerOn read{};
    Check(pmu.ReadFastPowerOn(read) == ESP_OK, "read the fast power-on sequence");
    Check(read.enabled && !read.fast_wakeup, "the enables decode");
    Check(read.step[static_cast<size_t>(Tg28EspRail::kDcdc1)] == 1U &&
              read.step[static_cast<size_t>(Tg28EspRail::kBldo1)] == 2U &&
              read.step[static_cast<size_t>(Tg28EspRail::kCpusldo)] == 3U,
          "the three steps read back");
    Check(read.step[static_cast<size_t>(Tg28EspRail::kBldo2)] == 0U &&
              read.step[static_cast<size_t>(Tg28EspRail::kDc4sw)] == 0U,
          "the outputs left out read as zero");
    sequence.step[static_cast<size_t>(Tg28EspRail::kDcdc3)] = 4U;
    Check(pmu.SetFastPowerOn(sequence) == ESP_ERR_INVALID_ARG, "there are only three steps");
}

void TsControlSelectsThePinFunctionAndBias() {
    FakeClearBus();
    // The power-on current: 50 uA. The function and the switch are EFUSE.
    FakeSetRegister8(kAddress, kRegTsControl, 0x06U);
    Tg28Esp pmu;
    Attach(pmu);
    micropixel::platform::drivers::Tg28EspTsControl control{};
    Check(pmu.ReadTsControl(control) == ESP_OK, "read the TS control");
    Check(!control.fixed_input, "TS is the battery temperature input");
    Check(control.current_source == micropixel::platform::drivers::Tg28EspTsCurrentSource::kWithAdcChannel,
          "the source follows the ADC channel");
    Check(control.current_ua == 50U, "a 10 k thermistor is biased with 50 uA");
    // A fixed input that does not affect the charger, the source always on, 60 uA.
    FakeSetRegister8(kAddress, kRegTsControl, 0x1fU);
    Check(pmu.ReadTsControl(control) == ESP_OK, "read the TS control again");
    Check(control.fixed_input &&
              control.current_source == micropixel::platform::drivers::Tg28EspTsCurrentSource::kAlwaysOn &&
              control.current_ua == 60U,
          "a fixed input, always on, 60 uA");
    // The source only while the TS channel is being converted.
    FakeSetRegister8(kAddress, kRegTsControl, 0x09U);
    Check(pmu.ReadTsControl(control) == ESP_OK, "read a third TS control");
    Check(!control.fixed_input &&
              control.current_source == micropixel::platform::drivers::Tg28EspTsCurrentSource::kOnlyWhileSampling &&
              control.current_ua == 40U,
          "the battery temperature input, on only while sampling, 40 uA");
    Check(pmu.SetTsControl(control) == ESP_ERR_INVALID_STATE, "the TS control is protected");
    Check(pmu.SetTsControl({.current_ua = 45U}) == ESP_ERR_INVALID_STATE, "the TS control is protected");
    WriteCountIs(0U, "a refused TS control writes nothing");
}

void TsControlWritesTheWholeRegister() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegTsControl, 0x1fU);
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    Check(pmu.SetTsControl({.fixed_input = false,
                            .current_source = micropixel::platform::drivers::Tg28EspTsCurrentSource::kOff,
                            .current_ua = 20U}) == ESP_OK,
          "switch the TS bias off");
    Check(FakeRegister8(kAddress, kRegTsControl) == 0x00U, "the sensor function, the source off, 20 uA");
    Check(pmu.SetTsControl({.fixed_input = true,
                            .current_source = micropixel::platform::drivers::Tg28EspTsCurrentSource::kAlwaysOn,
                            .current_ua = 60U}) == ESP_OK,
          "the other end of every field");
    Check(FakeRegister8(kAddress, kRegTsControl) == 0x1fU, "REG50 is 0x1F");
    Check(pmu.SetTsControl({.current_ua = 45U}) == ESP_ERR_INVALID_ARG, "45 uA is not a bias current");
    WriteCountIs(2U, "only the two accepted settings were written");
}

void TemperatureThresholdsAreVoltsPerCode() {
    FakeClearBus();
    // The power-on codes of REG52 to REG57.
    const std::array<uint8_t, 6U> kPowerOn{0x02U, 0x01U, 0x29U, 0x58U, 0x3eU, 0x4cU};
    for (size_t index = 0U; index < kPowerOn.size(); ++index) {
        FakeSetRegister8(kAddress, static_cast<uint8_t>(kRegTsThresholds + index), kPowerOn[index]);
    }
    Tg28Esp pmu;
    Attach(pmu);
    micropixel::platform::drivers::Tg28EspTemperatureThresholds thresholds{};
    Check(pmu.ReadTemperatureThresholds(thresholds) == ESP_OK, "read the temperature thresholds");
    Check(thresholds.rise_hysteresis_mv == 32U && thresholds.fall_hysteresis_mv == 4U,
          "the hystereses are 32 mV and 4 mV");
    // With a 10 kOhm thermistor on 50 uA these are about 0 C, 55 C, -10 C and 60 C (Table 6-5).
    Check(thresholds.charge_low_mv == 1312U && thresholds.charge_high_mv == 176U && thresholds.work_low_mv == 1984U &&
              thresholds.work_high_mv == 152U,
          "the power-on thresholds decode");
    WriteCountIs(0U, "reading the thresholds writes nothing");
    Check(pmu.SetTemperatureThresholds({}) == ESP_ERR_INVALID_STATE, "the thresholds are protected");
}

void TemperatureThresholdsWriteWholeCodesOnly() {
    FakeClearBus();
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    Check(pmu.SetTemperatureThresholds({.rise_hysteresis_mv = 48U,
                                        .fall_hysteresis_mv = 8U,
                                        .charge_low_mv = 1296U,
                                        .charge_high_mv = 352U,
                                        .work_low_mv = 1984U,
                                        .work_high_mv = 300U}) == ESP_ERR_INVALID_ARG,
          "1296 mV is not a multiple of 32 mV");
    WriteCountIs(0U, "one bad field keeps the whole profile as it was");
    Check(pmu.SetTemperatureThresholds({.rise_hysteresis_mv = 48U,
                                        .fall_hysteresis_mv = 8U,
                                        .charge_low_mv = 1280U,
                                        .charge_high_mv = 352U,
                                        .work_low_mv = 1984U,
                                        .work_high_mv = 300U}) == ESP_OK,
          "set the thresholds");
    Check(FakeRegister8(kAddress, kRegTsThresholds) == 3U, "48 mV is code 3");
    Check(FakeRegister8(kAddress, kRegTsThresholds + 1U) == 2U, "8 mV is code 2");
    Check(FakeRegister8(kAddress, kRegTsThresholds + 2U) == 40U, "1280 mV is code 40");
    Check(FakeRegister8(kAddress, kRegTsThresholds + 3U) == 176U, "352 mV is code 176");
    Check(FakeRegister8(kAddress, kRegTsThresholds + 5U) == 150U, "300 mV is code 150");
}

void JeitaDecodesAndWritesItsFourRegisters() {
    FakeClearBus();
    // The power-on profile.
    FakeSetRegister8(kAddress, kRegJeita, 0x01U);
    FakeSetRegister8(kAddress, kRegJeita + 1U, 0x14U);
    FakeSetRegister8(kAddress, kRegJeita + 2U, 0x37U);
    FakeSetRegister8(kAddress, kRegJeita + 3U, 0x1eU);
    Tg28Esp pmu;
    Attach(pmu);
    micropixel::platform::drivers::Tg28EspJeita jeita{};
    Check(pmu.ReadJeita(jeita) == ESP_OK, "read JEITA");
    Check(jeita.enabled, "JEITA is enabled");
    Check(!jeita.warm_current_halved && jeita.cool_current_halved, "in the cool range the current is halved");
    Check(jeita.warm_voltage_steps == 1U && jeita.cool_voltage_steps == 0U,
          "in the warm range the charge voltage is one step lower");
    // With a 10 kOhm thermistor on 50 uA these are about 10 C and 45 C (Table 6-5).
    Check(jeita.cool_mv == 880U && jeita.warm_mv == 240U, "the cool and warm points decode");
    Check(pmu.SetJeita(jeita) == ESP_ERR_INVALID_STATE, "JEITA is protected");
    FakeSetRegister8(kAddress, kRegJeita + 1U, 0x3cU);
    Check(pmu.ReadJeita(jeita) == ESP_ERR_INVALID_RESPONSE, "three voltage steps is reserved");
}

void JeitaWritesItsOwnBits() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegJeita + 1U, 0xa0U);
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    Check(pmu.SetJeita({.enabled = true,
                        .warm_current_halved = true,
                        .cool_current_halved = true,
                        .warm_voltage_steps = 2U,
                        .cool_voltage_steps = 1U,
                        .cool_mv = 3232U,
                        .warm_mv = 2000U}) == ESP_OK,
          "set JEITA");
    Check(FakeRegister8(kAddress, kRegJeita) == 0x01U, "REG58 bit 0 enables JEITA");
    Check(FakeRegister8(kAddress, kRegJeita + 1U) == 0xf9U,
          "REG59: both currents halved, warm two steps, cool one step, the read-only bit 5 untouched");
    Check(FakeRegister8(kAddress, kRegJeita + 2U) == 0xcaU, "REG5A: 3232 mV");
    Check(FakeRegister8(kAddress, kRegJeita + 3U) == 0xfaU, "REG5B: 2000 mV");
    const micropixel::platform::drivers::Tg28EspJeita kGood{.enabled = true,
                                                            .warm_current_halved = false,
                                                            .cool_current_halved = false,
                                                            .warm_voltage_steps = 0U,
                                                            .cool_voltage_steps = 0U,
                                                            .cool_mv = 880U,
                                                            .warm_mv = 240U};
    micropixel::platform::drivers::Tg28EspJeita bad = kGood;
    bad.warm_voltage_steps = 3U;
    Check(pmu.SetJeita(bad) == ESP_ERR_INVALID_ARG, "three voltage steps is not a setting");
    bad = kGood;
    bad.cool_mv = 4096U;
    Check(pmu.SetJeita(bad) == ESP_ERR_INVALID_ARG, "4096 mV is more than REG5A can hold");
    bad = kGood;
    bad.warm_mv = 2048U;
    Check(pmu.SetJeita(bad) == ESP_ERR_INVALID_ARG, "2048 mV is more than REG5B can hold");
}

void ChargerFinishReadsAndWritesInSteps() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegThermalRegulation, 0x02U);
    FakeSetRegister8(kAddress, kRegButtonBatteryVoltage, 0x03U);
    FakeSetRegister8(kAddress, kRegModuleControl, 0x0aU);
    Tg28Esp pmu;
    Attach(pmu);
    uint16_t celsius = 0U;
    Check(pmu.ReadThermalRegulation(celsius) == ESP_OK, "read the thermal regulation threshold");
    Check(celsius == 100U, "the threshold is 100 C at power-on");
    uint16_t millivolts = 0U;
    Check(pmu.ReadButtonBatteryVoltage(millivolts) == ESP_OK, "read the button battery voltage");
    Check(millivolts == 2900U, "the button battery charges to 2.9 V at power-on");
    bool enabled = true;
    Check(pmu.ReadButtonBatteryChargeEnabled(enabled) == ESP_OK, "read the button battery charge enable");
    Check(!enabled, "the button battery is not charged at power-on");
    Check(pmu.SetThermalRegulation(120U) == ESP_ERR_INVALID_STATE, "the thermal threshold is protected");
    Check(pmu.SetButtonBatteryVoltage(3000U) == ESP_OK, "set the button battery voltage");
    Check(FakeRegister8(kAddress, kRegButtonBatteryVoltage) == 0x04U, "3.0 V is code 4");
    Check(pmu.SetButtonBatteryVoltage(2950U) == ESP_ERR_INVALID_ARG, "2.95 V is not a step");
    Check(pmu.SetButtonBatteryChargeEnabled(true) == ESP_OK, "charge the button battery");
    Check(FakeRegister8(kAddress, kRegModuleControl) == 0x0eU, "the button battery is REG18 bit 2");
}

void GaugeModelSourceAndWriterSwitch() {
    FakeClearBus();
    Tg28Esp pmu;
    Attach(pmu);
    Check(pmu.SetGaugeModelSource(true) == ESP_OK, "read the model from SRAM");
    Check(FakeRegister8(kAddress, kRegGaugeControl) == 0x10U, "SRAM is REG A2 bit 4");
    Check(pmu.SetGaugeModelWritable(true) == ESP_OK, "open the model registers for writing");
    Check(FakeRegister8(kAddress, kRegGaugeControl) == 0x11U, "the writer switch is REG A2 bit 0");
    Check(pmu.SetGaugeModelSource(false) == ESP_OK, "read the model from ROM again");
    Check(FakeRegister8(kAddress, kRegGaugeControl) == 0x01U, "the writer switch is left as it is");
    FakeSetRegister8(kAddress, kRegBatteryModel, 0x5aU);
    uint8_t model = 0U;
    Check(pmu.ReadBatteryModel(model) == ESP_OK, "read the battery model");
    Check(model == 0x5aU, "REG A1 holds the model");
}

void SleepConfigChangesWithoutCommanding() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegSleep, 0x09U);
    Tg28Esp pmu;
    Attach(pmu);
    Check(pmu.SetSleepConfig({.irq_wakeup = true, .pull_pwrok_low = false, .restore_previous_voltage = true}) == ESP_OK,
          "set the sleep configuration");
    Check(FakeRegister8(kAddress, kRegSleep) == 0x15U, "the configuration changes and sleep stays armed");
}

void DcdcControlAndTimingAreProtected() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegDcdcControl, 0x09U);
    Tg28Esp pmu;
    Attach(pmu);
    bool enabled = true;
    uint32_t nanoseconds = 0U;
    Check(pmu.ReadDcdcContinuousConduction(enabled) == ESP_OK, "read continuous conduction");
    Check(!enabled, "the DCDCs switch by load at power-on");
    Check(pmu.ReadDcdcVoltageRampNs(nanoseconds) == ESP_OK, "read the voltage ramp");
    Check(nanoseconds == 15625U, "the ramp is 15.625 us per step at power-on");
    Check(pmu.ReadDcdcGradualVoltage(Tg28EspRail::kDcdc2, enabled) == ESP_OK, "read gradual voltage");
    Check(!enabled, "DCDC2 does not step its voltage at power-on");
    Check(pmu.ReadDcdcGradualVoltage(Tg28EspRail::kDcdc1, enabled) == ESP_ERR_INVALID_ARG, "DCDC1 has no such bit");
    uint16_t kilohertz = 0U;
    Check(pmu.ReadDcdcFrequencySpread(kilohertz) == ESP_OK, "read the spread");
    Check(kilohertz == 0U, "the spread is off at power-on");
    uint16_t microseconds = 0U;
    Check(pmu.ReadDcdcUnderVoltageDelayUs(microseconds) == ESP_OK, "read the under-voltage delay");
    Check(microseconds == 60U, "under-voltage counts after 60 us at power-on");
    Check(pmu.SetDcdcContinuousConduction(true) == ESP_ERR_INVALID_STATE, "continuous conduction is protected");
    Check(pmu.SetDcdcVoltageRampNs(31250U) == ESP_ERR_INVALID_STATE, "the ramp is protected");
    Check(pmu.SetDcdcGradualVoltage(Tg28EspRail::kDcdc2, true) == ESP_ERR_INVALID_STATE,
          "gradual voltage is protected");
    Check(pmu.SetDcdcFrequencySpread(50U) == ESP_ERR_INVALID_STATE, "the spread is protected");
    Check(pmu.SetDcdcUnderVoltageDelayUs(120U) == ESP_ERR_INVALID_STATE, "the under-voltage delay is protected");
    WriteCountIs(0U, "none of them wrote anything");
}

void DcdcControlWritesItsOwnBits() {
    FakeClearBus();
    FakeSetRegister8(kAddress, kRegDcdcControl, 0x09U);
    FakeSetRegister8(kAddress, kRegDcdcPwm, 0x04U);
    FakeSetRegister8(kAddress, kRegDcdc2Voltage, 0x55U);
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    Check(pmu.SetDcdcContinuousConduction(true) == ESP_OK, "continuous conduction on");
    Check(pmu.SetDcdcVoltageRampNs(31250U) == ESP_OK, "the slower ramp");
    Check(FakeRegister8(kAddress, kRegDcdcControl) == 0x69U, "bits 6 and 5 change, the DCDC enables stay");
    Check(pmu.SetDcdcVoltageRampNs(20000U) == ESP_ERR_INVALID_ARG, "20 us is not a ramp time");
    Check(pmu.SetDcdcFrequencySpread(100U) == ESP_OK, "a 100 kHz spread");
    Check(pmu.SetDcdcUnderVoltageDelayUs(240U) == ESP_OK, "240 us under-voltage delay");
    Check(FakeRegister8(kAddress, kRegDcdcPwm) == 0xc7U, "spread on and wide, DCDC1 still forced, 240 us");
    Check(pmu.SetDcdcUnderVoltageDelayUs(100U) == ESP_ERR_INVALID_ARG, "100 us is not a delay");
    Check(pmu.SetDcdcFrequencySpread(75U) == ESP_ERR_INVALID_ARG, "75 kHz is not a spread");
    Check(pmu.SetDcdcGradualVoltage(Tg28EspRail::kDcdc2, true) == ESP_OK, "DCDC2 steps its voltage");
    Check(FakeRegister8(kAddress, kRegDcdc2Voltage) == 0xd5U, "bit 7 of REG83 changes, the voltage code stays");
    bool enabled = false;
    Check(pmu.ReadDcdcGradualVoltage(Tg28EspRail::kDcdc2, enabled) == ESP_OK, "read it back");
    Check(enabled, "DCDC2 steps its voltage");
}

namespace {

namespace defaults = micropixel::platform::drivers::tg28_esp_defaults;
using micropixel::platform::drivers::Tg28EspDomain;
using micropixel::platform::drivers::Tg28EspPowerOnDifference;

// Puts every register of the power-on table at its power-on value.
void LoadPowerOnImage() {
    FakeClearBus();
    for (const defaults::Register& row : defaults::kRegisters) {
        const uint8_t current = FakeRegister8(kAddress, row.address);
        FakeSetRegister8(kAddress, row.address, static_cast<uint8_t>((current & ~row.mask) | (row.value & row.mask)));
    }
}

// The power-on image with the changes of the scenario applied.
void LoadCustomizedAndMovedImage() {
    LoadPowerOnImage();
    FakeSetRegister8(kAddress, kRegChargeCurrent, 0x02U);  // 50 mA instead of 300 mA
    FakeSetRegister8(kAddress, kRegOutputEnable, 0x03U);   // ALDO1 and ALDO2 on
    FakeSetRegister8(kAddress, kRegPowerKey, 0x00U);       // the shortest timings
    FakeSetRegister8(kAddress, kRegStateOfChargeLevels, 0x00U);
    FakeSetRegister8(kAddress, kRegDcdcControl, 0x0bU);  // DCDC3 also on
    FakeSetRegister8(kAddress, kRegAdcEnable, 0x07U);    // the VBUS channel enabled
}

}  // namespace

void PowerOnTableCoversTheDatasheetRegisters() {
    // Every row covers bits, no row claims a bit it does not cover, and the programmed
    // bits are always among the covered ones.
    for (const defaults::Register& row : defaults::kRegisters) {
        Check(row.mask != 0U, "a row covers at least one bit");
        Check((row.programmed & ~row.mask) == 0U, "programmed bits are covered bits");
        Check((row.value & ~row.mask) == 0U, "a value holds nothing outside its mask");
    }
    // Rows are grouped by register: the comparison relies on it.
    for (size_t index = 1U; index < std::size(defaults::kRegisters); ++index) {
        Check(defaults::kRegisters[index].address >= defaults::kRegisters[index - 1U].address,
              "the power-on table is ordered by register");
    }
    // Registers that must never be written by RestorePowerOn() have no row: the status
    // and data registers, the interrupt status and the commands.
    for (const uint8_t address : {0x00U, 0x01U, 0x03U, 0x20U, 0x21U, 0x17U, 0x34U, 0x48U, 0xa4U}) {
        bool present = false;
        for (const defaults::Register& row : defaults::kRegisters) {
            present = present || row.address == address;
        }
        Check(!present, "a read-only or command register is not in the power-on table");
    }
    Check(defaults::kRegisters[0].address == 0x04U, "the table starts at the data buffer");
}

void PowerOnComparisonReportsNothingForAPowerOnImage() {
    LoadPowerOnImage();
    Tg28Esp pmu;
    Attach(pmu);
    std::array<Tg28EspPowerOnDifference, 64U> differences{};
    size_t count = 1U;
    Check(pmu.FindPowerOnDifferences(0xffffffffU, differences, count) == ESP_OK, "compare with the power-on values");
    Check(count == 0U, "a PMU at its power-on values differs nowhere");
    WriteCountIs(0U, "comparing writes nothing");
}

void PowerOnComparisonTellsACustomizedChipFromAChangedSetting() {
    LoadCustomizedAndMovedImage();
    Tg28Esp pmu;
    Attach(pmu);
    std::array<Tg28EspPowerOnDifference, 64U> differences{};
    size_t count = 0U;
    Check(pmu.FindPowerOnDifferences(0xffffffffU, differences, count) == ESP_OK, "compare with the power-on values");
    Check(count == 6U, "six registers differ");
    for (size_t index = 1U; index < count; ++index) {
        Check(differences[index].address > differences[index - 1U].address, "one entry per register, in order");
    }
    // REG62: the one-time configuration programs the charge current.
    Check(differences[0].address == kRegStateOfChargeLevels && !differences[0].programmed,
          "REG1A is a setting that was changed");
    Check(differences[1].address == kRegPowerKey && differences[1].expected == 0x15U &&
              differences[1].actual == 0x00U && !differences[1].programmed,
          "the power key timings were changed");
    Check(differences[2].address == kRegAdcEnable && !differences[2].programmed, "an ADC channel was enabled");
    Check(differences[3].address == kRegChargeCurrent && differences[3].programmed,
          "a charge current of 50 mA is a customized chip");
    // REG80 has two rows: the DCDC enables, which the one-time configuration programs, and
    // the fixed control bits. They are read and reported once.
    Check(differences[4].address == kRegDcdcControl && differences[4].expected == 0x09U &&
              differences[4].actual == 0x0bU && differences[4].programmed,
          "REG80 is reported once, as programmed");
    Check(differences[5].address == kRegOutputEnable && differences[5].programmed,
          "outputs that are on differ, as programmed bits");
}

void PowerOnComparisonHonoursTheDomains() {
    LoadCustomizedAndMovedImage();
    Tg28Esp pmu;
    Attach(pmu);
    std::array<Tg28EspPowerOnDifference, 64U> differences{};
    size_t count = 0U;
    Check(
        pmu.FindPowerOnDifferences(static_cast<uint32_t>(Tg28EspDomain::kChargerDomain), differences, count) == ESP_OK,
        "compare the charger domain only");
    Check(count == 1U && differences[0].address == kRegChargeCurrent,
          "only the charge current differs in the charger domain");
    count = 0U;
    Check(pmu.FindPowerOnDifferences(static_cast<uint32_t>(Tg28EspDomain::kGaugeDomain), differences, count) == ESP_OK,
          "compare the gauge domain only");
    Check(count == 1U && differences[0].address == kRegStateOfChargeLevels, "only REG1A differs in the gauge domain");
    count = 0U;
    Check(pmu.FindPowerOnDifferences(static_cast<uint32_t>(Tg28EspDomain::kSystemConvertersDomain), differences,
                                     count) == ESP_OK,
          "compare the system converters only");
    Check(count == 1U && differences[0].address == kRegDcdcControl, "REG80 is a system converter");
    // REG80 holds the DCDC enables and, in its other row, the control bits. Asking for
    // the control bits alone must not report the enables.
    count = 0U;
    Check(pmu.FindPowerOnDifferences(static_cast<uint32_t>(Tg28EspDomain::kDcdcControlDomain), differences, count) ==
              ESP_OK,
          "compare the DCDC control bits only");
    Check(count == 0U, "the control bits of REG80 still match; the changed enables are not reported");
}

void PowerOnComparisonSaysWhenTheListIsTooSmall() {
    LoadCustomizedAndMovedImage();
    Tg28Esp pmu;
    Attach(pmu);
    std::array<Tg28EspPowerOnDifference, 2U> differences{};
    size_t count = 0U;
    Check(pmu.FindPowerOnDifferences(0xffffffffU, differences, count) == ESP_ERR_INVALID_SIZE,
          "two entries cannot hold six differences");
    Check(count == 2U, "the list is full when the function gives up");
}

void RestoreWritesThePowerOnValuesBack() {
    LoadCustomizedAndMovedImage();
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    Check(pmu.RestorePowerOn(0xffffffffU) == ESP_ERR_NOT_SUPPORTED, "the system converters are never restored");
    WriteCountIs(0U, "a refused restore writes nothing");
    Check(pmu.RestorePowerOn(0xffffffffU & ~static_cast<uint32_t>(Tg28EspDomain::kSystemConvertersDomain)) == ESP_OK,
          "restore every other domain");
    // Fixed bits are back, and so are the standard values of the programmed bits.
    Check(FakeRegister8(kAddress, kRegChargeCurrent) == 0x09U, "the charge current is 300 mA again");
    Check(FakeRegister8(kAddress, kRegOutputEnable) == 0x00U, "every LDO and switch is off");
    Check(FakeRegister8(kAddress, kRegPowerKey) == 0x15U, "the power key timings are the power-on ones");
    Check(FakeRegister8(kAddress, kRegAdcEnable) == 0x03U, "only the VBAT and TS channels are enabled");
    // REG82 and REG85 were left alone: they are system converters.
    Check(FakeRegister8(kAddress, kRegDcdcControl) == 0x0bU, "REG80 keeps the DCDC enables it had");
    std::array<Tg28EspPowerOnDifference, 64U> differences{};
    size_t count = 0U;
    Check(pmu.FindPowerOnDifferences(0xffffffffU & ~static_cast<uint32_t>(Tg28EspDomain::kSystemConvertersDomain),
                                     differences, count) == ESP_OK,
          "compare again");
    Check(count == 0U, "nothing differs from the power-on values any more");
}

void RestoreWritesEachRegisterOnceAndKeepsUnrelatedBits() {
    LoadPowerOnImage();
    FakeSetRegister8(kAddress, kRegOutputEnable, 0x03U);
    FakeSetRegister8(kAddress, kRegStateOfChargeLevels, 0x00U);
    // Bits outside every mask, which must survive the restore.
    FakeSetRegister8(kAddress, kRegTsControl, 0x80U);
    FakeSetRegister8(kAddress, kRegPwrok, 0x80U);
    Tg28Esp pmu;
    AttachAllowingProtection(pmu);
    const uint32_t domains = static_cast<uint32_t>(Tg28EspDomain::kOutputsDomain) |
                             static_cast<uint32_t>(Tg28EspDomain::kGaugeDomain) |
                             static_cast<uint32_t>(Tg28EspDomain::kBatteryTemperatureDomain) |
                             static_cast<uint32_t>(Tg28EspDomain::kPowerKeyDomain);
    Check(pmu.RestorePowerOn(domains) == ESP_OK, "restore four domains");
    WriteCountIs(4U, "the four registers that differed were written once each");
    Check(FakeRegister8(kAddress, kRegTsControl) == 0x82U, "REG50: the power-on current is back and bit 7 survives");
    Check(FakeRegister8(kAddress, kRegPwrok) == 0x98U, "REG25: both rows restored in one write, bit 7 survives");
    Check(FakeRegister8(kAddress, kRegChargeCurrent) == 0x09U, "the charger domain was not asked for");
}

void RestoreOfAProtectedDomainNeedsTheOptIn() {
    LoadCustomizedAndMovedImage();
    Tg28Esp pmu;
    Attach(pmu);
    Check(pmu.RestorePowerOn(static_cast<uint32_t>(Tg28EspDomain::kChargerDomain)) == ESP_ERR_INVALID_STATE,
          "restoring the charger domain is a protection change");
    WriteCountIs(0U, "a refused restore writes nothing");
    Check(pmu.RestorePowerOn(static_cast<uint32_t>(Tg28EspDomain::kOutputsDomain)) == ESP_OK,
          "restoring the output switches needs no opt-in");
    Check(FakeRegister8(kAddress, kRegOutputEnable) == 0x00U, "every LDO and switch is off");
    Check(FakeRegister8(kAddress, kRegChargeCurrent) == 0x02U, "the charger domain was not asked for");
}

// REG12[3] keeps BATFET closed when the PMU is powered off on the battery alone. Clear,
// the battery is isolated, which is the state to store a device in.
void BatfetAtPowerOffIsOneBitOfReg12() {
    FakeClearBus();
    Tg28Esp pmu;
    Attach(pmu);
    bool enabled = true;
    Check(pmu.SetBatfetAtPowerOff(true) == ESP_ERR_INVALID_STATE, "REG12 needs the protection opt-in");
    Check(FakeRegister8(kAddress, kRegBatfetControl) == 0x00U, "nothing was written without the opt-in");
    Tg28Esp allowed;
    AttachAllowingProtection(allowed);
    Check(allowed.ReadBatfetAtPowerOff(enabled) == ESP_OK, "read REG12");
    Check(!enabled, "bit 3 is clear after power-on");
    Check(allowed.SetBatfetAtPowerOff(true) == ESP_OK, "keep BATFET closed when powered off");
    Check(FakeRegister8(kAddress, kRegBatfetControl) == 0x08U, "bit 3 set, the other bits stay");
    Check(allowed.ReadBatfetAtPowerOff(enabled) == ESP_OK, "read REG12 again");
    Check(enabled, "bit 3 reads back set");
    FakeSetRegister8(kAddress, kRegBatfetControl, 0x0fU);
    Check(allowed.SetBatfetAtPowerOff(false) == ESP_OK, "isolate the battery when powered off");
    Check(FakeRegister8(kAddress, kRegBatfetControl) == 0x07U, "only bit 3 was cleared");
}

}  // namespace

int main() {
    UnattachedDriverOwnsNoDevice();
    ChipIdIsReadFromRegister03();
    StatusDecodesTheDatasheetBits();
    ReservedChargePhasesStayUnknown();
    ChargeCurrentDecodesInItsTwoSteps();
    ChargeCurrentWritesOnlyItsFieldAndOnlyOnChange();
    ChargerSettingsDecodeFromTheDatasheetDefaults();
    SafetyTimerRoundTripsAllChargeDurations();
    ReservedChargerCodesAreRejected();
    FuelGaugeReportsOnlyWhatTheModuleMeasured();
    GaugeConfigAndLevelsUseTheirOwnFields();
    AdcReadsOnlyEnabledChannels();
    AdcChannelsReadTheirOwnRegisters();
    DieTemperatureFollowsTheVendorConversion();
    TsOverflowIsNotAVoltage();
    RailsDecodeInTheirOwnSteps();
    FineDcdcChangesStepAt1200Millivolts();
    EveryRailStopsAtItsOwnLimits();
    ReservedRailCodesAreRejected();
    SwitchesFollowTheirUpstreamConverter();
    DcdcForcePwmUsesOneBitPerConverter();
    InterruptsPackThreeBanksIntoOneWord();
    PowerKeyTimingRoundTripsInItsSteps();
    BatfetAtPowerOffIsOneBitOfReg12();
    SleepWakesOnlyFromAnArmedSleep();
    WatchdogConfiguresWithoutEnabling();
    ChgledDecodesItsThreeFields();
    BufferAndGpio1ArePlainRegisters();
    PowerCommandsNeverReplayEachOther();
    ProtectedOperationsNeedTheOptIn();
    PowerControlSettingsSitBesideTheCommands();
    DieProtectionHasThreeLevels();
    ThreeBitVoltagesShareOneLaw();
    PowerOffPolicyAndDcdcFaultsAreProtected();
    PolicyAndPwrokWriteTheirOwnBits();
    FastPowerOnMapsEveryOutputToItsField();
    TsControlSelectsThePinFunctionAndBias();
    TsControlWritesTheWholeRegister();
    TemperatureThresholdsAreVoltsPerCode();
    TemperatureThresholdsWriteWholeCodesOnly();
    JeitaDecodesAndWritesItsFourRegisters();
    JeitaWritesItsOwnBits();
    ChargerFinishReadsAndWritesInSteps();
    GaugeModelSourceAndWriterSwitch();
    SleepConfigChangesWithoutCommanding();
    DcdcControlAndTimingAreProtected();
    DcdcControlWritesItsOwnBits();
    PowerOnTableCoversTheDatasheetRegisters();
    PowerOnComparisonReportsNothingForAPowerOnImage();
    PowerOnComparisonTellsACustomizedChipFromAChangedSetting();
    PowerOnComparisonHonoursTheDomains();
    PowerOnComparisonSaysWhenTheListIsTooSmall();
    RestoreWritesThePowerOnValuesBack();
    RestoreWritesEachRegisterOnceAndKeepsUnrelatedBits();
    RestoreOfAProtectedDomainNeedsTheOptIn();
    return 0;
}
