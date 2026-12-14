// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

#include "platform/drivers/sensors/vector_sensor.hpp"

namespace micropixel::platform::reterminal_d1001 {

// Chip-to-device axis mapping for the on-board LSM6DS3TR-C relative to the
// 800x1280 portrait panel. The chip is mounted on the rear side of the PCB
// rotated 180 degrees around the screen's top-right/bottom-left diagonal:
// chip +X points screen up, chip +Y points screen right, and chip +Z points
// into the screen. Mapping to MicroPixel's right-handed device frame
// (+X right, +Y up, +Z out of screen) gives {+y, +x, -z} (det = +1), which
// also matches Seeed's reference Sensor app (screen_dx = -ay, screen_dy = +ax)
// and applies identically to both accelerometer and gyroscope channels.
class D1001InertialAxis final : public drivers::VectorSensor {
   public:
    struct Axis final {
        uint8_t source;  // 0 = chip x, 1 = chip y, 2 = chip z
        bool inverted;
    };
    struct Mapping final {
        Axis x;
        Axis y;
        Axis z;
    };

    static constexpr Mapping kMapping{{1U, false}, {0U, false}, {2U, true}};

    D1001InertialAxis(drivers::VectorSensor& source, Mapping mapping = kMapping) : source_(source), mapping_(mapping) {}

    [[nodiscard]] esp_err_t Initialize(i2c_master_bus_handle_t bus) override;
    [[nodiscard]] esp_err_t Configure(uint32_t interval_us) override;
    [[nodiscard]] esp_err_t Suspend() override;
    [[nodiscard]] esp_err_t Read(float (&values)[3]) override;
    [[nodiscard]] bool available() const override;
    [[nodiscard]] uint32_t min_interval_us() const override;

   private:
    drivers::VectorSensor& source_;
    Mapping mapping_{};
};

}  // namespace micropixel::platform::reterminal_d1001
