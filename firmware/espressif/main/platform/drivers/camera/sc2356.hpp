// SPDX-License-Identifier: Apache-2.0
//
// SmartSens SC2356 2MP MIPI-CSI camera sensor driver.
// Register init sequence adapted from Espressif's Apache-2.0 esp_cam_sensor
// component (SC2356 1-lane 24 MHz input RAW8 1280x720 30 fps profile).
#pragma once

#include <cstdint>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "platform/buses/i2c_executor.hpp"

namespace micropixel::platform::drivers {

class Sc2356 final {
   public:
    static constexpr uint8_t kI2cAddress = 0x36U;
    static constexpr uint16_t kExpectedProductId = 0xeb52U;
    static constexpr uint32_t kDefaultWidth = 1280U;
    static constexpr uint32_t kDefaultHeight = 720U;
    static constexpr uint8_t kMipiLaneCount = 1U;
    static constexpr int kMipiLaneBitRateMbps = 720;
    static constexpr uint32_t kMinExposureLines = 8U;
    static constexpr uint32_t kMaxExposureLines = 1244U;  // VTS (1250) - 6
    static constexpr uint32_t kDefaultExposureLines = 0x4dcU;

    Sc2356() = default;
    Sc2356(const Sc2356&) = delete;
    Sc2356& operator=(const Sc2356&) = delete;
    ~Sc2356();

    // Attaches the sensor at 0x36 on `bus` and probes its 16-bit product ID
    // (0xeb52) through `executor`. Leaves the sensor in sleep mode.
    [[nodiscard]] esp_err_t Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor,
                                       uint32_t scl_speed_hz = 100'000U);

    // Programs the 1-lane MIPI-CSI RAW8 1280x720 @ 30 fps register table.
    [[nodiscard]] esp_err_t ConfigureRaw8_1280x720_30fps();

    // Starts or stops sensor MIPI streaming (register 0x0100).
    [[nodiscard]] esp_err_t SetStreaming(bool enable);

    // Updates shutter exposure (in sensor lines) and total gain (1.0x..32.0x)
    // atomically using SC2356 group-hold registers.
    [[nodiscard]] esp_err_t SetExposureAndGain(uint32_t exposure_lines, float total_gain);

    // Controls hardware vertical flip / horizontal mirror (register 0x3221).
    [[nodiscard]] esp_err_t SetFlipMirror(bool vflip, bool hmirror);

    [[nodiscard]] bool available() const { return device_ != nullptr && detected_; }
    [[nodiscard]] uint16_t product_id() const { return product_id_; }

   private:
    struct RegWrite final {
        uint16_t reg;
        uint8_t val;
    };

    [[nodiscard]] esp_err_t ReadRegisterUnlocked(uint16_t reg, uint8_t& value_out) const;
    [[nodiscard]] esp_err_t WriteRegisterUnlocked(uint16_t reg, uint8_t value) const;
    [[nodiscard]] esp_err_t WriteBatch(const RegWrite* entries, size_t count) const;

    i2c_master_dev_handle_t device_{};
    buses::I2cExecutor* executor_{};
    uint16_t product_id_{};
    bool detected_{};
};

}  // namespace micropixel::platform::drivers
