// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#include "platform/boards/wio_tracker_l2/battery_peripheral.hpp"

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/boards/wio_tracker_l2/board_config.hpp"
#include "platform/boards/wio_tracker_l2/board_hardware.hpp"
#include "platform/buses/i2c_executor.hpp"

namespace micropixel::platform::wio_tracker_l2 {
namespace {

constexpr char kTag[] = "wio_l2_battery";

// ADS1115 register map (16-bit registers, big-endian on the wire).
constexpr uint8_t kRegisterConversion = 0x00U;
constexpr uint8_t kRegisterConfig = 0x01U;
// Single-shot, AIN0 vs GND (MUX 100), ±4.096 V (PGA 001), 128 SPS.
constexpr uint16_t kConfigSingleShotAin0 = 0x8000U     // OS: start conversion
                                           | 0x4000U   // MUX: AIN0 - GND
                                           | 0x0200U   // PGA: ±4.096 V
                                           | 0x0100U   // mode: single-shot
                                           | 0x0080U;  // DR: 128 SPS
constexpr int64_t kConversionWaitUs = 10000;
// Full-scale count for a 16-bit two's-complement conversion.
constexpr int32_t kFullScaleCount = 32767;
constexpr int32_t kFullScaleMillivolts = 4096;

// Eight single shots give one averaged level every two seconds.
constexpr uint32_t kSampleCount = 8U;
constexpr uint64_t kRefreshIntervalUs = 2U * 1000U * 1000U;

constexpr uint32_t kMinimumPackMillivolts = 2000U;
constexpr uint32_t kMaximumPackMillivolts = 4400U;

// The Watcher board's vendor curve for a 1S Li-ion pack: 0 % at about
// 3.4 V, 100 % at 4.2 V, monotonic across that range. All arithmetic stays
// integer with 64-bit intermediates.
[[nodiscard]] uint32_t PercentFromPackMillivolts(uint32_t millivolts) {
    const int64_t voltage = static_cast<int64_t>(millivolts);
    const int64_t percent = ((-voltage * voltage) + (9016 * voltage) - 19189000) / 10000;
    if (percent <= 0) {
        return 0U;
    }
    return percent >= 100 ? 100U : static_cast<uint32_t>(percent);
}

}  // namespace

BatteryPeripheral::~BatteryPeripheral() {
    if (refresh_timer_ != nullptr) {
        (void)esp_timer_stop_blocking(refresh_timer_, portMAX_DELAY);
        (void)esp_timer_delete(refresh_timer_);
    }
    if (idle_ != nullptr) {
        // The stopped timer can no longer post. Drain its last queued job
        // before releasing the ADC handle.
        (void)xSemaphoreTake(idle_, portMAX_DELAY);
        vSemaphoreDelete(idle_);
    }
    if (converter_ != nullptr) {
        (void)i2c_master_bus_rm_device(converter_);
    }
}

esp_err_t BatteryPeripheral::Initialize(BoardHardware& hardware, buses::I2cExecutor& executor) {
    executor_ = &executor;

    // The sense rail (expander P15) already came up in the board power
    // sequence; only the converter device remains to attach.
    i2c_device_config_t converter_config{};
    converter_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    converter_config.device_address = board::kAds1115Address;
    converter_config.scl_speed_hz = board::kControlI2cClockHz;
    const esp_err_t status = i2c_master_bus_add_device(hardware.I2cBus(), &converter_config, &converter_);
    if (status != ESP_OK) {
        ESP_LOGW(kTag, "attach ADS1115 failed: %s", esp_err_to_name(status));
        return status;
    }

    idle_ = xSemaphoreCreateBinaryStatic(&idle_storage_);
    (void)xSemaphoreGive(idle_);
    esp_timer_create_args_t arguments{};
    arguments.callback = RefreshTimer;
    arguments.arg = this;
    arguments.dispatch_method = ESP_TIMER_TASK;
    arguments.name = "wio_l2_battery";
    arguments.skip_unhandled_events = true;
    ESP_RETURN_ON_ERROR(esp_timer_create(&arguments, &refresh_timer_), kTag, "create sampling timer");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(refresh_timer_, kRefreshIntervalUs / kSampleCount), kTag,
                        "start sampling timer");
    RefreshTimer(this);
    return ESP_OK;
}

