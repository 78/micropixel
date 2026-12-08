// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#include "platform/boards/wio_tracker_l2/board_hardware.hpp"

#include <algorithm>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/boards/wio_tracker_l2/board_config.hpp"
#include "platform/buses/i2c_executor.hpp"

// Rail directions, startup order and active levels follow the vendor BSP
// bsp_power_up_init() (wio_tracker_l2_dvt-dev-all/components/wio_tracker_l2),
// which was validated on this hardware:
//   * directions first, then levels - the PCA9535 output latches reset to 0,
//     so a rail cannot glitch high while it becomes an output;
//   * the codec rail comes up before the PA; the ES7243E microphone codec
//     needs ~200 ms after its rail before it answers on I2C;
//   * the LCD rail (which also powers the LP5814) precedes the panel reset
//     pulse; the NV3031B needs 500 ms after reset release;
//   * the GT911 strap drives INT low during reset release, selecting the
//     7-bit address 0x5D.
namespace micropixel::platform::wio_tracker_l2 {
namespace {

constexpr char kTag[] = "wio_tracker_l2_hw";

// PCA9535 register map: input 0x00/0x01, output 0x02/0x03, polarity 0x04/0x05,
// configuration 0x06/0x07. A configuration bit set to 1 selects an input.
constexpr uint8_t kRegisterOutputPort0 = 0x02U;
constexpr uint8_t kRegisterConfigurationPort0 = 0x06U;

// Port 0 (P0-P7): wakeup button, I2C interrupt, SD detect and touch interrupt
// are inputs; the four rail outputs of port 0 start LOW. Bit = 1 -> input.
constexpr uint8_t kConfigurationPort0 = 0x0FU;
constexpr uint8_t kOutputPort0 = 0x00U;

// Port 1 (P8-P15): all outputs, all LOW at startup.
constexpr uint8_t kConfigurationPort1 = 0x00U;
constexpr uint8_t kOutputPort1 = 0x00U;

// LP5814 register map (from the vendor DVT driver).
constexpr uint8_t kLp5814RegDeviceConfig0 = 0x00U;  // chip enable
constexpr uint8_t kLp5814RegMaxCurrent = 0x01U;     // bit0: 0 = 25.5 mA range
constexpr uint8_t kLp5814RegEnableControl = 0x02U;  // LED 0-3 enables
constexpr uint8_t kLp5814RegDimMode = 0x04U;
constexpr uint8_t kLp5814RegEngineMode = 0x05U;
constexpr uint8_t kLp5814RegUpdate = 0x0FU;  // write 0x55 to latch
constexpr uint8_t kLp5814RegLed0Dc = 0x14U;  // +0..3 per channel
constexpr uint8_t kLp5814RegLed0Pwm = 0x18U;  // +0..3 per channel

esp_err_t WriteRegister(i2c_master_dev_handle_t device, uint8_t address, uint8_t value) {
    const uint8_t bytes[]{address, value};
    return i2c_master_transmit(device, bytes, sizeof(bytes), 100);
}

}  // namespace

BoardHardware::~BoardHardware() {
    if (backlight_ != nullptr) {
        (void)i2c_master_bus_rm_device(backlight_);
    }
    if (expander_ != nullptr) {
        (void)i2c_master_bus_rm_device(expander_);
    }
    if (i2c_bus_ != nullptr) {
        (void)i2c_del_master_bus(i2c_bus_);
    }
}

esp_err_t BoardHardware::Initialize() {
    if (i2c_bus_ != nullptr || expander_ != nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    i2c_master_bus_config_t bus_config{};
    bus_config.i2c_port = board::kControlI2cPort;
    bus_config.sda_io_num = board::kControlSda;
    bus_config.scl_io_num = board::kControlScl;
    bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_config.glitch_ignore_cnt = 7U;
    bus_config.flags.enable_internal_pullup = true;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_config, &i2c_bus_), kTag, "create control I2C bus failed");
    ESP_RETURN_ON_ERROR(AddDevices(), kTag, "attach control devices failed");
    ESP_RETURN_ON_ERROR(SequencePower(), kTag, "power sequencing failed");
    ESP_RETURN_ON_ERROR(Lp5814InitSequence(), kTag, "backlight bring-up failed");
    return ESP_OK;
}

