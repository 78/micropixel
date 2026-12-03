// SPDX-License-Identifier: Apache-2.0
#include <cstdio>
#include <cstdlib>

#include "esp_timer.h"
#include "fake_i2c_bus.hpp"
#include "platform/boards/candis/battery_peripheral.hpp"

namespace {

using micropixel::platform::buses::I2cExecutor;
using micropixel::platform::candis::BatteryPeripheral;
using micropixel::platform::candis::Pmic;
using micropixel::test::FakeClearBus;
using micropixel::test::FakeDevice;
using micropixel::test::FakeRegister8;
using micropixel::test::FakeSetRegister8;

constexpr uint16_t kAddress = 0x34U;
constexpr uint8_t kCurrent = 0x62U;

void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

void CheckFaultAcrossWake() {
    FakeResetEspTimers();
    FakeClearBus();
    FakeSetRegister8(kAddress, 0x03U, 0x4aU);
    FakeSetRegister8(kAddress, 0x00U, 0x28U);  // VBUS and battery present.
    FakeSetRegister8(kAddress, 0x18U, 0x02U);
    FakeSetRegister8(kAddress, 0x64U, 0x03U);
    FakeSetRegister8(kAddress, 0x67U, 0x44U);
    FakeSetRegister8(kAddress, 0x68U, 0x01U);
    FakeSetRegister8(kAddress, 0x40U, 0x0fU);
    FakeSetRegister8(kAddress, 0x42U, 0x07U);
    FakeSetRegister8(kAddress, kCurrent, 3U);  // 75 mA.

    I2cExecutor executor;
    Pmic pmic;
    BatteryPeripheral battery(pmic);
    Check(pmic.Attach(reinterpret_cast<void*>(1), executor) == ESP_OK, "attach PMU");
    Check(battery.StartMonitoring() == ESP_OK, "start monitoring");
    executor.Drain();
    battery.StopMonitoring();
    constexpr uint32_t fault = micropixel::platform::drivers::kBatteryHotCharge;
    battery.NoteLatchedFaults(fault);

    Check(battery.StartMonitoring() == ESP_OK, "restart after sleep");
    const auto policy_timer = fake_esp_timer_last;
    executor.Drain();
    const auto tick = [&] {
        FakeFireEspTimer(policy_timer);
        executor.Drain();
    };
    const auto refresh = [&] {
        battery.RefreshSoon();
        executor.Drain();
    };
    Check(battery.remembered_faults() == fault, "wake on continuous VBUS retains the fault");
    FakeDevice(kAddress).read_failures = 1;
    refresh();
    refresh();
    for (unsigned i = 0; i < 3; ++i) tick();
    Check(battery.remembered_faults() == fault && FakeRegister8(kAddress, kCurrent) == 3U,
          "a failed status read cannot authorize a charge current increase");

    FakeSetRegister8(kAddress, 0x00U, 0x08U);
    refresh();
    FakeSetRegister8(kAddress, 0x00U, 0x28U);
    refresh();
    Check(battery.remembered_faults() == 0U, "a confirmed disconnect and reconnect starts a new cycle");
    tick();
    tick();
    Check(FakeRegister8(kAddress, kCurrent) == 3U, "two healthy readings do not raise the setpoint");
    tick();
    Check(FakeRegister8(kAddress, kCurrent) == 8U, "three healthy readings permit 200 mA in the new cycle");
}

}  // namespace

int main() {
    CheckFaultAcrossWake();
    std::puts("Candis charge policy: sleep, I2C error and VBUS reconnect passed");
}
