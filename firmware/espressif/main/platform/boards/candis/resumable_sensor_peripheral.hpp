// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <span>

#include "device/contracts/sensors.hpp"
#include "esp_log.h"

namespace micropixel::platform::candis {

// Keeps what an App left sampling when the device behind the channels goes away and
// comes back, as the Dock's IMU does when the Dock is pulled and mated again. The App's
// handles outlive the device: a channel that was started and not stopped is started
// again, at its interval, once the device answers again, so the App reads fresh samples
// through the same handle without changing the interval or reopening the channel.
// Stop() ends a subscription. A failed interval change keeps the last successful
// interval, just as SensorService keeps it for the open handle.
//
// Borrows the wrapped peripheral and the subscription storage; both must outlive it.
class ResumableSensorPeripheral final : public device::SensorPeripheral {
   public:
    struct Subscription final {
        device::PeripheralChannelId channel;
        uint32_t interval_us{};
        bool pending{};
    };

    ResumableSensorPeripheral(device::SensorPeripheral& inner, std::span<Subscription> subscriptions)
        : inner_(inner), subscriptions_(subscriptions) {}

    [[nodiscard]] int32_t GetInfo(device::PeripheralChannelId channel,
                                  micropixel_sensor_info_t& info_out) const override {
        std::lock_guard lock(mutex_);
        if (!attached_) {
            return MICROPIXEL_STATUS_NOT_FOUND;
        }
        return inner_.GetInfo(channel, info_out);
    }

    [[nodiscard]] int32_t Start(device::PeripheralChannelId channel, uint32_t interval_us) override {
        std::lock_guard lock(mutex_);
        Subscription* subscription = Find(channel);
        if (!attached_ || subscription == nullptr) {
            return MICROPIXEL_STATUS_NOT_FOUND;
        }
        const int32_t status = inner_.Start(channel, interval_us);
        if (status == MICROPIXEL_STATUS_OK) {
            subscription->interval_us = interval_us;
        }
        // A failed reconfiguration may have stopped the previous timer.
        subscription->pending = status != MICROPIXEL_STATUS_OK && subscription->interval_us != 0U;
        return status;
    }

    [[nodiscard]] int32_t Read(device::PeripheralChannelId channel, device::SensorValues& values_out) override {
        std::lock_guard lock(mutex_);
        if (!attached_) {
            values_out = {};
            return MICROPIXEL_STATUS_NOT_FOUND;
        }
        return inner_.Read(channel, values_out);
    }

    void Stop(device::PeripheralChannelId channel) override {
        std::lock_guard lock(mutex_);
        if (Subscription* subscription = Find(channel); subscription != nullptr) {
            if (attached_) {
                inner_.Stop(channel);
            }
            subscription->interval_us = 0U;
            subscription->pending = false;
        }
    }

    // The device behind the channels is going away. Sampling stops as after Stop(),
    // without leaving queued reads against a device that is no longer there; only the
    // subscriptions stay.
    void Detach() {
        std::lock_guard lock(mutex_);
        if (!attached_) {
            return;
        }
        attached_ = false;
        for (Subscription& subscription : subscriptions_) {
            inner_.Stop(subscription.channel);
            subscription.pending = subscription.interval_us != 0U;
        }
    }

    // The device answers again: what was sampling when it left samples again.
    void Resume() {
        std::lock_guard lock(mutex_);
        attached_ = true;
        for (Subscription& subscription : subscriptions_) {
            if (!subscription.pending) {
                continue;
            }
            const int32_t status = inner_.Start(subscription.channel, subscription.interval_us);
            subscription.pending = status != MICROPIXEL_STATUS_OK;
            if (subscription.pending) {
                ESP_LOGW(kTag, "channel %u did not resume: %d", static_cast<unsigned>(subscription.channel),
                         static_cast<int>(status));
            }
        }
    }

    [[nodiscard]] bool HasPendingSubscriptions() const {
        std::lock_guard lock(mutex_);
        return std::ranges::any_of(subscriptions_, &Subscription::pending);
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
    // Also guards entry to the borrowed driver while the Dock changes.
    mutable std::mutex mutex_;
    bool attached_{};
};

}  // namespace micropixel::platform::candis
