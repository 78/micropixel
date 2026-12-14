// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>

int bflb_flash_read(uint32_t addr, uint8_t* data, uint32_t size);
int bflb_flash_write(uint32_t addr, uint8_t* data, uint32_t size);
int bflb_flash_erase(uint32_t addr, uint32_t size);
