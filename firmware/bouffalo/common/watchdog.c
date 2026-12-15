/* SPDX-License-Identifier: Apache-2.0 */
#include "runtime/wamr/watchdog.h"

#include "esp_timer.h"
#include "task.h"

/* Only one AppSession exists. The timer reads this state under the AP's
 * scheduler critical section; no ELF thread-local storage is required. */
static struct {
    wasm_module_inst_t instance;
    esp_timer_handle_t timer;
    TaskHandle_t owner;
    uint64_t deadline;
    uint32_t quota_ms;
    bool active;
    bool paused;
    bool timed_out;
} watchdog;

static void check_deadline(void *unused) {
    (void)unused;
    wasm_module_inst_t terminate = NULL;
    taskENTER_CRITICAL();
    if (watchdog.active && !watchdog.paused && (uint64_t)esp_timer_get_time() >= watchdog.deadline) {
        watchdog.timed_out = true;
        terminate = watchdog.instance;
    }
    taskEXIT_CRITICAL();
    if (terminate) wasm_runtime_terminate(terminate);
}
void micropixel_watchdog_checkpoint(void) {
    if (watchdog.owner != xTaskGetCurrentTaskHandle()) return;
    taskENTER_CRITICAL();
    watchdog.paused = false;
    watchdog.deadline = (uint64_t)esp_timer_get_time() + (uint64_t)watchdog.quota_ms * 1000U;
    taskEXIT_CRITICAL();
}
void micropixel_watchdog_pause(void) {
    if (watchdog.owner != xTaskGetCurrentTaskHandle()) return;
    taskENTER_CRITICAL();
    watchdog.paused = true;
    taskEXIT_CRITICAL();
}
void micropixel_watchdog_resume(void) { micropixel_watchdog_checkpoint(); }
bool micropixel_call_with_watchdog(wasm_module_inst_t instance, wasm_exec_env_t env, wasm_function_inst_t function,
                                   uint32_t argc, uint32_t argv[], uint32_t quota_ms, bool *timed_out) {
    esp_timer_create_args_t args = {.callback = check_deadline, .name = "mpx_watchdog"};
    if (esp_timer_create(&args, &watchdog.timer) != ESP_OK) return false;
    watchdog.instance = instance;
    watchdog.owner = xTaskGetCurrentTaskHandle();
    watchdog.quota_ms = quota_ms;
    watchdog.timed_out = false;
    watchdog.active = true;
    micropixel_watchdog_checkpoint();
    if (esp_timer_start_periodic(watchdog.timer, 10000U) != ESP_OK) {
        watchdog.active = false;
        esp_timer_delete(watchdog.timer);
        return false;
    }
    bool result = wasm_runtime_call_wasm(env, function, argc, argv);
    taskENTER_CRITICAL();
    watchdog.active = false;
    taskEXIT_CRITICAL();
    esp_timer_delete(watchdog.timer);
    if (timed_out) *timed_out = watchdog.timed_out;
    watchdog.owner = NULL;
    return result;
}
