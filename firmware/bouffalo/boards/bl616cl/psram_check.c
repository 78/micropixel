/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>

#include "bflb_efuse.h"
#include "bflb_l1c.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"

/* Called by the supervisor after stopping the Guest. Only touch an allocation
 * owned by this check, leaving the screen buffers and runtime state intact. */
bool micropixel_psram_check(size_t *tested_bytes) {
    bflb_efuse_device_info_type info;
    bflb_efuse_get_device_info(&info);
    printf("[psram] device=%s AP=%lu heap=%lu free=%lu\r\n", info.psram_info_name,
           (unsigned long)((uintptr_t)__psram_limit - (uintptr_t)__ram_psram_start__),
           (unsigned long)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    *tested_bytes = 0;
    if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) return false;
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    /* TLSF rounds large requests into size classes. Leave a full MiB rather
     * than asking just below the walked largest block, which may still round
     * into the next class and fail despite enough raw free bytes. */
    if (largest <= 512U * 1024U) return false;
    const size_t size = (largest - 256U * 1024U) & ~(size_t)63U;
    uint32_t *memory = heap_caps_aligned_alloc(64U, size, MALLOC_CAP_SPIRAM);
    if (memory == NULL) {
        printf("[psram] allocation failed requested=%lu largest=%lu\r\n", (unsigned long)size, (unsigned long)largest);
        return false;
    }
    printf("[psram] checking %p..%p bytes=%lu\r\n", memory, (uint8_t *)memory + size, (unsigned long)size);
    bool good = esp_ptr_external_ram(memory) && esp_ptr_external_ram((const void *)((uintptr_t)memory & 0x7fffffffU));
    for (unsigned pass = 0; pass < 2 && good; ++pass) {
        const uint32_t salt = pass ? 0xa5a55a5aU : 0x5a5aa5a5U;
        for (size_t i = 0; i < size / sizeof(*memory); ++i) {
            memory[i] = (uint32_t)(uintptr_t)&memory[i] ^ salt;
        }
        /* Force reads from PSRAM: a cache-only check could miss address aliasing
         * or faulty memory above the previous allocation limit. */
        bflb_l1c_dcache_clean_invalidate_all();
        for (size_t i = 0; i < size / sizeof(*memory); ++i) {
            const uint32_t expected = (uint32_t)(uintptr_t)&memory[i] ^ salt;
            if (memory[i] != expected) {
                printf("[psram] mismatch address=%p expected=%08lx actual=%08lx\r\n", &memory[i],
                       (unsigned long)expected, (unsigned long)memory[i]);
                good = false;
                break;
            }
        }
    }
    heap_caps_free(memory);
    *tested_bytes = size;
    printf("[psram] %s tested=%lu patterns=2\r\n", good ? "PASS" : "FAIL", (unsigned long)size);
    return good;
}
