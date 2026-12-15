// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/reterminal-d1001/battery_peripheral.hpp"

#include <algorithm>
#include <array>

#include "driver/gpio.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "platform/boards/reterminal-d1001/board_config.hpp"

namespace micropixel::platform::reterminal_d1001 {
namespace {

constexpr char kTag[] = "d1001_battery";
constexpr adc_unit_t kAdcUnit = ADC_UNIT_1;
constexpr adc_atten_t kAdcAttenuation = ADC_ATTEN_DB_12;
constexpr adc_bitwidth_t kAdcBitWidth = ADC_BITWIDTH_12;
constexpr size_t kAdcSampleCount = 16U;
constexpr size_t kAdcTrimCount = 4U;
constexpr uint32_t kDividerScale = 2U;
constexpr uint64_t kRefreshIntervalUs = 2U * 1000U * 1000U;
constexpr int kProbeTimeoutMs = 50;

// Single-cell Li-ion presence window (millivolts), USB VBUS threshold and
// fuel-gauge current deadband (mA).
constexpr uint32_t kMinimumBatteryMillivolts = 2500U;
constexpr uint32_t kMaximumBatteryMillivolts = 4450U;
constexpr uint32_t kUsbConnectedThresholdMillivolts = 4000U;
constexpr int16_t kCurrentDeadbandMa = 20;
constexpr uint16_t kBq27220BatteryPresentMask = 1U << 3U;
constexpr uint8_t kHysteresisPercent = 2U;

// 21-point discharge curve from Seeed's reTerminal D1001 BSP (0%..100% in 5% steps),
// used when no BQ27220 fuel gauge is fitted on I2C1.
constexpr std::array<uint16_t, 21U> kVoltagePercentTable{{
    3262U, 3390U, 3467U, 3554U, 3619U, 3659U, 3686U, 3710U, 3731U, 3752U, 3774U,
    3797U, 3827U, 3855U, 3880U, 3901U, 3915U, 3934U, 3958U, 3978U, 4047U,
}};
constexpr uint32_t kPercentStep = 5U;

[[nodiscard]] uint8_t PercentForMillivolts(uint32_t millivolts) {
    if (millivolts <= kVoltagePercentTable.front()) {
        return 0U;
    }
    if (millivolts >= kVoltagePercentTable.back()) {
        return 100U;
    }
    for (size_t i = 1U; i < kVoltagePercentTable.size(); ++i) {
        if (millivolts < kVoltagePercentTable[i]) {
            const uint32_t low = kVoltagePercentTable[i - 1U];
            const uint32_t high = kVoltagePercentTable[i];
            const uint32_t span = high > low ? (high - low) : 1U;
            const uint32_t interpolated =
                static_cast<uint32_t>(i - 1U) * kPercentStep + ((millivolts - low) * kPercentStep) / span;
            return static_cast<uint8_t>(std::min<uint32_t>(100U, interpolated));
        }
    }
    return 100U;
}

[[nodiscard]] uint8_t ApplyHysteresis(uint8_t previous, uint8_t target) {
    if (target == 0U || target == 100U) {
        return target;
    }
    const uint8_t delta =
        previous > target ? static_cast<uint8_t>(previous - target) : static_cast<uint8_t>(target - previous);
    return delta >= kHysteresisPercent ? target : previous;
}

}  // namespace

BatteryPeripheral::~BatteryPeripheral() {
    if (refresh_timer_ != nullptr) {
        (void)esp_timer_stop_blocking(refresh_timer_, portMAX_DELAY);
        (void)esp_timer_delete(refresh_timer_);
    }
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    if (battery_cali_ != nullptr) {
        (void)adc_cali_delete_scheme_curve_fitting(battery_cali_);
    }
    if (usb_cali_ != nullptr) {
        (void)adc_cali_delete_scheme_curve_fitting(usb_cali_);
    }
#endif
    if (adc_unit_ != nullptr) {
        (void)adc_oneshot_del_unit(adc_unit_);
    }
}

esp_err_t BatteryPeripheral::Initialize(i2c_master_bus_handle_t system_i2c_bus, buses::I2cExecutor& executor) {
    executor_ = &executor;

    gpio_config_t status_cfg{};
    status_cfg.pin_bit_mask = (1ULL << board::kChargerStatus) | (1ULL << board::kVsysPowerGood);
    status_cfg.mode = GPIO_MODE_INPUT;
    status_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    status_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    status_cfg.intr_type = GPIO_INTR_DISABLE;
    ESP_RETURN_ON_ERROR(gpio_config(&status_cfg), kTag, "configure charger status inputs failed");

    // Detect whether this board carries the TI BQ27220 fuel gauge on system
    // I2C1 (0x55). Probe through the shared system I2C executor.
    use_fuel_gauge_ = false;
    if (system_i2c_bus != nullptr) {
        struct ProbeContext final {
            i2c_master_bus_handle_t bus;
            bool detected;
        } probe{system_i2c_bus, false};
        const esp_err_t probe_invoke = executor.Invoke(
            buses::I2cExecutor::Priority::kLow,
            [](void* context) {
                auto& p = *static_cast<ProbeContext*>(context);
                p.detected = i2c_master_probe(p.bus, board::kFuelGaugeAddress, kProbeTimeoutMs) == ESP_OK;
                return ESP_OK;
            },
            &probe);
        if (probe_invoke == ESP_OK && probe.detected) {
            fuel_gauge_.Bind(system_i2c_bus, nullptr);
            use_fuel_gauge_ = true;
        }
    }

    adc_oneshot_unit_init_cfg_t unit_cfg{};
    unit_cfg.unit_id = kAdcUnit;
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &adc_unit_), kTag, "create ADC1 unit failed");

    adc_oneshot_chan_cfg_t chan_cfg{};
    chan_cfg.atten = kAdcAttenuation;
    chan_cfg.bitwidth = kAdcBitWidth;
    const auto usb_channel = static_cast<adc_channel_t>(board::kUsbInsertAdcChannel);
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(adc_unit_, usb_channel, &chan_cfg), kTag,
                        "configure USB detect ADC channel failed");

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t usb_cali_cfg{};
    usb_cali_cfg.unit_id = kAdcUnit;
    usb_cali_cfg.chan = usb_channel;
    usb_cali_cfg.atten = kAdcAttenuation;
    usb_cali_cfg.bitwidth = kAdcBitWidth;
    if (const esp_err_t status = adc_cali_create_scheme_curve_fitting(&usb_cali_cfg, &usb_cali_); status != ESP_OK) {
        ESP_LOGW(kTag, "USB detect ADC calibration unavailable: %s", esp_err_to_name(status));
        usb_cali_ = nullptr;
    }
