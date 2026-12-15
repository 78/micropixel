// SPDX-License-Identifier: Apache-2.0
#include <stdio.h>

#include "FreeRTOS.h"
#include "task.h"

void __wrap___assert_no_args(void) {
    printf("[micropixel] assertion caller=%p task=%s\r\n", __builtin_return_address(0), pcTaskGetName(NULL));
    configASSERT(0);
    for (;;) {
    }
}
