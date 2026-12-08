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

// ADS1115 raw-register sampling, no driver component: write a single-shot
// conversion request to the config register, wait one conversion period,
// read the conversion register, scale by the ±4.096 V full-scale range and
// the 1:2 pack divider. The vendor BSP averages the same conversion and
// multiplies by the same 2.0.
namespace micropixel::platform::wio_tracker_l2 {
namespace {

constexpr char kTag[] = "wio_l2_battery";

// ADS1115 register map (16-bit registers, big-endian on the wire).
constexpr uint8_t kRegisterConversion = 0x00U;
constexpr uint8_t kRegisterConfig = 0x01U;
// Single-shot, AIN0 vs GND (MUX 100), ±4.096 V (PGA 001), 128 SPS.
constexpr uint16_t kConfigSingleShotAin0 = 0x8000U  // OS: start conversion
                                            | 0x4000U  // MUX: AIN0 - GND
                                            | 0x0200U  // PGA: ±4.096 V
                                            | 0x0100U  // mode: single-shot
                                            | 0x0080U;  // DR: 128 SPS
constexpr uint32_t kConversionWaitMs = 10U;
// Full-scale count for a 16-bit two's-complement conversion.
constexpr int32_t kFullScaleCount = 32767;
constexpr int32_t kFullScaleMillivolts = 4096;

// Same refresh cadence as the Watcher board: slow-moving pack, quiet bus.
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

    const esp_err_t initial_status = executor.Invoke(buses::I2cExecutor::Priority::kLow, RefreshEntry, this);
    if (initial_status != ESP_OK) {
        ESP_LOGW(kTag, "initial sample failed: %s", esp_err_to_name(initial_status));
    }

