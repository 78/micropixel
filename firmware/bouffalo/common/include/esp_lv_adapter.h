// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
esp_err_t esp_lv_adapter_lock(int timeout_ms);
void esp_lv_adapter_unlock(void);
#ifdef __cplusplus
}
#endif
