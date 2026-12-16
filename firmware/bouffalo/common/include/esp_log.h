// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdarg.h>
#ifdef __cplusplus
extern "C" {
#endif
void micropixel_port_log(const char *level, const char *tag, const char *format, ...);
#ifdef __cplusplus
}
#endif
#define ESP_LOGE(tag, format, ...) micropixel_port_log("E", tag, format, ##__VA_ARGS__)
#define ESP_LOGW(tag, format, ...) micropixel_port_log("W", tag, format, ##__VA_ARGS__)
#define ESP_LOGI(tag, format, ...) micropixel_port_log("I", tag, format, ##__VA_ARGS__)
#define ESP_LOGD(tag, format, ...) ((void)0)
#define ESP_LOGV(tag, format, ...) ((void)0)
