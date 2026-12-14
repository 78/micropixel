// SPDX-License-Identifier: Apache-2.0
#pragma once

// Host-test stand-in for the ESP-IDF log mutex a transport takes around a framed response.

inline void esp_log_impl_lock() {}
inline void esp_log_impl_unlock() {}
