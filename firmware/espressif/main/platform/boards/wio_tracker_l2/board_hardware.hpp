// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "driver/i2c_master.h"
#include "esp_err.h"

namespace micropixel::platform::buses {
class I2cExecutor;
}  // namespace micropixel::platform::buses

namespace micropixel::platform::wio_tracker_l2 {

// Owns the shared control I2C bus and every device that must be sequenced
// before the display path starts: the PCA9535 expander that switches all
// peripheral rails, and the LP5814 backlight LED driver that hangs on the
// LCD rail. Lives in internal RAM as a Board-owned control object.
class BoardHardware final {
   public:
    BoardHardware() = default;
    ~BoardHardware();

    BoardHardware(const BoardHardware&) = delete;
    BoardHardware& operator=(const BoardHardware&) = delete;

    // Brings up the I2C master, attaches the expander and the LP5814, then
    // runs the board power sequence and leaves the backlight dark until
    // SetBrightness is called.
    [[nodiscard]] esp_err_t Initialize();

    [[nodiscard]] i2c_master_bus_handle_t I2cBus() const { return i2c_bus_; }

    // LP5814 PWM dimming, 0-100 percent, applied to all four channels.
    [[nodiscard]] esp_err_t SetBrightness(int percent);

    // NS4150B PA enable on expander P12, serialized on the shared I2C
    // executor the way every other expander write from a task context is.
    [[nodiscard]] esp_err_t SetAmplifier(bool enabled, buses::I2cExecutor& executor);

   private:
    [[nodiscard]] esp_err_t AddDevices();
    [[nodiscard]] esp_err_t SequencePower();

    // Raw-register helpers for the two control devices.
    [[nodiscard]] esp_err_t ExpanderWrite(uint8_t reg, uint8_t value) const;
    [[nodiscard]] esp_err_t ExpanderSetPin(uint8_t pin, bool level) const;
    [[nodiscard]] esp_err_t Lp5814Write(uint8_t reg, uint8_t value) const;
    [[nodiscard]] esp_err_t Lp5814InitSequence();

    i2c_master_bus_handle_t i2c_bus_{};
    i2c_master_dev_handle_t expander_{};
    i2c_master_dev_handle_t backlight_{};
    bool backlight_initialized_{false};
};

}  // namespace micropixel::platform::wio_tracker_l2