esp_err_t BoardHardware::AddDevices() {
    i2c_device_config_t expander_config{};
    expander_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    expander_config.device_address = board::kIoExpanderI2cAddress;
    expander_config.scl_speed_hz = board::kControlI2cClockHz;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(i2c_bus_, &expander_config, &expander_), kTag,
                        "attach PCA9535 failed");

    i2c_device_config_t backlight_config{};
    backlight_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    backlight_config.device_address = board::kLp5814Address;
    backlight_config.scl_speed_hz = board::kControlI2cClockHz;
    const esp_err_t status = i2c_master_bus_add_device(i2c_bus_, &backlight_config, &backlight_);
    if (status == ESP_OK) {
        ESP_LOGI(kTag, "control bus ready: PCA9535 at 0x%02X, LP5814 at 0x%02X", board::kIoExpanderI2cAddress,
                 board::kLp5814Address);
    }
    return status;
}

esp_err_t BoardHardware::SequencePower() {
    // Directions first, then levels (see the file header). OTG stays off
    // because turning the 5 V boost on while USB is plugged back-feeds the
    // VBUS input.
    constexpr uint8_t kConfiguration[] = {kConfigurationPort0, kConfigurationPort1};
    constexpr uint8_t kOutput[] = {kOutputPort0, kOutputPort1};
    for (uint8_t port = 0; port < 2U; ++port) {
        ESP_RETURN_ON_ERROR(WriteRegister(expander_, kRegisterOutputPort0 + port, kOutput[port]), kTag,
                            "preset expander outputs failed");
        ESP_RETURN_ON_ERROR(WriteRegister(expander_, kRegisterConfigurationPort0 + port, kConfiguration[port]), kTag,
                            "configure expander directions failed");
    }

    // Audio rails (codec first, matching the vendor order). The PA stays OFF
    // here: the audio sink's amplifier setter raises it with its preroll so
    // the first tone does not pop. The battery sense rail is enabled for the
    // ADS1115 that reads the pack divider.
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinOtgEn, false), kTag, "OTG off failed");
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinCodecEn, true), kTag, "codec rail failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinPaEn, false), kTag, "PA off at boot failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinBatteryAdcEn, true), kTag, "battery sense rail failed");
    vTaskDelay(pdMS_TO_TICKS(10));

    // LCD rail, then the active-low reset pulse. The NV3031B needs 500 ms
    // after reset release before it accepts commands.
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinLcdEn, true), kTag, "LCD rail failed");
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinLcdRst, true), kTag, "LCD reset high failed");
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinLcdRst, false), kTag, "LCD reset low failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinLcdRst, true), kTag, "LCD reset release failed");
    vTaskDelay(pdMS_TO_TICKS(500));

    // GT911 strap: INT is temporarily an output driven low while TP_RST is
    // released, which selects the 7-bit address 0x5D (the alternate 0x14 is
    // the ES7243E's address and must never be used here). P3 returns to
    // input mode afterwards; touch runs polled.
    ESP_RETURN_ON_ERROR(WriteRegister(expander_, kRegisterConfigurationPort0,
                                      static_cast<uint8_t>(kConfigurationPort0 & ~(1U << board::kExpanderPinTouchInt))),
                        kTag, "strap GT911 INT failed");
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinTouchInt, false), kTag, "GT911 INT low failed");
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinTouchRst, false), kTag, "GT911 reset low failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(ExpanderSetPin(board::kExpanderPinTouchRst, true), kTag, "GT911 reset release failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(WriteRegister(expander_, kRegisterConfigurationPort0, kConfigurationPort0), kTag,
                        "restore GT911 INT input failed");
    vTaskDelay(pdMS_TO_TICKS(50));

    // ES7243E wake window from the codec rail raised far above.
    vTaskDelay(pdMS_TO_TICKS(200));
    ESP_LOGI(kTag, "power sequencing complete: codec+PA+LCD rails up, GT911 strapped to 0x5D");
    return ESP_OK;
}

esp_err_t BoardHardware::SetBrightness(int percent) {
    if (!backlight_initialized_) {
        return ESP_ERR_INVALID_STATE;
    }
    const int bounded = std::clamp(percent, 0, 100);
    const uint8_t pwm = static_cast<uint8_t>((bounded * 255 + 50) / 100);
    for (uint8_t channel = 0; channel < 4U; ++channel) {
        ESP_RETURN_ON_ERROR(Lp5814Write(static_cast<uint8_t>(kLp5814RegLed0Pwm + channel), pwm), kTag,
                            "backlight PWM failed");
    }
    return Lp5814Write(kLp5814RegUpdate, 0x55U);
}

