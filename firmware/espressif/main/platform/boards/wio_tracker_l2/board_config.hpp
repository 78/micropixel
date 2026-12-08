// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

#include "driver/gpio.h"

// Wio Tracker L2 (Seeed Studio, DVT) wiring facts.
//
// Pin numbers and rail behaviour are taken from the vendor DVT BSP, which is
// the authority for this hardware:
//   wio_tracker_l2_dvt-dev-all/components/wio_tracker_l2
// and were cross-checked against the "Wio Tracker L2" KiCad schematic
// (WIO-S3 MODULE / DISPLAY / GROVE & GPIO EXP sheets).
//
// This header records wiring only. Directions, active levels and power
// sequencing belong to the board implementation (board_hardware.cpp).

namespace micropixel::platform::wio_tracker_l2::board {

// --- Display: NV3031B, 240x320 portrait panel, QSPI on SPI3_HOST ---
// The panel is physically portrait; the Host UI runs landscape 320x240 and
// esp_lv_adapter rotates (ROTATE_90), because this copy of the NV3031B
// driver does not implement the panel-level swap_xy op.
inline constexpr int32_t kDisplayWidth = 240;
inline constexpr int32_t kDisplayHeight = 320;
inline constexpr gpio_num_t kLcdPclk = GPIO_NUM_42;
inline constexpr gpio_num_t kLcdData0 = GPIO_NUM_41;
inline constexpr gpio_num_t kLcdData1 = GPIO_NUM_40;
inline constexpr gpio_num_t kLcdData2 = GPIO_NUM_39;
inline constexpr gpio_num_t kLcdData3 = GPIO_NUM_38;
inline constexpr gpio_num_t kLcdCs = GPIO_NUM_46;
inline constexpr uint32_t kLcdPixelClockHz = 40 * 1000 * 1000;
// QSPI command framing per the vendor driver: 32-bit commands with 8-bit
// parameters in SPI mode 3 over four data lines, no D/C line.
inline constexpr int kLcdCommandBits = 32;
inline constexpr int kLcdParameterBits = 8;
inline constexpr int kLcdSpiMode = 3;

// --- Touch: GT911 on the shared control I2C bus ---
// The reset strap in board_hardware.cpp drives INT low while TP_RST is
// released, which pins the controller at the 7-bit address 0x5D.
inline constexpr uint8_t kGt911Address = 0x5D;

// --- Shared control I2C: PCA9535, GT911, LP5814 backlight, ADS1115 ---
inline constexpr int kControlI2cPort = 0;
inline constexpr gpio_num_t kControlSda = GPIO_NUM_47;
inline constexpr gpio_num_t kControlScl = GPIO_NUM_48;
inline constexpr uint32_t kControlI2cClockHz = 400000U;

// --- IO expander: PCA9535, 16-bit, switches every peripheral rail ---
// A2A1A0 strapped to 001 -> 7-bit address 0x21. Pin indices use the vendor
// naming where 0-7 are port 0 and 8-15 are port 1.
inline constexpr uint8_t kIoExpanderI2cAddress = 0x21U;
inline constexpr uint8_t kExpanderPinWakeupButton = 0;  /* input  */
inline constexpr uint8_t kExpanderPinIic0Int = 1;       /* input  */
inline constexpr uint8_t kExpanderPinSdDetect = 2;      /* input  */
inline constexpr uint8_t kExpanderPinTouchInt = 3;      /* input  */
inline constexpr uint8_t kExpanderPinCodecEn = 4;       /* audio codec rails   */
inline constexpr uint8_t kExpanderPinLcdEn = 5;         /* LCD + LP5814 power  */
inline constexpr uint8_t kExpanderPinLcdRst = 6;        /* LCD reset, active low */
inline constexpr uint8_t kExpanderPinGroveEn = 7;
inline constexpr uint8_t kExpanderPinTouchRst = 8;      /* GT911 reset, active low */
inline constexpr uint8_t kExpanderPinGnssRst = 9;
inline constexpr uint8_t kExpanderPinUserLed = 10;
inline constexpr uint8_t kExpanderPinOtgEn = 11;        /* USB OTG 5V boost, keep OFF */
inline constexpr uint8_t kExpanderPinPaEn = 12;         /* NS4150B PA enable */
inline constexpr uint8_t kExpanderPinGnssEn = 13;
inline constexpr uint8_t kExpanderPinSdPower = 14;
inline constexpr uint8_t kExpanderPinBatteryAdcEn = 15;

// --- Backlight: LP5814 I2C LED driver on the control bus ---
// 7-bit address 0x2C (strap default). Four channels PWM-dim the LCD
// backlight; the rail is the LCD power, so the driver loses its register
// contents whenever the LCD rail is cut and must be re-initialised.
inline constexpr uint8_t kLp5814Address = 0x2CU;

// --- Buttons ---
inline constexpr gpio_num_t kBootButton = GPIO_NUM_0;

// --- Audio: ES8311 DAC -> NS4150B PA -> speaker, I2S0, 16 kHz mono ---
// Full duplex wiring (playback only is used; the ES7243E capture codec waits
// for a device contract with an input path): MCLK=10, BCLK=11, WS=12,
// DOUT=16 (-> ES8311), DIN=15 (<- ES7243E, unused for now). The ES8311 sits
// at 7-bit 0x18 on the control bus; the PA enable is expander P12.
inline constexpr gpio_num_t kAudioMclk = GPIO_NUM_10;
inline constexpr gpio_num_t kAudioBclk = GPIO_NUM_11;
inline constexpr gpio_num_t kAudioWordSelect = GPIO_NUM_12;
inline constexpr gpio_num_t kAudioDataOut = GPIO_NUM_16;  // ESP32 -> ES8311
inline constexpr gpio_num_t kAudioDataIn = GPIO_NUM_15;   // ES7243E -> ESP32 (unused)
inline constexpr uint8_t kEs8311Address = 0x18U;
inline constexpr uint32_t kAudioSampleRate = 16000U;

// --- Battery: ADS1115 on the control bus, single-ended AIN0 ---
// The pack reaches AIN0 through a 1:2 divider, so the pack voltage is twice
// the converted pin voltage (the vendor BSP multiplies its averaged read by
// the same 2.0). The sense rail is switched by expander P15.
inline constexpr uint8_t kAds1115Address = 0x48U;
inline constexpr float kBatteryVoltageRatio = 2.0F;

}  // namespace micropixel::platform::wio_tracker_l2::board
