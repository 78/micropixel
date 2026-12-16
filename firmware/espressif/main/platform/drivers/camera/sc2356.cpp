// SPDX-License-Identifier: Apache-2.0
//
// SmartSens SC2356 2MP MIPI-CSI camera sensor driver.
// Register init sequence adapted from Espressif's Apache-2.0 esp_cam_sensor
// component (SC2356 1-lane 24 MHz input RAW8 1280x720 30 fps profile).
#include "platform/drivers/camera/sc2356.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace micropixel::platform::drivers {
namespace {

constexpr char kTag[] = "sc2356";
constexpr int kI2cTimeoutMs = 50;
constexpr size_t kRegisterBatchSize = 12U;

constexpr uint16_t kRegSleepMode = 0x0100U;
constexpr uint16_t kRegSensorIdHigh = 0x3107U;
constexpr uint16_t kRegSensorIdLow = 0x3108U;
constexpr uint16_t kRegFlipMirror = 0x3221U;
constexpr uint16_t kRegGroupHoldDelay = 0x3802U;
constexpr uint16_t kRegGroupHold = 0x3812U;
constexpr uint16_t kRegShutterHigh = 0x3e00U;
constexpr uint16_t kRegShutterMid = 0x3e01U;
constexpr uint16_t kRegShutterLow = 0x3e02U;
constexpr uint16_t kRegDigCoarseGain = 0x3e06U;
constexpr uint16_t kRegDigFineGain = 0x3e07U;
constexpr uint16_t kRegAnalogGain = 0x3e09U;

struct SensorReg final {
    uint16_t reg;
    uint8_t val;
};

// SC2356 24 MHz input, 1-lane MIPI, RAW8, 1280x720 @ 30 fps (BGGR).
constexpr SensorReg kInitRaw8_1280x720_30fps[] = {
    {0x0103U, 0x01U}, {kRegSleepMode, 0x00U}, {0x36e9U, 0x80U}, {0x36eaU, 0x06U}, {0x36ebU, 0x0aU}, {0x36ecU, 0x01U},
    {0x36edU, 0x18U}, {0x36e9U, 0x24U},       {0x301fU, 0x18U}, {0x3031U, 0x08U}, {0x3037U, 0x00U}, {0x3200U, 0x00U},
    {0x3201U, 0xa0U}, {0x3202U, 0x00U},       {0x3203U, 0xf0U}, {0x3204U, 0x05U}, {0x3205U, 0xa7U}, {0x3206U, 0x03U},
    {0x3207U, 0xc7U}, {0x3208U, 0x05U},       {0x3209U, 0x00U}, {0x320aU, 0x02U}, {0x320bU, 0xd0U}, {0x3210U, 0x00U},
    {0x3211U, 0x04U}, {0x3212U, 0x00U},       {0x3213U, 0x04U}, {0x3301U, 0xffU}, {0x3304U, 0x68U}, {0x3306U, 0x40U},
    {0x3308U, 0x08U}, {0x3309U, 0xa8U},       {0x330bU, 0xd0U}, {0x330cU, 0x18U}, {0x330dU, 0xffU}, {0x330eU, 0x20U},
    {0x331eU, 0x59U}, {0x331fU, 0x99U},       {0x3333U, 0x10U}, {0x335eU, 0x06U}, {0x335fU, 0x08U}, {0x3364U, 0x1fU},
    {0x337cU, 0x02U}, {0x337dU, 0x0aU},       {0x338fU, 0xa0U}, {0x3390U, 0x01U}, {0x3391U, 0x03U}, {0x3392U, 0x1fU},
    {0x3393U, 0xffU}, {0x3394U, 0xffU},       {0x3395U, 0xffU}, {0x33a2U, 0x04U}, {0x33adU, 0x0cU}, {0x33b1U, 0x20U},
    {0x33b3U, 0x38U}, {0x33f9U, 0x40U},       {0x33fbU, 0x48U}, {0x33fcU, 0x0fU}, {0x33fdU, 0x1fU}, {0x349fU, 0x03U},
    {0x34a6U, 0x03U}, {0x34a7U, 0x1fU},       {0x34a8U, 0x38U}, {0x34a9U, 0x30U}, {0x34abU, 0xd0U}, {0x34adU, 0xd8U},
    {0x34f8U, 0x1fU}, {0x34f9U, 0x20U},       {0x3630U, 0xa0U}, {0x3631U, 0x92U}, {0x3632U, 0x64U}, {0x3633U, 0x43U},
    {0x3637U, 0x49U}, {0x363aU, 0x85U},       {0x363cU, 0x0fU}, {0x3650U, 0x31U}, {0x3670U, 0x0dU}, {0x3674U, 0xc0U},
    {0x3675U, 0xa0U}, {0x3676U, 0xa0U},       {0x3677U, 0x92U}, {0x3678U, 0x96U}, {0x3679U, 0x9aU}, {0x367cU, 0x03U},
    {0x367dU, 0x0fU}, {0x367eU, 0x01U},       {0x367fU, 0x0fU}, {0x3698U, 0x83U}, {0x3699U, 0x86U}, {0x369aU, 0x8cU},
    {0x369bU, 0x94U}, {0x36a2U, 0x01U},       {0x36a3U, 0x03U}, {0x36a4U, 0x07U}, {0x36aeU, 0x0fU}, {0x36afU, 0x1fU},
    {0x36bdU, 0x22U}, {0x36beU, 0x22U},       {0x36bfU, 0x22U}, {0x36d0U, 0x01U}, {0x370fU, 0x02U}, {0x3721U, 0x6cU},
    {0x3722U, 0x8dU}, {0x3725U, 0xc5U},       {0x3727U, 0x14U}, {0x3728U, 0x04U}, {0x37b7U, 0x04U}, {0x37b8U, 0x04U},
    {0x37b9U, 0x06U}, {0x37bdU, 0x07U},       {0x37beU, 0x0fU}, {0x3901U, 0x02U}, {0x3903U, 0x40U}, {0x3905U, 0x8dU},
    {0x3907U, 0x00U}, {0x3908U, 0x41U},       {0x391fU, 0x41U}, {0x3933U, 0x80U}, {0x3934U, 0x02U}, {0x3937U, 0x6fU},
    {0x393aU, 0x01U}, {0x393dU, 0x01U},       {0x393eU, 0xc0U}, {0x39ddU, 0x41U}, {0x3e00U, 0x00U}, {0x3e01U, 0x4dU},
    {0x3e02U, 0xc0U}, {0x3e09U, 0x07U},       {0x3e06U, 0x00U}, {0x3e07U, 0x80U}, {0x4509U, 0x28U}, {0x450dU, 0x61U},
};

struct GainRegs final {
    uint8_t analog;
    uint8_t dig_coarse;
    uint8_t dig_fine;
};

GainRegs EncodeTotalGain(float total_gain) {
    const float clamped = std::clamp(total_gain, 1.0F, 32.0F);
    uint8_t analog = 0x00U;
    uint8_t dig_coarse = 0x00U;
    float base = 1.0F;
    if (clamped >= 16.0F) {
        analog = 0x0fU;
        base = 16.0F;
        if (clamped >= 32.0F) {
            dig_coarse = 0x01U;
            base = 32.0F;
        }
    } else if (clamped >= 8.0F) {
        analog = 0x07U;
        base = 8.0F;
    } else if (clamped >= 4.0F) {
        analog = 0x03U;
        base = 4.0F;
    } else if (clamped >= 2.0F) {
        analog = 0x01U;
        base = 2.0F;
    }
    const float remainder = std::clamp(clamped / base, 1.0F, 1.96875F);
    const uint32_t raw_fine = static_cast<uint32_t>(std::lround(remainder * 128.0F));
    const uint8_t dig_fine = static_cast<uint8_t>(std::clamp<uint32_t>(raw_fine, 0x80U, 0xfcU) & ~3U);
    return {analog, dig_coarse, dig_fine};
}

}  // namespace

