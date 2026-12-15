/* SPDX-License-Identifier: Apache-2.0 */
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "bflb_mtimer.h"
#include "console.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "mm.h"
#include "timers.h"

/* ESP-IDF permits free() on heap_caps allocations. Return native SDK
 * allocator pointers so unmodified Bundle readers keep that contract. */
void *heap_caps_aligned_alloc(size_t alignment, size_t size, uint32_t caps) {
    if (alignment < sizeof(void *)) alignment = sizeof(void *);
    if (!size || (alignment & (alignment - 1U)) || alignment > 256U) return NULL;
    uint32_t flags = caps & MALLOC_CAP_SPIRAM ? MM_FLAG_HEAP_PSRAM_0 : MM_FLAG_HEAP_OCRAM_0;
    uint32_t code = 1U;
    for (size_t a = 4U; a < alignment; a <<= 1U) ++code;
    flags |= code << MM_FLAG_ALIGN_SHIFT;
    return kmalloc(size, flags);
}
void *heap_caps_malloc(size_t size, uint32_t caps) { return heap_caps_aligned_alloc(8U, size, caps); }
void *heap_caps_calloc(size_t count, size_t size, uint32_t caps) {
    if (size && count > SIZE_MAX / size) return NULL;
    void *memory = heap_caps_malloc(count * size, caps);
    if (memory) memset(memory, 0, count * size);
    return memory;
}
void heap_caps_free(void *memory) { kfree(memory); }
void *heap_caps_realloc(void *memory, size_t size, uint32_t caps) {
    if (!size) {
        heap_caps_free(memory);
        return NULL;
    }
    void *replacement = heap_caps_malloc(size, caps);
    if (!replacement) return NULL;
    if (memory) {
        size_t old_size = kmalloc_size(memory);
        memcpy(replacement, memory, old_size < size ? old_size : size);
        heap_caps_free(memory);
    }
    return replacement;
}
static uint32_t heap_id(uint32_t caps) { return caps & MALLOC_CAP_SPIRAM ? MM_HEAP_PSRAM_0 : MM_HEAP_OCRAM_0; }
size_t heap_caps_get_free_size(uint32_t caps) { return kfree_size(heap_id(caps)); }
size_t heap_caps_get_largest_free_block(uint32_t caps) { return kmax_free_size(heap_id(caps)); }
size_t heap_caps_get_total_size(uint32_t caps) {
    mm_heap_t *heap = g_mem_manager.heaps[heap_id(caps)];
    return heap ? heap->total_size : 0;
}
size_t heap_caps_get_minimum_free_size(uint32_t caps) {
    static size_t minimum[2] = {SIZE_MAX, SIZE_MAX};
    unsigned index = (caps & MALLOC_CAP_SPIRAM) != 0U;
    size_t free = heap_caps_get_free_size(caps);
    taskENTER_CRITICAL();
    if (free < minimum[index]) minimum[index] = free;
    size_t result = minimum[index];
    taskEXIT_CRITICAL();
    return result;
}
bool heap_caps_check_integrity_all(bool print_errors) {
    (void)print_errors;
    for (unsigned i = 0; i < CONFIG_MM_HEAP_COUNT; ++i) {
        mm_heap_t *heap = g_mem_manager.heaps[i];
        if (!heap || !heap->is_active) continue;
        for (unsigned j = 0; j < g_mem_manager.allocator_count; ++j) {
            mm_allocator_t *allocator = g_mem_manager.allocators[j];
            if (allocator && allocator->allocator_id == heap->allocator_id && allocator->validate_pool &&
                allocator->validate_pool(heap) != 0)
                return false;
        }
    }
    return true;
}
const char *esp_err_to_name(esp_err_t error) {
    switch (error) {
        case ESP_OK:
            return "OK";
        case ESP_ERR_NO_MEM:
            return "NO_MEMORY";
        case ESP_ERR_INVALID_ARG:
            return "INVALID_ARGUMENT";
        case ESP_ERR_INVALID_STATE:
            return "INVALID_STATE";
        case ESP_ERR_NOT_FOUND:
            return "NOT_FOUND";
        case ESP_ERR_TIMEOUT:
            return "TIMEOUT";
        default:
            return "IO_ERROR";
    }
}
void micropixel_port_log(const char *level, const char *tag, const char *format, ...) {
    char line[320];
    int prefix = snprintf(line, sizeof(line), "[%s] %s: ", level, tag);
    if (prefix < 0 || (size_t)prefix >= sizeof(line)) return;
    va_list args;
    va_start(args, format);
    vsnprintf(line + prefix, sizeof(line) - prefix, format, args);
    va_end(args);
    mpx_console_line(line);
}

