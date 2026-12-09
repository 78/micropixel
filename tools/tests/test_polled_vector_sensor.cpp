// SPDX-License-Identifier: Apache-2.0
#include <array>
#include <cassert>
#include <cstdio>
#include <string_view>

#include "device/device_services.hpp"
#include "platform/boards/candis/resumable_sensor_peripheral.hpp"
#include "platform/sensors/polled_inertial_sensor_peripheral.hpp"
#include "platform/sensors/polled_vector_sensor_peripheral.hpp"
#include "runtime/services/sensor_service.hpp"
#include "runtime/services/timer_service.hpp"

namespace {
using micropixel::device::SensorValues;
using micropixel::platform::buses::I2cExecutor;
using micropixel::platform::candis::ResumableSensorPeripheral;
using micropixel::platform::sensors::PolledVectorSensorPeripheral;

class Driver final : public micropixel::platform::drivers::VectorSensor {
   public:
    explicit Driver(I2cExecutor& executor) : executor_(executor) {}
    esp_err_t Initialize(i2c_master_bus_handle_t) override {
        assert(executor_.on_worker);
        ++initializations;
        return ESP_OK;
    }
    esp_err_t Configure(uint32_t interval) override {
        assert(executor_.on_worker);
        configured_interval = interval;
        return configure_status;
    }
    esp_err_t Suspend() override {
        assert(executor_.on_worker);
        ++suspends;
        return ESP_OK;
    }
    esp_err_t Read(float (&values)[3]) override {
        assert(executor_.on_worker);
        ++reads;
        if (timer_during_read != nullptr) {
            const size_t queued = executor_.jobs.size();
            FireSensorTimer(timer_during_read);
            assert(executor_.jobs.size() == queued);
        }
        values[0] = 1.0F;
        values[1] = -2.0F;
        values[2] = 3.0F;
        return read_status;
    }
    bool available() const override { return present; }
    uint32_t min_interval_us() const override { return 10000; }
    bool present{true};
    const char* timer_during_read{};
    uint32_t reads{}, suspends{}, initializations{}, configured_interval{};
    esp_err_t configure_status{ESP_OK}, read_status{ESP_OK};

