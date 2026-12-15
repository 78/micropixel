// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
extern uint8_t __ram_psram_start__[];
extern uint8_t __psram_limit[];
#ifdef __cplusplus
}
#endif
static inline bool esp_ptr_external_ram(const void *pointer) {
    /* Normalize the noncacheable alias and use the actual linker window. */
    uintptr_t address = (uintptr_t)pointer | 0x80000000U;
    return address >= (uintptr_t)__ram_psram_start__ && address < (uintptr_t)__psram_limit;
}
static inline bool esp_ptr_internal(const void *pointer) { return !esp_ptr_external_ram(pointer); }
