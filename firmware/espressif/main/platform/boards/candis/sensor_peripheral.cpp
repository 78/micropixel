// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/sensor_peripheral.hpp"

#include <memory>

#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_sensors";

struct ProbeRequest final {
    drivers::Bmi270* inertial;
    i2c_master_bus_handle_t bus;
    esp_err_t status;
};

}  // namespace

SensorPeripheral::~SensorPeripheral() = default;

esp_err_t SensorPeripheral::Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor) {
    ESP_RETURN_ON_FALSE(bus != nullptr, ESP_ERR_INVALID_ARG, kTag, "no I2C bus for the inertial sensor");
    if (release_pending_) {
        ESP_RETURN_ON_ERROR(Release(), kTag, "release the previous BMI270 handle");
    }
    executor_ = &executor;
    // The Bosch API loads its configuration file over I2C, so the probe runs on the
    // shared worker and no other bus traffic interleaves with it.
    ProbeRequest request{.inertial = &inertial_, .bus = bus, .status = ESP_FAIL};
    const esp_err_t dispatched = executor.Invoke(
        buses::I2cExecutor::Priority::kNormal,
        [](void* context) {
            auto& probe = *static_cast<ProbeRequest*>(context);
            probe.status = probe.inertial->Initialize(probe.bus);
            return ESP_OK;
        },
        &request);
    ESP_RETURN_ON_ERROR(dispatched, kTag, "probe could not run on the I2C executor");
    if (request.status != ESP_OK) {
        // No Dock on the connector, a blank one, or a chip that did not answer: the
        // channels stay registered but report that nothing is behind them.
        ESP_LOGW(kTag, "BMI270 unavailable: %s", esp_err_to_name(request.status));
        return request.status;
    }
    ESP_LOGI(kTag, "BMI270 ready at I2C 0x%02x", board::kInertialAddress);
    // The polled channels need their sampling timers, and the shared peripheral only
    // creates them for drivers that are available when it is prepared. So it is prepared
    // the first time the chip answers, not at boot, when a Dock may be absent; from then
    // on the timers survive a Dock being pulled and the chip re-adopted.
    if (!peripheral_ready_) {
        const esp_err_t prepared = peripheral_.Initialize(executor);
        if (prepared != ESP_OK && prepared != ESP_ERR_INVALID_STATE) {
            ESP_RETURN_ON_ERROR(prepared, kTag, "prepare sensor channels");
        }
        peripheral_ready_ = true;
    }
    resumable_.Resume();
    return ESP_OK;
}

esp_err_t SensorPeripheral::Release() {
    if (executor_ == nullptr) {
        return ESP_OK;
    }
    // Both channels stop first: their sampling jobs borrow the device that is about to be
    // forgotten, and the bus owner forgets it after them. What stays is the subscriptions:
    // the App's handles outlive the Dock, and a Dock that is mated again resumes them.
    resumable_.Detach();
    if (!inertial_.available()) {
        return ESP_OK;
    }
    // The driver object is rebuilt in place on the bus owner: its destructor detaches
    // the I2C device, and the fresh one reports the chip as absent until Initialize()
    // adopts it again. The vector drivers reference the object, not a copy, so they
    // keep working; the shared driver itself needs no release API.
    const esp_err_t status = executor_->Invoke(
        buses::I2cExecutor::Priority::kNormal,
        [](void* context) {
            auto* inertial = static_cast<drivers::Bmi270*>(context);
            std::destroy_at(inertial);
            std::construct_at(inertial, board::kInertialAddress);
            return ESP_OK;
        },
        &inertial_);
    release_pending_ = status != ESP_OK;
    return status;
}

int32_t SensorPeripheral::GetInfo(device::PeripheralChannelId channel, micropixel_sensor_info_t& info_out) const {
    const int32_t status = resumable_.GetInfo(channel, info_out);
    if (status == MICROPIXEL_STATUS_OK) {
        info_out.placement = MICROPIXEL_SENSOR_PLACEMENT_EXTERNAL;
    }
    return status;
}

int32_t SensorPeripheral::Start(device::PeripheralChannelId channel, uint32_t interval_us) {
    return resumable_.Start(channel, interval_us);
}

int32_t SensorPeripheral::Read(device::PeripheralChannelId channel, device::SensorValues& values_out) {
    return resumable_.Read(channel, values_out);
}

void SensorPeripheral::Stop(device::PeripheralChannelId channel) { resumable_.Stop(channel); }

}  // namespace micropixel::platform::candis