esp_err_t BoardHardware::SetAmplifier(bool enabled, buses::I2cExecutor& executor) {
    struct Request final {
        BoardHardware* hardware;
        bool enabled;
    } request{this, enabled};
    return executor.Invoke(
        buses::I2cExecutor::Priority::kHigh,
        [](void* context) {
            auto& requested = *static_cast<Request*>(context);
            return requested.hardware->ExpanderSetPin(board::kExpanderPinPaEn, requested.enabled);
        },
        &request);
}

esp_err_t BoardHardware::ExpanderWrite(uint8_t reg, uint8_t value) const {
    return WriteRegister(expander_, reg, value);
}

esp_err_t BoardHardware::ExpanderSetPin(uint8_t pin, bool level) const {
    // Pin n < 8 lives in port 0 (output register 0x02), else port 1 (0x03).
    // Read-modify-write keeps the other rails untouched; the output register
    // reads back its current levels.
    const uint8_t reg = static_cast<uint8_t>(kRegisterOutputPort0 + (pin < 8U ? 0U : 1U));
    const uint8_t bit = static_cast<uint8_t>(1U << (pin % 8U));
    uint8_t current = 0U;
    const esp_err_t status = i2c_master_transmit_receive(expander_, &reg, 1U, &current, 1U, 100);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t next = level ? static_cast<uint8_t>(current | bit) : static_cast<uint8_t>(current & ~bit);
    return ExpanderWrite(reg, next);
}

esp_err_t BoardHardware::Lp5814Write(uint8_t reg, uint8_t value) const {
    return WriteRegister(backlight_, reg, value);
}

esp_err_t BoardHardware::Lp5814InitSequence() {
    // Same register sequence as the vendor BSP: chip enable, 25.5 mA range,
    // PWM dimming for all four channels, dot current 175 (17.6 mA per LED),
    // LEDs enabled, then latch with PWM still dark so the first frame is not
    // shown mid-bring-up.
    ESP_RETURN_ON_ERROR(Lp5814Write(kLp5814RegDeviceConfig0, 0x01U), kTag, "LP5814 chip enable failed");
    ESP_RETURN_ON_ERROR(Lp5814Write(kLp5814RegMaxCurrent, 0x00U), kTag, "LP5814 max current failed");
    ESP_RETURN_ON_ERROR(Lp5814Write(kLp5814RegEnableControl, 0x00U), kTag, "LP5814 LED disable failed");
    ESP_RETURN_ON_ERROR(Lp5814Write(kLp5814RegDimMode, 0xF0U), kTag, "LP5814 dim mode failed");
    ESP_RETURN_ON_ERROR(Lp5814Write(kLp5814RegEngineMode, 0xF0U), kTag, "LP5814 engine mode failed");
    for (uint8_t channel = 0; channel < 4U; ++channel) {
        ESP_RETURN_ON_ERROR(Lp5814Write(static_cast<uint8_t>(kLp5814RegLed0Dc + channel), 175U), kTag,
                            "LP5814 dot current failed");
    }
    ESP_RETURN_ON_ERROR(Lp5814Write(kLp5814RegEnableControl, 0x0FU), kTag, "LP5814 LED enable failed");
    ESP_RETURN_ON_ERROR(Lp5814Write(kLp5814RegUpdate, 0x55U), kTag, "LP5814 latch failed");
    for (uint8_t channel = 0; channel < 4U; ++channel) {
        ESP_RETURN_ON_ERROR(Lp5814Write(static_cast<uint8_t>(kLp5814RegLed0Pwm + channel), 0U), kTag,
                            "LP5814 PWM zero failed");
    }
    const esp_err_t status = Lp5814Write(kLp5814RegUpdate, 0x55U);
    if (status == ESP_OK) {
        backlight_initialized_ = true;
        ESP_LOGI(kTag, "LP5814 backlight ready (dark until first SetBrightness)");
    }
    return status;
}

}  // namespace micropixel::platform::wio_tracker_l2