   private:
    I2cExecutor& executor_;
};

void TestChannelsAndLifecycle() {
    I2cExecutor executor;
    Driver accel(executor), gyro(executor), mag2(executor), mag3(executor);
    // IDs are board-local: channel 2 may represent a magnetometer on Claw4.
    std::array<PolledVectorSensorPeripheral::Channel, 4> channels{{
        {1, MICROPIXEL_SENSOR_ACCELERATION, accel, "accel"},
        {7, MICROPIXEL_SENSOR_ANGULAR_VELOCITY, gyro, "gyro"},
        {2, MICROPIXEL_SENSOR_MAGNETIC_FIELD, mag2, "mag2"},
        {4, MICROPIXEL_SENSOR_MAGNETIC_FIELD, mag3, "mag3"},
    }};
    {
        PolledVectorSensorPeripheral peripheral(channels, "test");
        assert(peripheral.Initialize(executor) == ESP_OK);
        assert(peripheral.Initialize(executor) == ESP_ERR_INVALID_STATE);
        {
            PolledVectorSensorPeripheral duplicate_owner(channels, "test");
            assert(duplicate_owner.Initialize(executor) == ESP_ERR_INVALID_ARG);
        }
        micropixel_sensor_info_t info{};
        assert(peripheral.GetInfo(2, info) == MICROPIXEL_STATUS_OK);
        assert(info.placement == MICROPIXEL_SENSOR_PLACEMENT_BUILT_IN);
        assert(info.kind == MICROPIXEL_SENSOR_MAGNETIC_FIELD && info.value_count == 3);
        assert(info.min_interval_us == 10000 && info.max_interval_us == 60000000);
        assert(info.placement == MICROPIXEL_SENSOR_PLACEMENT_BUILT_IN);
        assert(peripheral.GetInfo(99, info) == MICROPIXEL_STATUS_NOT_FOUND);
        SensorValues values{};
        assert(peripheral.Start(99, 20000) == MICROPIXEL_STATUS_NOT_FOUND);
        assert(peripheral.Read(1, values) == MICROPIXEL_STATUS_WOULD_BLOCK);
        for (auto id : {1U, 7U, 2U, 4U}) assert(peripheral.Start(id, 20000) == MICROPIXEL_STATUS_OK);
        FireSensorTimer("accel");
        FireSensorTimer("accel");
        FireSensorTimer("mag2");
        assert(executor.jobs.size() == 2 && accel.reads == 0 && mag2.reads == 0);
        assert(peripheral.Read(1, values) == MICROPIXEL_STATUS_WOULD_BLOCK);
        accel.timer_during_read = "accel";
        executor.Drain();
        assert(accel.reads == 1 && mag2.reads == 1);
        assert(peripheral.Read(1, values) == MICROPIXEL_STATUS_OK);
        assert(values.values[0] == 1 && values.values[1] == -2 && values.values[2] == 3);
        assert(values.timestamp_us == static_cast<uint64_t>(sensor_time_us));
        assert(peripheral.Read(7, values) == MICROPIXEL_STATUS_WOULD_BLOCK);
        executor.reject_post = true;
        FireSensorTimer("gyro");
        executor.reject_post = false;
        FireSensorTimer("gyro");
        executor.Drain();
        assert(gyro.reads == 1);  // A rejected Post must not leave pending set.
        gyro.read_status = ESP_FAIL;
        FireSensorTimer("gyro");
        executor.Drain();
        assert(peripheral.Read(7, values) == MICROPIXEL_STATUS_INTERNAL);
        FireSensorTimer("accel");
        executor.busy_low_invokes = 1;
        peripheral.Stop(1);
        assert(executor.busy_low_invokes == 0);
        assert(executor.jobs.empty() && accel.reads == 1 && accel.suspends == 1);
        assert(peripheral.Read(1, values) == MICROPIXEL_STATUS_WOULD_BLOCK);
        assert(values.timestamp_us == 0 && values.values[0] == 0);
        FireSensorTimer("mag2");
        assert(peripheral.Start(2, 40000) == MICROPIXEL_STATUS_OK);
        assert(executor.jobs.empty() && mag2.reads == 1 && mag2.configured_interval == 40000);
        assert(peripheral.Read(2, values) == MICROPIXEL_STATUS_WOULD_BLOCK);
        FireSensorTimer("mag3");  // Destruction must drain this before freeing timers/storage.
    }
    assert(executor.jobs.empty() && mag3.reads == 0);
    for (const auto& timer : sensor_timers) assert(!timer.allocated);
}

void TestFailures() {
    I2cExecutor executor;
    Driver driver(executor), absent(executor);
    absent.present = false;
    std::array<PolledVectorSensorPeripheral::Channel, 2> channels{{
        {1, MICROPIXEL_SENSOR_ACCELERATION, driver, "accel"},
        {2, MICROPIXEL_SENSOR_MAGNETIC_FIELD, absent, "absent"},
    }};
    PolledVectorSensorPeripheral peripheral(channels, "test");
    assert(peripheral.Initialize(executor) == ESP_OK);
    assert(peripheral.Start(2, 20000) == MICROPIXEL_STATUS_NOT_FOUND);
    driver.configure_status = ESP_FAIL;
    assert(peripheral.Start(1, 20000) == MICROPIXEL_STATUS_INTERNAL);
    driver.configure_status = ESP_OK;
    executor.reject_invoke = true;
    assert(peripheral.Start(1, 20000) == MICROPIXEL_STATUS_INTERNAL);
    executor.reject_invoke = false;
    fail_timer_start = true;
    assert(peripheral.Start(1, 20000) == MICROPIXEL_STATUS_INTERNAL);
    assert(driver.suspends == 1);
    fail_timer_start = false;
    assert(peripheral.Start(1, 20000) == MICROPIXEL_STATUS_OK);
    FireSensorTimer("accel");
    executor.Drain();
    SensorValues values{};
    assert(peripheral.Read(1, values) == MICROPIXEL_STATUS_OK);
}

void TestTimerFailureAndInvalidChannels() {
    I2cExecutor executor;
    Driver driver(executor);
    std::array<PolledVectorSensorPeripheral::Channel, 1> channel{{
        {1, MICROPIXEL_SENSOR_ACCELERATION, driver, "accel"},
    }};
    {
        PolledVectorSensorPeripheral peripheral(channel, "test", MICROPIXEL_SENSOR_PLACEMENT_EXTERNAL);
        fail_timer_create = true;
        assert(peripheral.Initialize(executor) == ESP_OK);
        micropixel_sensor_info_t info{};
        assert(peripheral.GetInfo(1, info) == MICROPIXEL_STATUS_OK);
        assert(info.placement == MICROPIXEL_SENSOR_PLACEMENT_EXTERNAL);
        assert(peripheral.Start(1, 20000) == MICROPIXEL_STATUS_RESOURCE_EXHAUSTED);
        fail_timer_create = false;
        assert(peripheral.Start(1, 20000) == MICROPIXEL_STATUS_OK);
    }
    std::array<PolledVectorSensorPeripheral::Channel, 2> duplicates{{
        {1, MICROPIXEL_SENSOR_ACCELERATION, driver, "a"},
        {1, MICROPIXEL_SENSOR_MAGNETIC_FIELD, driver, "b"},
    }};
    PolledVectorSensorPeripheral invalid(duplicates, "test");
    assert(invalid.Initialize(executor) == ESP_ERR_INVALID_ARG);
}

// Whether a channel's sampling timer runs.
bool TimerActive(std::string_view name) {
    for (const auto& timer : sensor_timers) {
        if (timer.allocated && timer.active && timer.arguments.name == name) {
            return true;
        }
    }
    return false;
}

// A removable device, as the Dock is for its IMU: the driver leaves with it and is
// adopted again when it is back. What an App left sampling is started again, without the
// App asking for it.
void TestSubscriptionsSurviveARemovableDevice() {
    I2cExecutor executor;
    Driver accel(executor), gyro(executor);
    std::array<PolledVectorSensorPeripheral::Channel, 2> channels{{
        {1, MICROPIXEL_SENSOR_ACCELERATION, accel, "accel"},
        {2, MICROPIXEL_SENSOR_ANGULAR_VELOCITY, gyro, "gyro"},
    }};
    PolledVectorSensorPeripheral inner(channels, "test", MICROPIXEL_SENSOR_PLACEMENT_EXTERNAL);
    std::array<ResumableSensorPeripheral::Subscription, 2> subscriptions{{{1U}, {2U}}};
    ResumableSensorPeripheral peripheral(inner, subscriptions);
    assert(inner.Initialize(executor) == ESP_OK);
    SensorValues values{};
    assert(peripheral.Start(1, 20000) == MICROPIXEL_STATUS_OK);
    assert(peripheral.Start(2, 50000) == MICROPIXEL_STATUS_OK);
    FireSensorTimer("accel");
    executor.Drain();
    assert(accel.reads == 1 && peripheral.Read(1, values) == MICROPIXEL_STATUS_OK);

    // The App closes the gyroscope before the device leaves: it must not come back.
    peripheral.Stop(2);
    assert(gyro.suspends == 1);

    // The device is pulled: sampling stops, while the subscription of the channel that
    // stayed open is kept.
    peripheral.Detach();
    assert(executor.jobs.empty() && accel.suspends == 1);
    assert(peripheral.Read(1, values) == MICROPIXEL_STATUS_WOULD_BLOCK);
    accel.present = false;
    gyro.present = false;
    assert(peripheral.Read(1, values) == MICROPIXEL_STATUS_NOT_FOUND);

    // A Resume() while the device is still gone keeps the subscription instead of
    // dropping it.
    peripheral.Resume();
    accel.present = true;
    gyro.present = true;
    // It is back: the open channel samples at the interval it was started at, and nobody
    // had to start it again.
    peripheral.Resume();
    assert(accel.configured_interval == 20000);
    assert(TimerActive("accel"));
    FireSensorTimer("accel");
    executor.Drain();
    assert(accel.reads == 2);
    assert(peripheral.Read(1, values) == MICROPIXEL_STATUS_OK);
    assert(values.values[0] == 1 && values.values[1] == -2 && values.values[2] == 3);
    // The closed channel stayed closed.
    assert(!TimerActive("gyro"));
    // A repeated Resume() starts the same channel at the same interval and suspends nothing.
    peripheral.Resume();
    assert(accel.suspends == 1 && accel.configured_interval == 20000);
}

constexpr micropixel_device_id_t kDevice = 42U;

// What a board publishes over one polled channel, the way the Host sees it.
class ChannelSensors final : public micropixel::device::Sensors {
   public:
    ChannelSensors(micropixel::device::SensorPeripheral& peripheral, micropixel_device_id_t device,
                   micropixel::device::PeripheralChannelId channel)
        : peripheral_(peripheral), device_(device), channel_(channel) {}

