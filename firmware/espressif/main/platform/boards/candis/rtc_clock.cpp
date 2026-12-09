// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/rtc_clock.hpp"

#include <sys/time.h>

#include <cstdio>
#include <ctime>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/buses/i2c_executor.hpp"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_rtc";
// One calendar write costs two control-register writes plus a burst; once a minute keeps
// the RTC within a second of a clock SNTP corrected.
constexpr uint64_t kRefreshIntervalUs = 60U * 1000U * 1000U;
constexpr uint8_t kRtcAddress = 0x32U;

void FormatClock(const drivers::rx8130::Time& time, char* out, size_t size) {
    (void)std::snprintf(out, size, "%04u-%02u-%02u %02u:%02u:%02u UTC", static_cast<unsigned>(time.year),
                        static_cast<unsigned>(time.month), static_cast<unsigned>(time.day),
                        static_cast<unsigned>(time.hour), static_cast<unsigned>(time.minute),
                        static_cast<unsigned>(time.second));
}

}  // namespace

RtcClock::~RtcClock() {
    if (refresh_timer_ != nullptr) {
        (void)esp_timer_stop_blocking(refresh_timer_, portMAX_DELAY);
        (void)esp_timer_delete(refresh_timer_);
    }
}

void RtcClock::Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor) {
    executor_ = &executor;
    if (rtc_.Bind(bus, {kRtcAddress}) != ESP_OK) {
        return;
    }
    // The first sync runs inline so the clock is set before the UI and the network
    // stack come up.
    (void)executor.Invoke(buses::I2cExecutor::Priority::kLow, RefreshEntry, this);
    esp_timer_create_args_t config{};
    config.callback = RefreshTimer;
    config.arg = this;
    config.dispatch_method = ESP_TIMER_TASK;
    config.name = "candis_rtc";
    config.skip_unhandled_events = true;
    if (esp_timer_create(&config, &refresh_timer_) != ESP_OK ||
        esp_timer_start_periodic(refresh_timer_, kRefreshIntervalUs) != ESP_OK) {
        ESP_LOGW(kTag, "periodic RTC refresh unavailable");
    }
}

void RtcClock::RefreshTimer(void* context) {
    auto& clock = *static_cast<RtcClock*>(context);
    if (clock.executor_ == nullptr || clock.refresh_pending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!clock.executor_->Post(buses::I2cExecutor::Priority::kLow, RefreshEntry, &clock)) {
        clock.refresh_pending_.store(false, std::memory_order_release);
    }
}

esp_err_t RtcClock::RefreshEntry(void* context) {
    auto& clock = *static_cast<RtcClock*>(context);
    clock.refresh_pending_.store(false, std::memory_order_release);
    clock.SyncOnWorker();
    return ESP_OK;
}

void RtcClock::SyncOnWorker() {
    drivers::rx8130::Fields fields{};
    // The driver retries a missing or failing RTC with a one second backoff.
    if (rtc_.ReadCalendar(fields) != ESP_OK) {
        return;
    }
    if (!restored_) {
        const bool voltage_loss = rtc_.VoltageLossDetected();
        if (!rtc_.available()) {
            // The flag that says whether this calendar survived a supply drop could not be
            // read: the driver drops the chip on a failed access, so an unavailable chip
            // means the answer is unknown rather than "no supply drop". Adopting the
            // calendar now would set the system clock from a value of unknown validity, and
            // restored_ would keep every later refresh from asking again. Nothing is
            // restored and nothing is written; the next refresh reads the flag again.
            ESP_LOGW(kTag,
                     "the RTC voltage-loss flag could not be read; the calendar stays untrusted until the "
                     "next refresh");
            return;
        }
        restored_ = true;
        if (voltage_loss) {
            ESP_LOGW(kTag,
                     "the RTC calendar is untrusted after a supply drop; it is rewritten once the system "
                     "clock is trustworthy");
        } else {
            RestoreSystemClock(fields);
        }
    }
    PersistSystemClock();
}

void RtcClock::RestoreSystemClock(const drivers::rx8130::Fields& fields) {
    drivers::rx8130::Time rtc_time{};
    if (!drivers::rx8130::Decode(fields, rtc_time)) {
        ESP_LOGI(kTag, "the RTC calendar is not valid BCD: %02x %02x %02x %02x %02x %02x %02x",
                 static_cast<unsigned>(fields.second), static_cast<unsigned>(fields.minute),
                 static_cast<unsigned>(fields.hour), static_cast<unsigned>(fields.weekday),
                 static_cast<unsigned>(fields.day), static_cast<unsigned>(fields.month),
                 static_cast<unsigned>(fields.year));
        return;
    }
    char text[kClockTextSize] = {};
    FormatClock(rtc_time, text, sizeof(text));
    if (!drivers::rx8130::IsPlausible(rtc_time)) {
        ESP_LOGI(kTag, "the RTC holds no usable time yet (reads %s)", text);
        return;
    }
    const timeval value{.tv_sec = static_cast<time_t>(drivers::rx8130::ToEpochSeconds(rtc_time)), .tv_usec = 0};
    if (settimeofday(&value, nullptr) != 0) {
        ESP_LOGW(kTag, "could not set the system clock from the RTC");
        return;
    }
    ESP_LOGI(kTag, "system clock restored from the RTC: %s", text);
}

void RtcClock::PersistSystemClock() {
    drivers::rx8130::Time system_time{};
    if (!drivers::rx8130::FromEpochSeconds(static_cast<int64_t>(time(nullptr)), system_time) ||
        !drivers::rx8130::IsPlausible(system_time)) {
        return;  // The system clock is not trustworthy yet, so it must not win.
    }
    drivers::rx8130::Fields fields{};
    drivers::rx8130::Time rtc_time{};
    if (rtc_.ReadCalendar(fields) == ESP_OK && drivers::rx8130::Decode(fields, rtc_time) &&
        drivers::rx8130::IsPlausible(rtc_time)) {
        const int64_t difference =
            drivers::rx8130::ToEpochSeconds(system_time) - drivers::rx8130::ToEpochSeconds(rtc_time);
        if (difference <= kWriteBackThresholdSeconds && difference >= -kWriteBackThresholdSeconds) {
            (void)rtc_.ClearVoltageLoss();
            return;
        }
    }
    drivers::rx8130::Fields encoded{};
    drivers::rx8130::Encode(system_time, encoded);
    if (rtc_.WriteCalendar(encoded) != ESP_OK) {
        return;
    }
    char text[kClockTextSize] = {};
    FormatClock(system_time, text, sizeof(text));
    ESP_LOGI(kTag, "RTC updated from the system clock: %s", text);
    (void)rtc_.ClearVoltageLoss();
}

}  // namespace micropixel::platform::candis
