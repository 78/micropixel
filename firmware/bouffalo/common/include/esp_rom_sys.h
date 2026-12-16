// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdio.h>

#include "bflb_mtimer.h"
#define esp_rom_printf printf
#define esp_rom_delay_us bflb_mtimer_delay_us
