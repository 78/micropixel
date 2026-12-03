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

struct SampleRequest final {
    drivers::Bmi270* inertial;
    esp_err_t status;
    float acceleration[3];
    float angular_velocity[3];
};

// The startup sample runs the sensors at 50 Hz for a quarter of a second.
constexpr uint32_t kSampleIntervalUs = 20000U;
constexpr uint32_t kSampleCount = 4U;
constexpr uint32_t kSampleSpacingMs = 25U;

esp_err_t ConfigureSamples(void* context) {
    auto& request = *static_cast<SampleRequest*>(context);
    request.status = request.inertial->Configure(drivers::Bmi270::Kind::kAcceleration, kSampleIntervalUs);
    if (request.status == ESP_OK) {
        request.status = request.inertial->Configure(drivers::Bmi270::Kind::kAngularVelocity, kSampleIntervalUs);
    }
    return ESP_OK;
}

esp_err_t ReadSample(void* context) {
    auto& request = *static_cast<SampleRequest*>(context);
    request.status = request.inertial->Read(drivers::Bmi270::Kind::kAcceleration, request.acceleration);
    if (request.status == ESP_OK) {
        request.status = request.inertial->Read(drivers::Bmi270::Kind::kAngularVelocity, request.angular_velocity);
    }
    return ESP_OK;
}

esp_err_t SuspendSamples(void* context) {
    auto& request = *static_cast<SampleRequest*>(context);
    esp_err_t status = request.inertial->Suspend(drivers::Bmi270::Kind::kAcceleration);
    if (status == ESP_OK) {
        status = request.inertial->Suspend(drivers::Bmi270::Kind::kAngularVelocity);
    }
    return status;
}

}  // namespace

SensorPeripheral::~SensorPeripheral() = default;

esp_err_t SensorPeripheral::Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor) {
    ESP_RETURN_ON_FALSE(bus != nullptr, ESP_ERR_INVALID_ARG, kTag, "no I2C bus for the inertial sensor");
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
    } else {
        ESP_LOGI(kTag, "BMI270 ready at I2C 0x%02x", board::kInertialAddress);
    }
    // The polled channels need their sampling timers, and the shared peripheral only
    // creates them for drivers that are available when it is prepared. So it is prepared
    // the first time the chip answers, not at boot, when a Dock may be absent; from then
    // on the timers survive a Dock being pulled and the chip re-adopted.
    if (!peripheral_ready_ && request.status == ESP_OK) {
        const esp_err_t prepared = peripheral_.Initialize(executor);
        if (prepared != ESP_OK && prepared != ESP_ERR_INVALID_STATE) {
            ESP_RETURN_ON_ERROR(prepared, kTag, "prepare sensor channels");
        }
        peripheral_ready_ = true;
    }
    return request.status;
}

void SensorPeripheral::Release() {
    if (executor_ == nullptr) {
        return;
    }
    // Both channels stop first: their sampling jobs borrow the device that is about to
    // be forgotten, and the bus owner forgets it after them.
    Stop(kAcceleration);
    Stop(kAngularVelocity);
    if (!inertial_.available()) {
        return;
    }
    // The driver object is rebuilt in place on the bus owner: its destructor detaches
    // the I2C device, and the fresh one reports the chip as absent until Initialize()
    // adopts it again. The vector drivers reference the object, not a copy, so they
    // keep working; the shared driver itself needs no release API.
    (void)executor_->Invoke(
        buses::I2cExecutor::Priority::kNormal,
        [](void* context) {
            auto* inertial = static_cast<drivers::Bmi270*>(context);
            std::destroy_at(inertial);
            std::construct_at(inertial, board::kInertialAddress);
            return ESP_OK;
        },
        &inertial_);
}

void SensorPeripheral::LogStartupSample() {
    if (executor_ == nullptr || !inertial_.available()) {
        return;
    }
    SampleRequest request{.inertial = &inertial_, .status = ESP_FAIL, .acceleration = {}, .angular_velocity = {}};
    const bool configured =
        executor_->Invoke(buses::I2cExecutor::Priority::kNormal, ConfigureSamples, &request) == ESP_OK &&
        request.status == ESP_OK;
    if (!configured) {
        ESP_LOGW(kTag, "startup sample unavailable: %s", esp_err_to_name(request.status));
        return;
    }
    for (uint32_t index = 0U; index < kSampleCount; ++index) {
        vTaskDelay(pdMS_TO_TICKS(kSampleSpacingMs));
        request.status = ESP_FAIL;
        if (executor_->Invoke(buses::I2cExecutor::Priority::kNormal, ReadSample, &request) != ESP_OK ||
            request.status != ESP_OK) {
            ESP_LOGW(kTag, "startup sample %u unreadable: %s", static_cast<unsigned>(index + 1U),
                     esp_err_to_name(request.status));
            break;
        }
        // At rest one acceleration axis is close to 9.8 m/s^2 and the rates are near zero.
        ESP_LOGI(kTag, "startup sample %u/%u: acc=(%.3f, %.3f, %.3f) m/s2 gyro=(%.3f, %.3f, %.3f) rad/s",
                 static_cast<unsigned>(index + 1U), static_cast<unsigned>(kSampleCount), request.acceleration[0],
                 request.acceleration[1], request.acceleration[2], request.angular_velocity[0],
                 request.angular_velocity[1], request.angular_velocity[2]);
    }
    (void)executor_->Invoke(buses::I2cExecutor::Priority::kNormal, SuspendSamples, &request);
}

int32_t SensorPeripheral::GetInfo(device::PeripheralChannelId channel, micropixel_sensor_info_t& info_out) const {
    return peripheral_.GetInfo(channel, info_out);
}

int32_t SensorPeripheral::Start(device::PeripheralChannelId channel, uint32_t interval_us) {
    return peripheral_.Start(channel, interval_us);
}

int32_t SensorPeripheral::Read(device::PeripheralChannelId channel, device::SensorValues& values_out) {
    return peripheral_.Read(channel, values_out);
}

void SensorPeripheral::Stop(device::PeripheralChannelId channel) { peripheral_.Stop(channel); }

}  // namespace micropixel::platform::candis