struct mpx_timer {
    TimerHandle_t native;
    esp_timer_cb_t callback;
    void *argument;
    uint64_t deadline;
    uint64_t period;
    bool active;
};
int64_t esp_timer_get_time(void) { return (int64_t)bflb_mtimer_get_time_us(); }
static TickType_t delay_ticks(uint64_t us) {
    uint64_t ticks = (us * configTICK_RATE_HZ + 999999U) / 1000000U;
    return ticks == 0 ? 1 : ticks > portMAX_DELAY - 1U ? portMAX_DELAY - 1U : (TickType_t)ticks;
}
static void timer_fire(TimerHandle_t native) {
    struct mpx_timer *timer = pvTimerGetTimerID(native);
    taskENTER_CRITICAL();
    bool fire = timer->active;
    uint64_t now = (uint64_t)esp_timer_get_time();
    if (fire && timer->period) {
        timer->deadline +=
            ((now >= timer->deadline ? (now - timer->deadline) / timer->period : 0U) + 1U) * timer->period;
        uint64_t delay = timer->deadline > now ? timer->deadline - now : 1U;
        if (xTimerChangePeriod(native, delay_ticks(delay), 0) != pdPASS) timer->active = false;
    } else {
        timer->active = false;
    }
    taskEXIT_CRITICAL();
    if (fire) timer->callback(timer->argument);
}
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    if (!args || !args->callback || !out) return ESP_ERR_INVALID_ARG;
    struct mpx_timer *timer = heap_caps_calloc(1U, sizeof(*timer), MALLOC_CAP_INTERNAL);
    if (!timer) return ESP_ERR_NO_MEM;
    timer->callback = args->callback;
    timer->argument = args->arg;
    timer->native = xTimerCreate(args->name ? args->name : "mpx_timer", 1U, pdFALSE, timer, timer_fire);
    if (!timer->native) {
        heap_caps_free(timer);
        return ESP_ERR_NO_MEM;
    }
    *out = timer;
    return ESP_OK;
}
esp_err_t esp_timer_restart_at(esp_timer_handle_t timer, uint64_t period, uint64_t deadline) {
    if (!timer) return ESP_ERR_INVALID_ARG;
    taskENTER_CRITICAL();
    timer->period = period;
    timer->deadline = deadline;
    timer->active = true;
    uint64_t now = (uint64_t)esp_timer_get_time();
    BaseType_t result = xTimerChangePeriod(timer->native, delay_ticks(deadline > now ? deadline - now : 1U), 0);
    if (result != pdPASS) timer->active = false;
    taskEXIT_CRITICAL();
    return result == pdPASS ? ESP_OK : ESP_FAIL;
}
esp_err_t esp_timer_start_once_at(esp_timer_handle_t timer, uint64_t deadline) {
    return esp_timer_restart_at(timer, 0, deadline);
}
esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t delay) {
    return esp_timer_start_once_at(timer, (uint64_t)esp_timer_get_time() + delay);
}
esp_err_t esp_timer_start_periodic_at(esp_timer_handle_t timer, uint64_t period, uint64_t deadline) {
    return period ? esp_timer_restart_at(timer, period, deadline) : ESP_ERR_INVALID_ARG;
}
esp_err_t esp_timer_start_periodic(esp_timer_handle_t timer, uint64_t period) {
    return esp_timer_start_periodic_at(timer, period, (uint64_t)esp_timer_get_time() + period);
}
esp_err_t esp_timer_restart(esp_timer_handle_t timer, uint64_t delay) {
    return esp_timer_restart_at(timer, timer ? timer->period : 0U, (uint64_t)esp_timer_get_time() + delay);
}
bool esp_timer_is_active(esp_timer_handle_t timer) { return timer && timer->active; }
esp_err_t esp_timer_get_expiry_time(esp_timer_handle_t timer, uint64_t *out) {
    if (!timer || !out || !timer->active) return ESP_ERR_INVALID_STATE;
    taskENTER_CRITICAL();
    *out = timer->deadline;
    taskEXIT_CRITICAL();
    return ESP_OK;
}
esp_err_t esp_timer_stop(esp_timer_handle_t timer) {
    if (!timer) return ESP_ERR_INVALID_ARG;
    taskENTER_CRITICAL();
    bool active = timer->active;
    timer->active = false;
    taskEXIT_CRITICAL();
    if (!active) return ESP_ERR_INVALID_STATE;
    return xTimerStop(timer->native, 0) == pdPASS ? ESP_OK : ESP_FAIL;
}
static void timer_barrier(void *context, uint32_t ignored) {
    (void)ignored;
    xSemaphoreGive((SemaphoreHandle_t)context);
}
esp_err_t esp_timer_stop_blocking(esp_timer_handle_t timer, TickType_t timeout) {
    if (!timer) return ESP_ERR_INVALID_ARG;
    esp_err_t result = esp_timer_stop(timer);
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) return result;
    StaticSemaphore_t storage;
    SemaphoreHandle_t barrier = xSemaphoreCreateBinaryStatic(&storage);
    if (xTimerPendFunctionCall(timer_barrier, barrier, 0, portMAX_DELAY) != pdPASS) return ESP_FAIL;
    /* The queued callback owns a pointer to storage: always drain before returning. */
    (void)timeout;
    return xSemaphoreTake(barrier, portMAX_DELAY) == pdTRUE ? ESP_OK : ESP_FAIL;
}
esp_err_t esp_timer_delete(esp_timer_handle_t timer) {
    if (!timer) return ESP_ERR_INVALID_ARG;
    esp_err_t status = esp_timer_stop_blocking(timer, portMAX_DELAY);
    if (status != ESP_OK) return status;
    if (xTimerDelete(timer->native, portMAX_DELAY) != pdPASS) return ESP_FAIL;
    heap_caps_free(timer);
    return ESP_OK;
}

static StaticSemaphore_t lv_mutex_storage;
static SemaphoreHandle_t lv_mutex;
esp_err_t esp_lv_adapter_lock(int timeout_ms) {
    if (!lv_mutex) lv_mutex = xSemaphoreCreateRecursiveMutexStatic(&lv_mutex_storage);
    return xSemaphoreTakeRecursive(lv_mutex, timeout_ms < 0 ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms)) == pdTRUE
               ? ESP_OK
               : ESP_ERR_TIMEOUT;
}
void esp_lv_adapter_unlock(void) { xSemaphoreGiveRecursive(lv_mutex); }
