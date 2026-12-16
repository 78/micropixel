// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "freertos/FreeRTOS.h"
namespace micropixel::task_policy {
inline constexpr UBaseType_t kAudioPriority = 8U;
inline constexpr UBaseType_t kAudioDecodePriority = 7U;
inline constexpr UBaseType_t kHostPriority = 6U;
inline constexpr UBaseType_t kDisplayPriority = 5U;
inline constexpr UBaseType_t kUsbLocalControlPriority = 5U;
inline constexpr UBaseType_t kGuestPriority = 3U;
inline constexpr UBaseType_t kAssetWorkerPriority = 2U;
inline constexpr BaseType_t kGuestCore = 0;
inline constexpr BaseType_t kSystemCore = 0;
}  // namespace micropixel::task_policy
