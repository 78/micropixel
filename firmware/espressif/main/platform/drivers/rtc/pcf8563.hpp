// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "platform/drivers/rtc/pcf8563_codec.hpp"

namespace micropixel::platform::drivers {

struct Pcf8563Config final {
    uint8_t address{0x51U};
};

// Bounded NXP PCF8563 driver: calendar registers (0x02..0x08), control status
// bring-up and VL (voltage-low) integrity check. System clock policy stays in
// the board's RtcClock wrapper.
class Pcf8563 final {
   public:
    Pcf8563() = default;
    Pcf8563(const Pcf8563&) = delete;
    Pcf8563& operator=(const Pcf8563&) = delete;
    ~Pcf8563();

    [[nodiscard]] esp_err_t Bind(i2c_master_bus_handle_t bus, Pcf8563Config config = {});
    [[nodiscard]] bool available() const { return device_ != nullptr; }

    // Clears TEST/STOP bits in Control_status_1 (0x00) and disables stray
    // alarm/timer interrupts in Control_status_2 (0x01).
    [[nodiscard]] esp_err_t Configure();
    [[nodiscard]] esp_err_t ReadCalendar(pcf8563::Fields& fields);
    // Stops the RTC clock via Control_status_1.STOP while writing 0x02..0x08
    // (clearing the VL flag in bit 7 of 0x02) and restarts the clock.
    [[nodiscard]] esp_err_t WriteCalendar(const pcf8563::Fields& fields);

   private:
    [[nodiscard]] bool Prepare();
    void Drop(const char* operation, esp_err_t status);
    [[nodiscard]] esp_err_t ReadRegisters(uint8_t address, uint8_t* out, size_t size);
    [[nodiscard]] esp_err_t WriteRegisters(uint8_t address, const uint8_t* data, size_t size);

    i2c_master_bus_handle_t bus_{};
    i2c_master_dev_handle_t device_{};
    Pcf8563Config config_{};
    int64_t next_probe_us_{};
    bool probe_logged_{};
};

}  // namespace micropixel::platform::drivers