#endif

    if (!use_fuel_gauge_) {
        const auto bat_channel = static_cast<adc_channel_t>(board::kBatteryAdcChannel);
        ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(adc_unit_, bat_channel, &chan_cfg), kTag,
                            "configure battery ADC channel failed");
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
        adc_cali_curve_fitting_config_t bat_cali_cfg{};
        bat_cali_cfg.unit_id = kAdcUnit;
        bat_cali_cfg.chan = bat_channel;
        bat_cali_cfg.atten = kAdcAttenuation;
        bat_cali_cfg.bitwidth = kAdcBitWidth;
        if (const esp_err_t status = adc_cali_create_scheme_curve_fitting(&bat_cali_cfg, &battery_cali_);
            status != ESP_OK) {
            ESP_LOGW(kTag, "battery ADC calibration unavailable: %s", esp_err_to_name(status));
            battery_cali_ = nullptr;
        }
#endif
    }

    initialized_ = true;
    const esp_err_t initial_status = executor.Invoke(buses::I2cExecutor::Priority::kLow, RefreshEntry, this);
    if (initial_status != ESP_OK) {
        ESP_LOGW(kTag, "initial battery sample failed: %s", esp_err_to_name(initial_status));
    }

    esp_timer_create_args_t timer_args{};
    timer_args.callback = RefreshTimer;
    timer_args.arg = this;
    timer_args.dispatch_method = ESP_TIMER_TASK;
    timer_args.name = "d1001_battery";
    timer_args.skip_unhandled_events = true;
    if (esp_timer_create(&timer_args, &refresh_timer_) != ESP_OK ||
        esp_timer_start_periodic(refresh_timer_, kRefreshIntervalUs) != ESP_OK) {
        ESP_LOGW(kTag, "periodic battery refresh unavailable");
    }
    return ESP_OK;
}

