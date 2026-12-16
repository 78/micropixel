// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/reterminal-d1001/rtc_clock.hpp"

#include <sys/time.h>

#include <cstdio>
#include <ctime>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "platform/boards/reterminal-d1001/board_config.hpp"

namespace micropixel::platform::reterminal_d1001 {
namespace {

constexpr char kTag[] = "d1001_rtc";
constexpr uint64_t kRefreshIntervalUs = 60U * 1000U * 1000U;
constexpr int64_t kWriteBackThresholdSeconds = 2;
constexpr size_t kClockTextSize = 32U;

void FormatClock(const drivers::pcf8563::Time& time, char* out, size_t size) {
    (void)snprintf(out, size, "%04u-%02u-%02u %02u:%02u:%02u UTC", static_cast<unsigned>(time.year),
                   static_cast<unsigned>(time.month), static_cast<unsigned>(time.day), static_cast<unsigned>(time.hour),
                   static_cast<unsigned>(time.minute), static_cast<unsigned>(time.second));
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
    const esp_err_t bind_status = rtc_.Bind(bus, {board::kRtcAddress});
    if (bind_status != ESP_OK) {
        ESP_LOGW(kTag, "RTC bind failed: %s", esp_err_to_name(bind_status));
        return;
    }
    // Seed system time inline before UI and network bring-up; periodic write-back
    // afterwards posts to the shared system I2C executor.
    if (executor.Invoke(buses::I2cExecutor::Priority::kLow, RefreshEntry, this) != ESP_OK) {
        ESP_LOGW(kTag, "initial RTC sync could not run");
    }
    esp_timer_create_args_t arguments{};
    arguments.callback = RefreshTimer;
    arguments.arg = this;
    arguments.dispatch_method = ESP_TIMER_TASK;
    arguments.name = "d1001_rtc";
    arguments.skip_unhandled_events = true;
    if (esp_timer_create(&arguments, &refresh_timer_) != ESP_OK ||
        esp_timer_start_periodic(refresh_timer_, kRefreshIntervalUs) != ESP_OK) {
        ESP_LOGW(kTag, "periodic RTC refresh unavailable");
    }
}

void RtcClock::SyncOnWorker() {
    if (!configured_) {
        if (rtc_.Configure() != ESP_OK) {
            return;
        }
        configured_ = true;
        RestoreSystemClock();
    }
    PersistSystemClock();
}

void RtcClock::RestoreSystemClock() {
    drivers::pcf8563::Fields fields{};
    if (rtc_.ReadCalendar(fields) != ESP_OK) {
        return;
    }
    if (drivers::pcf8563::VoltageLow(fields)) {
        ESP_LOGW(kTag,
                 "PCF8563 voltage-low flag set; calendar is untrusted until SNTP or the host sets system time");
        return;
    }
    drivers::pcf8563::Time rtc_time{};
    if (!drivers::pcf8563::Decode(fields, rtc_time)) {
        ESP_LOGI(kTag, "PCF8563 calendar holds invalid BCD: %02x %02x %02x %02x %02x %02x %02x",
                 static_cast<unsigned>(fields.vl_second), static_cast<unsigned>(fields.minute),
                 static_cast<unsigned>(fields.hour), static_cast<unsigned>(fields.day),
                 static_cast<unsigned>(fields.weekday), static_cast<unsigned>(fields.century_month),
                 static_cast<unsigned>(fields.year));
        return;
    }
    if (!drivers::pcf8563::IsPlausible(rtc_time)) {
        char pending[kClockTextSize] = {};
        FormatClock(rtc_time, pending, sizeof(pending));
        ESP_LOGI(kTag, "PCF8563 holds no usable time yet (reads %s)", pending);
        return;
    }
    const timeval value{
        .tv_sec = static_cast<time_t>(drivers::pcf8563::ToEpochSeconds(rtc_time)),
        .tv_usec = 0,
    };
    if (settimeofday(&value, nullptr) != 0) {
        ESP_LOGW(kTag, "could not set the system clock from PCF8563");
        return;
    }
    char text[kClockTextSize] = {};
    FormatClock(rtc_time, text, sizeof(text));
    ESP_LOGI(kTag, "system clock restored from PCF8563: %s", text);
}

void RtcClock::PersistSystemClock() {
    drivers::pcf8563::Time system_time{};
    if (!drivers::pcf8563::FromEpochSeconds(static_cast<int64_t>(time(nullptr)), system_time) ||
        !drivers::pcf8563::IsPlausible(system_time)) {
        return;
    }
    drivers::pcf8563::Fields fields{};
    drivers::pcf8563::Time rtc_time{};
    const bool read_ok = rtc_.ReadCalendar(fields) == ESP_OK;
    const bool rtc_trusted = read_ok && !drivers::pcf8563::VoltageLow(fields) &&
                             drivers::pcf8563::Decode(fields, rtc_time) && drivers::pcf8563::IsPlausible(rtc_time);
    if (rtc_trusted) {
        const int64_t difference =
            drivers::pcf8563::ToEpochSeconds(system_time) - drivers::pcf8563::ToEpochSeconds(rtc_time);
        if (difference <= kWriteBackThresholdSeconds && difference >= -kWriteBackThresholdSeconds) {
            char text[kClockTextSize] = {};
            FormatClock(rtc_time, text, sizeof(text));
            ESP_LOGD(kTag, "PCF8563 matches system clock (%+lld s): %s", static_cast<long long>(difference), text);
            return;
        }
    }
    drivers::pcf8563::Fields encoded{};
    drivers::pcf8563::Encode(system_time, encoded);
    if (rtc_.WriteCalendar(encoded) != ESP_OK) {
        return;
    }
    char text[kClockTextSize] = {};
    FormatClock(system_time, text, sizeof(text));
    ESP_LOGI(kTag, "PCF8563 updated from system clock: %s", text);
}

void RtcClock::RefreshTimer(void* context) {
    auto* clock = static_cast<RtcClock*>(context);
    if (clock == nullptr || clock->executor_ == nullptr ||
        clock->refresh_pending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!clock->executor_->Post(buses::I2cExecutor::Priority::kLow, RefreshEntry, clock)) {
        clock->refresh_pending_.store(false, std::memory_order_release);
    }
}

esp_err_t RtcClock::RefreshEntry(void* context) {
    auto* clock = static_cast<RtcClock*>(context);
    if (clock == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    clock->refresh_pending_.store(false, std::memory_order_release);
    clock->SyncOnWorker();
    return ESP_OK;
}

}  // namespace micropixel::platform::reterminal_d1001
