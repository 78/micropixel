// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "esp_err.h"

namespace micropixel::platform::esp32_s3_common {
struct Landscape320State;
}  // namespace micropixel::platform::esp32_s3_common

namespace micropixel::platform::wio_tracker_l2 {
class BoardHardware;
}  // namespace micropixel::platform::wio_tracker_l2

namespace micropixel::platform::wio_tracker_l2 {

// Brings up the NV3031B QSPI panel and the GT911 touch controller into the
// shared 320x240-landscape board state. Both live on SPI3 and the control
// I2C bus owned by BoardHardware; BoardHardware::Initialize runs first (it
// is called inside InitializeDisplayHardware).
[[nodiscard]] esp_err_t InitializeDisplayHardware(BoardHardware& hardware,
                                                  esp32_s3_common::Landscape320State& state);
[[nodiscard]] esp_err_t InitializeTouch(BoardHardware& hardware, esp32_s3_common::Landscape320State& state);

}  // namespace micropixel::platform::wio_tracker_l2