device::BatterySnapshot BatteryPeripheral::Snapshot() {
    const uint8_t level = cached_percent_.load();
    return level == kUnavailable ? device::BatterySnapshot{}
                                 : device::BatterySnapshot{.percent = level, .available = true};
}

void BatteryPeripheral::RefreshTimer(void* context) {
    auto& battery = *static_cast<BatteryPeripheral*>(context);
    if (xSemaphoreTake(battery.idle_, 0) == pdTRUE &&
        !battery.executor_->Post(buses::I2cExecutor::Priority::kLow, RefreshEntry, &battery)) {
        (void)xSemaphoreGive(battery.idle_);
    }
}

esp_err_t BatteryPeripheral::RefreshEntry(void* context) {
    auto& battery = *static_cast<BatteryPeripheral*>(context);
    const esp_err_t status = battery.AdvanceConversion();
    if (status != ESP_OK) {
        battery.ready_at_us_ = 0;
        battery.sample_count_ = 0;
        battery.total_sense_millivolts_ = 0;
    }
    (void)xSemaphoreGive(battery.idle_);
    return status;
}

esp_err_t BatteryPeripheral::AdvanceConversion() {
    if (ready_at_us_ != 0) {
        if (esp_timer_get_time() < ready_at_us_) {
            return ESP_OK;
        }
        uint8_t bytes[2]{};
        const esp_err_t status =
            i2c_master_transmit_receive(converter_, &kRegisterConversion, 1, bytes, sizeof(bytes), 10);
        if (status != ESP_OK) {
            return status;
        }
        const int16_t raw = static_cast<int16_t>((static_cast<uint16_t>(bytes[0]) << 8) | bytes[1]);
        if (raw <= 0) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        total_sense_millivolts_ += static_cast<uint32_t>(raw * kFullScaleMillivolts / kFullScaleCount);
        if (++sample_count_ == kSampleCount) {
            PublishAverage();
            sample_count_ = 0;
            total_sense_millivolts_ = 0;
        }
    }

    // Leave the ADC converting while the executor handles touch and other jobs.
    const uint8_t config[] = {kRegisterConfig, static_cast<uint8_t>(kConfigSingleShotAin0 >> 8),
                              static_cast<uint8_t>(kConfigSingleShotAin0 & 0xff)};
    const esp_err_t status = i2c_master_transmit(converter_, config, sizeof(config), 10);
    if (status == ESP_OK) {
        ready_at_us_ = esp_timer_get_time() + kConversionWaitUs;
    }
    return status;
}

void BatteryPeripheral::PublishAverage() {
    const uint32_t pack = static_cast<uint32_t>((total_sense_millivolts_ / kSampleCount) * board::kBatteryVoltageRatio);
    if (pack < kMinimumPackMillivolts || pack > kMaximumPackMillivolts) {
        return;
    }
    const auto level = static_cast<uint8_t>(PercentFromPackMillivolts(pack));
    if (cached_percent_.exchange(level) != level) {
        ESP_LOGI(kTag, "pack=%umV level=%u%%", pack, static_cast<unsigned>(level));
        if (const auto sink = state_change_sink_.load(std::memory_order_acquire)) {
            sink(state_change_context_.load(std::memory_order_acquire));
        }
    }
}

void BatteryPeripheral::SetStateChangeSink(device::BatteryStateChangeSink sink, void* context) {
    if (sink == nullptr) {
        state_change_sink_.store(nullptr, std::memory_order_release);
        state_change_context_.store(nullptr, std::memory_order_release);
        return;
    }
    state_change_context_.store(context, std::memory_order_release);
    state_change_sink_.store(sink, std::memory_order_release);
}

}  // namespace micropixel::platform::wio_tracker_l2