    esp_timer_create_args_t arguments{};
    arguments.callback = RefreshTimer;
    arguments.arg = this;
    arguments.dispatch_method = ESP_TIMER_TASK;
    arguments.name = "wio_l2_battery";
    arguments.skip_unhandled_events = true;
    if (esp_timer_create(&arguments, &refresh_timer_) != ESP_OK ||
        esp_timer_start_periodic(refresh_timer_, kRefreshIntervalUs) != ESP_OK) {
        ESP_LOGW(kTag, "periodic refresh unavailable; the level only follows Host polls");
    }
    return ESP_OK;
}

device::BatterySnapshot BatteryPeripheral::Snapshot() {
    if (executor_ == nullptr) {
        return {};
    }
    struct Request final {
        BatteryPeripheral* peripheral;
        device::BatterySnapshot snapshot;
    } request{this, {}};
    // The worker that samples owns the snapshot, so a caller only ever
    // receives a copy the worker produced.
    const esp_err_t status = executor_->Invoke(
        buses::I2cExecutor::Priority::kLow,
        [](void* context) {
            auto& requested = *static_cast<Request*>(context);
            requested.snapshot = requested.peripheral->Sample();
            return ESP_OK;
        },
        &request);
    if (status == ESP_OK) {
        return request.snapshot;
    }
    // The bus is unreachable, so this poll's level is genuinely unknown.
    return {};
}

device::BatterySnapshot BatteryPeripheral::Sample() {
    const device::BatterySnapshot previous = last_snapshot_;
    // The charger STAT line is not routed to the SoC on this board, so the
    // charge state stays unavailable and only the level is published.
    uint32_t millivolts = 0U;
    const bool level_read = ReadPackMillivolts(millivolts) == ESP_OK;
    if (level_read) {
        // A reading inside the pack's range is what makes the level
        // available. A rejected reading leaves the previous level and its
        // availability alone rather than blanking a level that a momentary
        // dip should not erase.
        last_snapshot_.percent = static_cast<uint8_t>(PercentFromPackMillivolts(millivolts));
        last_snapshot_.available = true;
    }
    if (!sample_logged_ || previous.percent != last_snapshot_.percent || previous.available != last_snapshot_.available) {
        ESP_LOGI(kTag, "sample: pack=%umV level=%u%% available=%s%s", millivolts,
                 static_cast<unsigned>(last_snapshot_.percent), last_snapshot_.available ? "yes" : "no",
                 level_read ? "" : " (pack rejected, previous level kept)");
        sample_logged_ = true;
    }
    NotifyIfChanged(previous, last_snapshot_);
    return last_snapshot_;
}

esp_err_t BatteryPeripheral::ReadPackMillivolts(uint32_t& millivolts) {
    if (converter_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t total_sense_millivolts = 0U;
    for (uint32_t sample = 0U; sample < kSampleCount; ++sample) {
        // Kick one single-shot conversion, wait it out, read the result.
        const uint8_t config_bytes[3] = {kRegisterConfig,
                                         static_cast<uint8_t>(kConfigSingleShotAin0 >> 8),
                                         static_cast<uint8_t>(kConfigSingleShotAin0 & 0xFFU)};
        ESP_RETURN_ON_ERROR(i2c_master_transmit(converter_, config_bytes, sizeof(config_bytes), 100), kTag,
                            "start conversion failed");
        vTaskDelay(pdMS_TO_TICKS(kConversionWaitMs));
        uint8_t conversion_bytes[2] = {0, 0};
        ESP_RETURN_ON_ERROR(
            i2c_master_transmit_receive(converter_, &kRegisterConversion, 1U, conversion_bytes, sizeof(conversion_bytes), 100),
            kTag, "read conversion failed");
        const int16_t raw = static_cast<int16_t>((static_cast<uint16_t>(conversion_bytes[0]) << 8) | conversion_bytes[1]);
        if (raw <= 0) {
            // A grounded or unpowered divider reads zero or negative.
            return ESP_ERR_INVALID_RESPONSE;
        }
        const auto sense = static_cast<int32_t>(raw) * kFullScaleMillivolts / kFullScaleCount;
        total_sense_millivolts += static_cast<uint32_t>(sense);
    }
    const uint32_t sense_average = total_sense_millivolts / kSampleCount;
    // Undo the 1:2 pack divider.
    const auto pack = static_cast<uint32_t>(static_cast<float>(sense_average) * board::kBatteryVoltageRatio);
    if (pack < kMinimumPackMillivolts || pack > kMaximumPackMillivolts) {
        if (!range_warned_) {
            ESP_LOGW(kTag, "pack voltage out of range: %umV", pack);
            range_warned_ = true;
        }
        return ESP_ERR_INVALID_RESPONSE;
    }
    range_warned_ = false;
    millivolts = pack;
    return ESP_OK;
}

void BatteryPeripheral::RefreshTimer(void* context) {
    auto* battery = static_cast<BatteryPeripheral*>(context);
    if (battery == nullptr || battery->executor_ == nullptr ||
        battery->refresh_pending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!battery->executor_->Post(buses::I2cExecutor::Priority::kLow, RefreshEntry, battery)) {
        battery->refresh_pending_.store(false, std::memory_order_release);
    }
}

esp_err_t BatteryPeripheral::RefreshEntry(void* context) {
    auto* battery = static_cast<BatteryPeripheral*>(context);
    if (battery == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    battery->refresh_pending_.store(false, std::memory_order_release);
    (void)battery->Sample();
    return ESP_OK;
}

void BatteryPeripheral::NotifyIfChanged(const device::BatterySnapshot& previous,
                                        const device::BatterySnapshot& current) {
    if (previous.percent == current.percent && previous.available == current.available &&
        previous.charging == current.charging && previous.discharging == current.discharging &&
        previous.external_power_connected == current.external_power_connected &&
        previous.charging_available == current.charging_available &&
        previous.external_power_available == current.external_power_available) {
        return;
    }
    device::BatteryStateChangeSink sink = state_change_sink_.load(std::memory_order_acquire);
    if (sink != nullptr) {
        sink(state_change_context_.load(std::memory_order_acquire));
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
