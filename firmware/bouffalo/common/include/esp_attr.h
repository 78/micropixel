// SPDX-License-Identifier: Apache-2.0
#pragma once
#define IRAM_ATTR
#define DRAM_ATTR
#define EXT_RAM_BSS_ATTR __attribute__((section(".psram_bss")))
