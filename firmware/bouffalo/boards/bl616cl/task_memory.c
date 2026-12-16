// SPDX-License-Identifier: Apache-2.0
/* The Opus decoder needs a 32 KiB stack, exceeding the remaining internal
 * heap during guest creation. Use FreeRTOS's separate stack allocator for
 * this explicit opt-in; keep DMA, task metadata and other stacks internal. */
#include <stdint.h>
#include <stdio.h>

#include "FreeRTOS.h"
#include "esp_heap_caps.h"
#include "task.h"

static bool allocate_psram_stack;

void *pvPortMallocStack(size_t bytes) {
    if (allocate_psram_stack) {
        void *stack = heap_caps_aligned_alloc(portBYTE_ALIGNMENT, bytes, MALLOC_CAP_SPIRAM);
        printf("[audio] Opus stack: %u bytes in PSRAM at %p\r\n", (unsigned)bytes, stack);
        return stack;
    }
    return pvPortMalloc(bytes);
}

void vPortFreeStack(void *stack) {
    /* SDK vPortFree/kfree accepts both heap regions. */
    vPortFree(stack);
}

BaseType_t mpx_xTaskCreatePinnedToCorePsram(TaskFunction_t function, const char *name, uint32_t stack_bytes,
                                            void *argument, UBaseType_t priority, TaskHandle_t *task, BaseType_t core) {
    (void)core;
    /* This board has one core. Prevent another task creation from observing
     * the temporary allocation policy, including while the new task starts. */
    vTaskSuspendAll();
    allocate_psram_stack = true;
    BaseType_t result = xTaskCreate(function, name, (stack_bytes + sizeof(StackType_t) - 1U) / sizeof(StackType_t),
                                    argument, priority, task);
    allocate_psram_stack = false;
    (void)xTaskResumeAll();
    return result;
}
