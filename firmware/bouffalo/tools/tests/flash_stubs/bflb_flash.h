// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>

#define FLASH_XIP_BASE UINT32_C(0x80000000)
#define FLASH_XIP_END UINT32_C(0x84000000)

int bflb_flash_read(uint32_t addr, uint8_t* data, uint32_t size);
int bflb_flash_write(uint32_t addr, uint8_t* data, uint32_t size);
int bflb_flash_erase(uint32_t addr, uint32_t size);