esp_err_t BatteryPeripheral::ReadDividerMillivolts(adc_channel_t channel, adc_cali_handle_t calibration,
                                                   uint32_t& millivolts_out) const {
    if (adc_unit_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    std::array<int, kAdcSampleCount> samples{};
    for (int& sample : samples) {
        ESP_RETURN_ON_ERROR(adc_oneshot_read(adc_unit_, channel, &sample), kTag, "ADC oneshot read failed");
    }
    std::sort(samples.begin(), samples.end());
    int64_t sum = 0;
    constexpr size_t kKeepCount = kAdcSampleCount - (2U * kAdcTrimCount);
    for (size_t i = kAdcTrimCount; i < kAdcSampleCount - kAdcTrimCount; ++i) {
        sum += samples[i];
    }
    const int avg_raw = static_cast<int>(sum / static_cast<int64_t>(kKeepCount));
    int adc_mv = 0;
    if (calibration != nullptr) {
        ESP_RETURN_ON_ERROR(adc_cali_raw_to_voltage(calibration, avg_raw, &adc_mv), kTag,
                            "ADC raw-to-voltage failed");
    } else {
        adc_mv = (avg_raw * 3100) / 4095;
    }
    millivolts_out = adc_mv > 0 ? static_cast<uint32_t>(adc_mv) * kDividerScale : 0U;
    return ESP_OK;
}

device::BatterySnapshot BatteryPeripheral::Snapshot() {
    if (!initialized_ || executor_ == nullptr) {
        return {};
    }
    struct Request final {
        BatteryPeripheral* peripheral;
        device::BatterySnapshot snapshot;
    } request{this, last_snapshot_};
    const esp_err_t status = executor_->Invoke(
        buses::I2cExecutor::Priority::kLow,
        [](void* context) {
            auto& requested = *static_cast<Request*>(context);
            requested.snapshot = requested.peripheral->RefreshOnWorker();
            return ESP_OK;
        },
        &request);
    return status == ESP_OK ? request.snapshot : last_snapshot_;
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

device::BatterySnapshot BatteryPeripheral::RefreshFromFuelGauge(bool usb_valid, uint32_t usb_mv, bool charger_active) {
    const device::BatterySnapshot previous = last_snapshot_;
    drivers::Bq27220Sample sample{};
    uint8_t soc = 0U;
    const int64_t now_us = esp_timer_get_time();
    if (!fuel_gauge_.Read(sample, now_us) || !fuel_gauge_.ReadStateOfCharge(soc, now_us)) {
        return last_snapshot_;
    }

    const bool battery_present = (sample.battery_status & kBq27220BatteryPresentMask) != 0U &&
                                 sample.voltage_mv >= kMinimumBatteryMillivolts &&
                                 sample.voltage_mv <= kMaximumBatteryMillivolts;
    const bool usb_connected = usb_valid && usb_mv >= kUsbConnectedThresholdMillivolts;
    const bool current_charging = sample.current_ma > kCurrentDeadbandMa;
    const bool current_discharging = sample.current_ma < -kCurrentDeadbandMa;
    const bool charging = battery_present && !sample.full_charged && (current_charging || (usb_connected && charger_active));
    const bool discharging = battery_present && current_discharging && !usb_connected;
    const bool external_power = usb_connected || current_charging || (battery_present && !current_discharging);

    last_snapshot_ = {
        .percent = battery_present ? soc : static_cast<uint8_t>(0U),
        .available = battery_present,
        .charging = charging,
        .discharging = discharging,
        .charging_available = true,
        .external_power_connected = external_power,
        .external_power_available = true,
    };

    if (!sample_logged_ || previous.available != last_snapshot_.available ||
        previous.charging != last_snapshot_.charging || previous.discharging != last_snapshot_.discharging ||
        previous.external_power_connected != last_snapshot_.external_power_connected ||
        last_full_charged_ != sample.full_charged) {
        ESP_LOGI(kTag,
                 "BQ27220: soc=%u%% voltage=%u mV current=%d mA status=0x%04x usb=%lu mV full=%s charging=%s "
                 "discharging=%s ext=%s",
                 static_cast<unsigned>(last_snapshot_.percent), static_cast<unsigned>(sample.voltage_mv),
                 static_cast<int>(sample.current_ma), static_cast<unsigned>(sample.battery_status),
                 static_cast<unsigned long>(usb_mv), sample.full_charged ? "yes" : "no",
                 last_snapshot_.charging ? "yes" : "no", last_snapshot_.discharging ? "yes" : "no",
                 last_snapshot_.external_power_connected ? "yes" : "no");
        sample_logged_ = true;
    }
    last_full_charged_ = sample.full_charged;
    NotifyIfChanged(previous, last_snapshot_);
    return last_snapshot_;
}

device::BatterySnapshot BatteryPeripheral::RefreshFromAdc(bool usb_valid, uint32_t usb_mv, bool charger_active) {
    const device::BatterySnapshot previous = last_snapshot_;
    uint32_t bat_mv = 0U;
    const esp_err_t bat_status =
        ReadDividerMillivolts(static_cast<adc_channel_t>(board::kBatteryAdcChannel), battery_cali_, bat_mv);
    if (bat_status != ESP_OK && !usb_valid) {
        return last_snapshot_;
    }

    uint32_t avg_bat_mv = bat_mv;
    if (bat_status == ESP_OK) {
        battery_history_[history_index_] = bat_mv;
        history_index_ = (history_index_ + 1U) % kAveragingWindow;
        if (history_count_ < kAveragingWindow) {
            ++history_count_;
        }
        uint64_t sum = 0U;
        for (size_t i = 0U; i < history_count_; ++i) {
            sum += battery_history_[i];
        }
        avg_bat_mv = static_cast<uint32_t>(sum / history_count_);
    }

    const bool external_power = usb_valid && usb_mv >= kUsbConnectedThresholdMillivolts;
    const bool battery_present =
        bat_status == ESP_OK && avg_bat_mv >= kMinimumBatteryMillivolts && avg_bat_mv <= kMaximumBatteryMillivolts;

    uint8_t percent = 0U;
    if (battery_present) {
        const uint8_t target = PercentForMillivolts(avg_bat_mv);
        percent = percent_seeded_ ? ApplyHysteresis(previous.percent, target) : target;
        percent_seeded_ = true;
    } else {
        percent_seeded_ = false;
    }

    last_snapshot_ = {
        .percent = percent,
        .available = battery_present,
        .charging = battery_present && external_power && charger_active,
        .discharging = battery_present && !external_power,
        .charging_available = true,
        .external_power_connected = external_power,
        .external_power_available = usb_valid,
    };

    if (!sample_logged_) {
        ESP_LOGI(kTag, "ADC: bat=%lu mV usb=%lu mV chg_pin=%d -> soc=%u%% present=%s charging=%s discharging=%s ext=%s",
                 static_cast<unsigned long>(avg_bat_mv), static_cast<unsigned long>(usb_mv), charger_active ? 0 : 1,
                 static_cast<unsigned>(last_snapshot_.percent), last_snapshot_.available ? "yes" : "no",
                 last_snapshot_.charging ? "yes" : "no", last_snapshot_.discharging ? "yes" : "no",
                 last_snapshot_.external_power_connected ? "yes" : "no");
        sample_logged_ = true;
    } else if (previous.percent != last_snapshot_.percent || previous.available != last_snapshot_.available ||
               previous.charging != last_snapshot_.charging || previous.discharging != last_snapshot_.discharging ||
               previous.external_power_connected != last_snapshot_.external_power_connected) {
        ESP_LOGD(kTag, "ADC update: bat=%lu mV usb=%lu mV -> soc=%u%% present=%s charging=%s discharging=%s ext=%s",
                 static_cast<unsigned long>(avg_bat_mv), static_cast<unsigned long>(usb_mv),
                 static_cast<unsigned>(last_snapshot_.percent), last_snapshot_.available ? "yes" : "no",
                 last_snapshot_.charging ? "yes" : "no", last_snapshot_.discharging ? "yes" : "no",
                 last_snapshot_.external_power_connected ? "yes" : "no");
    }

    NotifyIfChanged(previous, last_snapshot_);
    return last_snapshot_;
}

device::BatterySnapshot BatteryPeripheral::RefreshOnWorker() {
    uint32_t usb_mv = 0U;
    const bool usb_valid =
        ReadDividerMillivolts(static_cast<adc_channel_t>(board::kUsbInsertAdcChannel), usb_cali_, usb_mv) == ESP_OK;
    // GPIO15 (BSP_BAT_CHARGE_STATE) is active low while the charger IC is actively charging.
    const bool charger_active = gpio_get_level(board::kChargerStatus) == 0;
    if (use_fuel_gauge_) {
        return RefreshFromFuelGauge(usb_valid, usb_mv, charger_active);
    }
    return RefreshFromAdc(usb_valid, usb_mv, charger_active);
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
    (void)battery->RefreshOnWorker();
    return ESP_OK;
}

void BatteryPeripheral::NotifyIfChanged(const device::BatterySnapshot& previous,
                                        const device::BatterySnapshot& current) {
    if (previous.percent == current.percent && previous.available == current.available &&
        previous.charging == current.charging && previous.discharging == current.discharging &&
        previous.charging_available == current.charging_available &&
        previous.external_power_connected == current.external_power_connected &&
        previous.external_power_available == current.external_power_available) {
        return;
    }
    device::BatteryStateChangeSink sink = state_change_sink_.load(std::memory_order_acquire);
    if (sink != nullptr) {
        sink(state_change_context_.load(std::memory_order_acquire));
    }
}

}  // namespace micropixel::platform::reterminal_d1001
