// SPDX-License-Identifier: Apache-2.0
#include "platform/drivers/rtc/pcf8563.hpp"

#include "esp_log.h"
#include "esp_timer.h"

namespace micropixel::platform::drivers {
namespace {

constexpr char kTag[] = "pcf8563";
constexpr uint32_t kI2cSpeedHz = 400'000U;
constexpr int kTimeoutMs = 50;
constexpr int64_t kProbeRetryUs = 1'000'000;

constexpr uint8_t kRegisterControl1 = 0x00U;
constexpr uint8_t kRegisterControl2 = 0x01U;
constexpr uint8_t kRegisterVlSeconds = 0x02U;
// Control_status_1 bit 5 stops the RTC source clock during calendar writes.
constexpr uint8_t kControl1Stop = 1U << 5U;

}  // namespace

Pcf8563::~Pcf8563() {
    if (device_ != nullptr) {
        (void)i2c_master_bus_rm_device(device_);
    }
}

esp_err_t Pcf8563::Bind(i2c_master_bus_handle_t bus, Pcf8563Config config) {
    if (bus == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    bus_ = bus;
    config_ = config;
    return ESP_OK;
}

bool Pcf8563::Prepare() {
    if (device_ != nullptr) {
        return true;
    }
    const int64_t now_us = esp_timer_get_time();
    if (bus_ == nullptr || now_us < next_probe_us_) {
        return false;
    }
    if (i2c_master_probe(bus_, config_.address, kTimeoutMs) != ESP_OK) {
        next_probe_us_ = now_us + kProbeRetryUs;
        if (!probe_logged_) {
            ESP_LOGW(kTag, "no PCF8563 at 0x%02x", config_.address);
            probe_logged_ = true;
        }
        return false;
    }
    i2c_device_config_t device_config{};
    device_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    device_config.device_address = config_.address;
    device_config.scl_speed_hz = kI2cSpeedHz;
    if (i2c_master_bus_add_device(bus_, &device_config, &device_) != ESP_OK) {
        device_ = nullptr;
        next_probe_us_ = now_us + kProbeRetryUs;
        return false;
    }
    return true;
}

void Pcf8563::Drop(const char* operation, esp_err_t status) {
    ESP_LOGW(kTag, "%s failed: %s", operation, esp_err_to_name(status));
    if (device_ != nullptr) {
        (void)i2c_master_bus_rm_device(device_);
        device_ = nullptr;
    }
    next_probe_us_ = esp_timer_get_time() + kProbeRetryUs;
}

esp_err_t Pcf8563::ReadRegisters(uint8_t address, uint8_t* out, size_t size) {
    if (out == nullptr || size == 0U || !Prepare()) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(device_, &address, sizeof(address), out, size, kTimeoutMs);
}

esp_err_t Pcf8563::WriteRegisters(uint8_t address, const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0U || !Prepare()) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t payload[1U + pcf8563::kCalendarRegisterSize] = {};
    if (size > sizeof(payload) - 1U) {
        return ESP_ERR_INVALID_SIZE;
    }
    payload[0] = address;
    for (size_t i = 0U; i < size; ++i) {
        payload[i + 1U] = data[i];
    }
    return i2c_master_transmit(device_, payload, size + 1U, kTimeoutMs);
}

esp_err_t Pcf8563::Configure() {
    if (!Prepare()) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t control_clear[2] = {0x00U, 0x00U};
    const esp_err_t status = WriteRegisters(kRegisterControl1, control_clear, sizeof(control_clear));
    if (status != ESP_OK) {
        Drop("configuration write", status);
        return status;
    }
    ESP_LOGI(kTag, "ready: PCF8563 at 0x%02x", config_.address);
    return ESP_OK;
}

esp_err_t Pcf8563::ReadCalendar(pcf8563::Fields& fields) {
    uint8_t raw[pcf8563::kCalendarRegisterSize] = {};
    const esp_err_t status = ReadRegisters(kRegisterVlSeconds, raw, sizeof(raw));
    if (status != ESP_OK) {
        Drop("calendar read", status);
        return status;
    }
    fields = {raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6]};
    return ESP_OK;
}

esp_err_t Pcf8563::WriteCalendar(const pcf8563::Fields& fields) {
    const uint8_t stop_val = kControl1Stop;
    const uint8_t run_val = 0x00U;
    esp_err_t status = WriteRegisters(kRegisterControl1, &stop_val, 1U);
    if (status == ESP_OK) {
        const uint8_t raw[pcf8563::kCalendarRegisterSize] = {
            static_cast<uint8_t>(fields.vl_second & 0x7FU),
            fields.minute,
            fields.hour,
            fields.day,
            fields.weekday,
            fields.century_month,
            fields.year,
        };
        status = WriteRegisters(kRegisterVlSeconds, raw, sizeof(raw));
    }
    if (status == ESP_OK) {
        status = WriteRegisters(kRegisterControl1, &run_val, 1U);
    }
    if (status != ESP_OK) {
        Drop("calendar write", status);
        return status;
    }
    return ESP_OK;
}

}  // namespace micropixel::platform::drivers
