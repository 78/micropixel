// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>

#include "device/contracts/sensors.hpp"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "platform/boards/candis/board_config.hpp"
#include "platform/boards/candis/resumable_sensor_peripheral.hpp"
#include "platform/buses/i2c_executor.hpp"
#include "platform/drivers/sensors/bmi270.hpp"
#include "platform/sensors/polled_vector_sensor_peripheral.hpp"

namespace micropixel::platform::candis {

// BMI270 on the Dock: acceleration and angular velocity channels. The device is probed
// while the expansion domain is up, so the channels are registered with the Host once
// and start answering when a Dock is mated.
class SensorPeripheral final : public device::SensorPeripheral {
   public:
    static constexpr device::PeripheralChannelId kAcceleration = 1U;
    static constexpr device::PeripheralChannelId kAngularVelocity = 2U;

    ~SensorPeripheral() override;

    // Runs on the caller; the device setup itself runs on the I2C executor. Called again
    // after the Dock was mated: the chip lost its power with it and is initialized and
    // configured from scratch. The polled channels are prepared the first time the chip
    // answers, so a Dock that is mated after boot still gets its sampling timers; a later
    // call starts again the channels that were sampling when the Dock was pulled.
    [[nodiscard]] esp_err_t Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor);
    // Stops both channels and forgets the chip, so that a Dock that is pulled off does
    // not leave queued reads against a device that is no longer powered. The channels an
    // App keeps open stay subscribed and sample again once a Dock is mated back.
    [[nodiscard]] esp_err_t Release();

    [[nodiscard]] bool HasPendingSampling() const { return resumable_.HasPendingSubscriptions(); }
    void RetryPendingSampling() { resumable_.Resume(); }

    [[nodiscard]] bool acceleration_available() const { return acceleration_.available(); }
    [[nodiscard]] bool angular_velocity_available() const { return angular_velocity_.available(); }
    [[nodiscard]] int32_t GetInfo(device::PeripheralChannelId channel,
                                  micropixel_sensor_info_t& info_out) const override;
    [[nodiscard]] int32_t Start(device::PeripheralChannelId channel, uint32_t interval_us) override;
    [[nodiscard]] int32_t Read(device::PeripheralChannelId channel, device::SensorValues& values_out) override;
    void Stop(device::PeripheralChannelId channel) override;

   private:
    buses::I2cExecutor* executor_{};
    drivers::Bmi270 inertial_{board::kInertialAddress};
    drivers::Bmi270Vector acceleration_{inertial_, drivers::Bmi270::Kind::kAcceleration};
    drivers::Bmi270Vector angular_velocity_{inertial_, drivers::Bmi270::Kind::kAngularVelocity};
    std::array<sensors::PolledVectorSensorPeripheral::Channel, 2U> channels_{{
        {kAcceleration, MICROPIXEL_SENSOR_ACCELERATION, acceleration_, "candis_accel"},
        {kAngularVelocity, MICROPIXEL_SENSOR_ANGULAR_VELOCITY, angular_velocity_, "candis_gyro"},
    }};
    std::array<ResumableSensorPeripheral::Subscription, 2U> subscriptions_{{{kAcceleration}, {kAngularVelocity}}};
    sensors::PolledVectorSensorPeripheral peripheral_{
        channels_, "candis_sensors", sensors::PolledVectorSensorPeripheral::MissingTimer::kRetryOnStart};
    // Over peripheral_: the App's handles outlive the Dock, so what they left sampling is
    // started again when a Dock is mated back.
    ResumableSensorPeripheral resumable_{peripheral_, subscriptions_};
    // Set once the polled channels are prepared; a later Initialize() only re-adopts the chip.
    bool release_pending_{};
    bool peripheral_ready_{};
};

}  // namespace micropixel::platform::candis
