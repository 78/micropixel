// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "touch.h"
int gt911_i2c_init(touch_coord_t*);
int mpx_gt911_read(uint8_t*, touch_coord_t*, uint8_t*, uint8_t);