    [[nodiscard]] int32_t GetInfo(micropixel_device_id_t device, micropixel_sensor_info_t& info) const override {
        return device == device_ ? peripheral_.GetInfo(channel_, info) : MICROPIXEL_STATUS_NOT_FOUND;
    }
    [[nodiscard]] int32_t Start(micropixel_device_id_t device, uint32_t interval_us) override {
        return device == device_ ? peripheral_.Start(channel_, interval_us) : MICROPIXEL_STATUS_NOT_FOUND;
    }
    [[nodiscard]] int32_t Read(micropixel_device_id_t device, micropixel::device::SensorValues& values_out) override {
        return device == device_ ? peripheral_.Read(channel_, values_out) : MICROPIXEL_STATUS_NOT_FOUND;
    }
    void StopSampling(micropixel_device_id_t device) override {
        if (device == device_) {
            peripheral_.Stop(channel_);
        }
    }

   private:
    micropixel::device::SensorPeripheral& peripheral_;
    micropixel_device_id_t device_;
    micropixel::device::PeripheralChannelId channel_;
};

// The same at the level the App sees: one handle, kept open through the removal and the
// reinsertion of the device, reads a fresh sample on the other side.
void TestOpenHandleSurvivesARemovableDevice() {
    I2cExecutor executor;
    Driver accel(executor);
    std::array<PolledVectorSensorPeripheral::Channel, 1> channels{{
        {1, MICROPIXEL_SENSOR_ACCELERATION, accel, "accel"},
    }};
    PolledVectorSensorPeripheral inner(channels, "test", MICROPIXEL_SENSOR_PLACEMENT_EXTERNAL);
    std::array<ResumableSensorPeripheral::Subscription, 1> subscriptions{{{1U}}};
    ResumableSensorPeripheral peripheral(inner, subscriptions);
    assert(inner.Initialize(executor) == ESP_OK);
    ChannelSensors backend(peripheral, kDevice, 1U);
    micropixel::device::SensorsService devices{backend};
    micropixel::runtime::TimerService clock;
    micropixel::runtime::SensorService service{devices, clock};
    assert(service.valid());

    const auto opened = service.Open(kDevice, MICROPIXEL_SENSOR_ACCELERATION);
    assert(opened.has_value());
    const micropixel_sensor_handle_t handle = opened->sensor_handle;
    FireSensorTimer("accel");
    executor.Drain();
    const auto sample = service.Read(handle);
    assert(sample.has_value() && sample->values[0] == 1.0F);

    // The device is pulled while the App keeps its handle open.
    peripheral.Detach();
    accel.present = false;
    const auto missing = service.Read(handle);
    assert(!missing.has_value() && missing.error().status == MICROPIXEL_STATUS_NOT_FOUND);

    // It is back, and the same handle is served a fresh sample without being reopened.
    accel.present = true;
    peripheral.Resume();
    assert(TimerActive("accel"));
    FireSensorTimer("accel");
    executor.Drain();
    const auto resumed = service.Read(handle);
    assert(resumed.has_value() && resumed->values[0] == 1.0F && accel.reads == 2);
    assert(service.Release(handle).has_value());
}

void TestInertialAdapter() {
    I2cExecutor executor;
    Driver accel(executor), gyro(executor);
    micropixel::platform::sensors::PolledInertialSensorPeripheral peripheral(accel, gyro,
                                                                             {"test", "IMU", "accel", "gyro"});
    peripheral.Initialize(reinterpret_cast<void*>(1), executor);
    assert(accel.initializations == 1 && gyro.initializations == 0);
    assert(peripheral.Start(2, 20000) == MICROPIXEL_STATUS_OK);
    FireSensorTimer("gyro");
    executor.Drain();
    assert(gyro.reads == 1);
}
}  // namespace

int main() {
    TestChannelsAndLifecycle();
    TestFailures();
    TestTimerFailureAndInvalidChannels();
    TestSubscriptionsSurviveARemovableDevice();
    TestOpenHandleSurvivesARemovableDevice();
    TestInertialAdapter();
    std::puts("Polled vector sensor tests passed.");
}
