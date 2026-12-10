// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"

namespace micropixel::platform::candis::board {

// The Candis core board. The Dock is a separate baseboard that can be mated and pulled
// off while the board runs.
inline constexpr int32_t kDisplayWidth = 480;
inline constexpr int32_t kDisplayHeight = 480;

// Main I2C0 carries the TG28 PMU, the RX8130CE RTC, the CST9220 touch controller and the
// ES8389 codec. The Dock's BMI270 reaches the same bus through a level shifter.
inline constexpr i2c_port_t kMainI2c = I2C_NUM_0;
inline constexpr gpio_num_t kMainI2cData = GPIO_NUM_7;
inline constexpr gpio_num_t kMainI2cClock = GPIO_NUM_6;
inline constexpr uint8_t kPmicAddress = 0x34U;
inline constexpr uint8_t kRtcAddress = 0x32U;
inline constexpr uint8_t kCodecAddress = 0x10U;
inline constexpr uint8_t kTouchAddress = 0x5AU;
// One open-drain line carries the interrupt request of both the PMU and the RTC.
inline constexpr gpio_num_t kPmuInterrupt = GPIO_NUM_0;

// ST7801N AMOLED module on QSPI. The controller takes big-endian RGB565 and addresses
// windows on even columns and rows.
inline constexpr spi_host_device_t kDisplaySpiHost = SPI2_HOST;
inline constexpr gpio_num_t kDisplayReset = GPIO_NUM_2;
inline constexpr gpio_num_t kDisplayTearing = GPIO_NUM_8;
inline constexpr gpio_num_t kDisplayChipSelect = GPIO_NUM_10;
inline constexpr gpio_num_t kDisplayClock = GPIO_NUM_12;
inline constexpr gpio_num_t kDisplayData0 = GPIO_NUM_11;
inline constexpr gpio_num_t kDisplayData1 = GPIO_NUM_13;
inline constexpr gpio_num_t kDisplayData2 = GPIO_NUM_14;
inline constexpr gpio_num_t kDisplayData3 = GPIO_NUM_9;
inline constexpr uint32_t kDisplayClockHz = 80U * 1000U * 1000U;
inline constexpr uint32_t kDisplayRefreshRateHz = 60U;

// CST9220. INT has an external pull-up and RST a pull-down, so the controller stays in
// reset until the driver releases it after the display rail is on.
inline constexpr gpio_num_t kTouchReset = GPIO_NUM_3;
inline constexpr gpio_num_t kTouchInterrupt = GPIO_NUM_1;

// ES8389 codec. GPIO18 feeds the codec data input and GPIO19 carries its output.
inline constexpr int kAudioI2s = 0;  // I2S port 0
inline constexpr gpio_num_t kAudioMasterClock = GPIO_NUM_15;
inline constexpr gpio_num_t kAudioBitClock = GPIO_NUM_16;
inline constexpr gpio_num_t kAudioWordSelect = GPIO_NUM_17;
inline constexpr gpio_num_t kAudioDataOut = GPIO_NUM_18;
inline constexpr gpio_num_t kAudioAmplifierEnable = GPIO_NUM_4;
inline constexpr uint32_t kAudioSampleRate = 48000U;

// Blue LED, lit while the line is low. The Dock also routes it to pin 8 of the left
// module slot.
inline constexpr gpio_num_t kStatusLed = GPIO_NUM_37;
// Held low while the board powers on, it starts the ROM downloader instead of the
// firmware: the way out of a firmware that cannot be reached over USB.
inline constexpr gpio_num_t kBootButton = GPIO_NUM_61;

// The Candis Dock. Everything on it and on its module slots that talks I2C uses the one
// expansion bus, I2C1: the descriptor EEPROM, a module seated on the left slot, a module
// seated on the right slot and the camera connector all share SCL and SDA. The bus is
// routed on the UART0 pads, which have no external pull-up on this side of the connector.
inline constexpr i2c_port_t kDockI2c = I2C_NUM_1;
inline constexpr gpio_num_t kDockI2cClock = GPIO_NUM_58;
inline constexpr gpio_num_t kDockI2cData = GPIO_NUM_59;
inline constexpr uint8_t kDockDescriptorAddress = 0x50U;
// Reserved for a module with an EEPROM. An answer only says that something is seated
// there; which slot it is in cannot be told from the hardware, because both slots are
// wired to the same lines.
inline constexpr uint8_t kDockLeftModuleAddress = 0x51U;
inline constexpr uint8_t kDockRightModuleAddress = 0x52U;
inline constexpr uint8_t kInertialAddress = 0x68U;
inline constexpr gpio_num_t kCardClock = GPIO_NUM_24;
inline constexpr gpio_num_t kCardCommand = GPIO_NUM_25;
inline constexpr gpio_num_t kCardData0 = GPIO_NUM_20;
inline constexpr gpio_num_t kCardData1 = GPIO_NUM_21;
inline constexpr gpio_num_t kCardData2 = GPIO_NUM_22;
inline constexpr gpio_num_t kCardData3 = GPIO_NUM_23;
// Card detect is active low. It is also pin 10 of the left module slot, so a module that
// drives that pin makes the reading meaningless.
inline constexpr gpio_num_t kCardDetect = GPIO_NUM_39;
// Lines the card and the module slots share: GPIO35 sits on pin 4 of the left slot and
// pin 19 of the right slot.
inline constexpr gpio_num_t kSlotsSharedLine = GPIO_NUM_35;

// The Dock motor hangs between BLDO2 and a low-side MOSFET gated by GPIO5.
inline constexpr gpio_num_t kMotorPwm = GPIO_NUM_5;
inline constexpr uint32_t kMotorFrequencyHz = 20000U;

// Camera connector of the Dock (the right module slot, U7). An 8-bit DVP camera such as
// the OV5640 seats there: its control interface is on the expansion I2C at 0x3C and it
// is supplied from BLDO1, ALDO3 and ALDO4. This firmware does not capture images and
// leaves those three rails off; the camera has no reset or power-down line of its own.
inline constexpr uint8_t kCameraAddress = 0x3CU;
inline constexpr gpio_num_t kCameraData[8]{GPIO_NUM_46, GPIO_NUM_47, GPIO_NUM_48, GPIO_NUM_49,
                                           GPIO_NUM_50, GPIO_NUM_51, GPIO_NUM_52, GPIO_NUM_53};
inline constexpr gpio_num_t kCameraPixelClock = GPIO_NUM_54;
inline constexpr gpio_num_t kCameraExternalClock = GPIO_NUM_55;
inline constexpr gpio_num_t kCameraVerticalSync = GPIO_NUM_56;
inline constexpr gpio_num_t kCameraHorizontalSync = GPIO_NUM_57;

}  // namespace micropixel::platform::candis::board