Sc2356::~Sc2356() {
    if (device_ != nullptr) {
        (void)i2c_master_bus_rm_device(device_);
        device_ = nullptr;
    }
}

esp_err_t Sc2356::ReadRegisterUnlocked(uint16_t reg, uint8_t& value_out) const {
    if (device_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t addr[2] = {static_cast<uint8_t>(reg >> 8U), static_cast<uint8_t>(reg & 0xffU)};
    return i2c_master_transmit_receive(device_, addr, sizeof(addr), &value_out, 1U, kI2cTimeoutMs);
}

esp_err_t Sc2356::WriteRegisterUnlocked(uint16_t reg, uint8_t value) const {
    if (device_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t payload[3] = {static_cast<uint8_t>(reg >> 8U), static_cast<uint8_t>(reg & 0xffU), value};
    return i2c_master_transmit(device_, payload, sizeof(payload), kI2cTimeoutMs);
}

esp_err_t Sc2356::WriteBatch(const RegWrite* entries, size_t count) const {
    if (device_ == nullptr || executor_ == nullptr || entries == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    struct BatchContext final {
        const Sc2356* self;
        const RegWrite* entries;
        size_t count;
    };
    size_t offset = 0U;
    while (offset < count) {
        const size_t chunk = std::min(kRegisterBatchSize, count - offset);
        BatchContext ctx{this, entries + offset, chunk};
        const esp_err_t status = executor_->Invoke(
            buses::I2cExecutor::Priority::kNormal,
            [](void* raw) -> esp_err_t {
                auto* c = static_cast<BatchContext*>(raw);
                for (size_t i = 0U; i < c->count; ++i) {
                    const esp_err_t err = c->self->WriteRegisterUnlocked(c->entries[i].reg, c->entries[i].val);
                    if (err != ESP_OK) {
                        return err;
                    }
                }
                return ESP_OK;
            },
            &ctx);
        if (status != ESP_OK) {
            return status;
        }
        offset += chunk;
    }
    return ESP_OK;
}

esp_err_t Sc2356::Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor, uint32_t scl_speed_hz) {
    if (bus == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (device_ != nullptr) {
        return detected_ ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    executor_ = &executor;

    i2c_device_config_t dev_cfg{};
    dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev_cfg.device_address = kI2cAddress;
    dev_cfg.scl_speed_hz = scl_speed_hz;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dev_cfg, &device_), kTag, "add SC2356 I2C device failed");

    struct ProbeContext final {
        const Sc2356* self;
        uint16_t pid{};
    };
    ProbeContext ctx{this, 0U};
    const esp_err_t status = executor_->Invoke(
        buses::I2cExecutor::Priority::kNormal,
        [](void* raw) -> esp_err_t {
            auto* c = static_cast<ProbeContext*>(raw);
            uint8_t hi = 0U;
            uint8_t lo = 0U;
            esp_err_t err = c->self->ReadRegisterUnlocked(kRegSensorIdHigh, hi);
            if (err != ESP_OK) {
                return err;
            }
            err = c->self->ReadRegisterUnlocked(kRegSensorIdLow, lo);
            if (err != ESP_OK) {
                return err;
            }
            c->pid = static_cast<uint16_t>((static_cast<uint16_t>(hi) << 8U) | lo);
            return ESP_OK;
        },
        &ctx);
    if (status != ESP_OK || ctx.pid != kExpectedProductId) {
        ESP_LOGW(kTag, "SC2356 probe failed (status=%s, pid=0x%04x)", esp_err_to_name(status),
                 static_cast<unsigned>(ctx.pid));
        (void)i2c_master_bus_rm_device(device_);
        device_ = nullptr;
        executor_ = nullptr;
        return status != ESP_OK ? status : ESP_ERR_NOT_FOUND;
    }

    product_id_ = ctx.pid;
    detected_ = true;
    ESP_LOGI(kTag, "detected SC2356 sensor (PID=0x%04x) at I2C 0x%02x", static_cast<unsigned>(product_id_),
             static_cast<unsigned>(kI2cAddress));
    return ESP_OK;
}

esp_err_t Sc2356::ConfigureRaw8_1280x720_30fps() {
    if (!available()) {
        return ESP_ERR_INVALID_STATE;
    }
    // Soft reset first (0x0103 = 0x01) followed by a 5 ms settling delay before
    // programming the full PLL/timing table.
    const RegWrite soft_reset{kInitRaw8_1280x720_30fps[0].reg, kInitRaw8_1280x720_30fps[0].val};
    ESP_RETURN_ON_ERROR(WriteBatch(&soft_reset, 1U), kTag, "SC2356 soft reset failed");
    vTaskDelay(pdMS_TO_TICKS(5));

    constexpr size_t kTotal = sizeof(kInitRaw8_1280x720_30fps) / sizeof(kInitRaw8_1280x720_30fps[0]);
    RegWrite batch[kRegisterBatchSize]{};
    size_t idx = 1U;
    while (idx < kTotal) {
        const size_t n = std::min(kRegisterBatchSize, kTotal - idx);
        for (size_t i = 0U; i < n; ++i) {
            batch[i] = {kInitRaw8_1280x720_30fps[idx + i].reg, kInitRaw8_1280x720_30fps[idx + i].val};
        }
        ESP_RETURN_ON_ERROR(WriteBatch(batch, n), kTag, "SC2356 format write failed at reg 0x%04x",
                            static_cast<unsigned>(batch[0].reg));
        idx += n;
    }
    return ESP_OK;
}

esp_err_t Sc2356::SetStreaming(bool enable) {
    if (!available()) {
        return ESP_ERR_INVALID_STATE;
    }
    const RegWrite cmd{kRegSleepMode, enable ? static_cast<uint8_t>(0x01U) : static_cast<uint8_t>(0x00U)};
    return WriteBatch(&cmd, 1U);
}

esp_err_t Sc2356::SetExposureAndGain(uint32_t exposure_lines, float total_gain) {
    if (!available()) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t exp = std::clamp(exposure_lines, kMinExposureLines, kMaxExposureLines);
    const GainRegs g = EncodeTotalGain(total_gain);
    const RegWrite seq[8] = {
        {kRegGroupHold, 0x00U},
        {kRegShutterHigh, static_cast<uint8_t>((exp >> 12U) & 0x0fU)},
        {kRegShutterMid, static_cast<uint8_t>((exp >> 4U) & 0xffU)},
        {kRegShutterLow, static_cast<uint8_t>((exp & 0x0fU) << 4U)},
        {kRegDigFineGain, g.dig_fine},
        {kRegDigCoarseGain, g.dig_coarse},
        {kRegAnalogGain, g.analog},
        {kRegGroupHoldDelay, 0x01U},
    };
    ESP_RETURN_ON_ERROR(WriteBatch(seq, 8U), kTag, "SC2356 exposure/gain update failed");
    const RegWrite end_hold{kRegGroupHold, 0x30U};
    return WriteBatch(&end_hold, 1U);
}

esp_err_t Sc2356::SetFlipMirror(bool vflip, bool hmirror) {
    if (!available()) {
        return ESP_ERR_INVALID_STATE;
    }
    struct FlipContext final {
        const Sc2356* self;
        bool vflip;
        bool hmirror;
    };
    FlipContext ctx{this, vflip, hmirror};
    return executor_->Invoke(
        buses::I2cExecutor::Priority::kNormal,
        [](void* raw) -> esp_err_t {
            auto* c = static_cast<FlipContext*>(raw);
            uint8_t val = 0U;
            esp_err_t err = c->self->ReadRegisterUnlocked(kRegFlipMirror, val);
            if (err != ESP_OK) {
                return err;
            }
            val &= static_cast<uint8_t>(~((0x03U << 1U) | (0x03U << 5U)));
            if (c->hmirror) {
                val |= static_cast<uint8_t>(0x03U << 1U);
            }
            if (c->vflip) {
                val |= static_cast<uint8_t>(0x03U << 5U);
            }
            return c->self->WriteRegisterUnlocked(kRegFlipMirror, val);
        },
        &ctx);
}

}  // namespace micropixel::platform::drivers
