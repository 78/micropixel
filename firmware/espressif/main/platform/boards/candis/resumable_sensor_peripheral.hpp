// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>
#include <span>

#include "device/contracts/sensors.hpp"
#include "esp_log.h"

namespace micropixel::platform::candis {

// Keeps what an App left sampling when the device behind the channels goes away and
// comes back, as the Dock's IMU does when the Dock is pulled and mated again. The App's
// handles outlive the device: a channel that was started and not stopped is started
// again, at its interval, once the device answers again, so the App reads fresh samples
// through the same handle without changing the interval or reopening the channel.
// Stop() ends a subscription, and so does a Start() that fails: what is remembered is
// exactly what samples.
//
// Borrows the wrapped peripheral and the subscription storage; both must outlive it.
class ResumableSensorPeripheral final : public device::SensorPeripheral {
   public:
    struct Subscription final {
        device::PeripheralChannelId channel;
        std::atomic<bool> active{};
        std::atomic<uint32_t> interval_us{};
    };

    ResumableSensorPeripheral(device::SensorPeripheral& inner, std::span<Subscription> subscriptions)
        : inner_(inner), subscriptions_(subscriptions) {}

    [[nodiscard]] int32_t GetInfo(device::PeripheralChannelId channel,
                                  micropixel_sensor_info_t& info_out) const override {
        return inner_.GetInfo(channel, info_out);
    }

    [[nodiscard]] int32_t Start(device::PeripheralChannelId channel, uint32_t interval_us) override {
        const int32_t status = inner_.Start(channel, interval_us);
        if (Subscription* subscription = Find(channel); subscription != nullptr) {
            subscription->active.store(status == MICROPIXEL_STATUS_OK, std::memory_order_release);
            subscription->interval_us.store(interval_us, std::memory_order_release);
        }
        return status;
    }

    [[nodiscard]] int32_t Read(device::PeripheralChannelId channel, device::SensorValues& values_out) override {
        return inner_.Read(channel, values_out);
    }

    void Stop(device::PeripheralChannelId channel) override {
        inner_.Stop(channel);
        if (Subscription* subscription = Find(channel); subscription != nullptr) {
            subscription->active.store(false, std::memory_order_release);
        }
    }

    // The device behind the channels is going away. Sampling stops as after Stop(),
    // without leaving queued reads against a device that is no longer there; only the
    // subscriptions stay.
    void Detach() {
        for (const Subscription& subscription : subscriptions_) {
            inner_.Stop(subscription.channel);
        }
    }

    // The device answers again: what was sampling when it left samples again.
    void Resume() {
        for (const Subscription& subscription : subscriptions_) {
            if (!subscription.active.load(std::memory_order_acquire)) {
                continue;
            }
            // Started on the wrapped peripheral, not through Start(): a channel that
            // cannot be started keeps its subscription, because the board retries while
            // the device stays and the App never asked for less than it had.
            const int32_t status =
                inner_.Start(subscription.channel, subscription.interval_us.load(std::memory_order_acquire));
            if (status != MICROPIXEL_STATUS_OK) {
                ESP_LOGW(kTag, "channel %u did not resume: %d", static_cast<unsigned>(subscription.channel),
                         static_cast<int>(status));
            }
        }
    }

   private:
    static constexpr char kTag[] = "candis_sensors";

    [[nodiscard]] Subscription* Find(device::PeripheralChannelId channel) {
        for (Subscription& subscription : subscriptions_) {
            if (subscription.channel == channel) {
                return &subscription;
            }
        }
        return nullptr;
    }

    device::SensorPeripheral& inner_;
    std::span<Subscription> subscriptions_;
};

}  // namespace micropixel::platform::candis
