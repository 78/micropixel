// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/http3_stop.hpp"

#include <cerrno>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/sys.h"
#include "sys/select.h"

namespace micropixel::platform::candis {
std::timed_mutex& Http3StopMutex() {
    static std::timed_mutex gate;
    return gate;
}
}  // namespace micropixel::platform::candis

namespace {

constexpr char kTag[] = "candis_http3";
// Event bits of the pinned 1.6.2 client, distinct from the stream wait masks.
constexpr EventBits_t kAsyncStopped = 1U << 5;
constexpr EventBits_t kLoopStopped = 1U << 6;

// The Host owns one async client, and does not construct its successor until
// destruction of the old one completes. A select semaphore is task-local and
// may only be signalled while the worker is inside our select scope.
std::mutex select_mutex;
sys_sem_t* selecting{};

}  // namespace

extern "C" int candis_http3_select(int nfds, fd_set* reads, fd_set* writes, fd_set* errors, timeval* timeout) {
    auto* sem = sys_thread_sem_get();
    if (sem == nullptr) {
        errno = ENOMEM;
        return -1;
    }
    {
        std::lock_guard lock(select_mutex);
        selecting = sem;
    }
    const int result = select(nfds, reads, writes, errors, timeout);
    const int saved_errno = errno;
    {
        std::lock_guard lock(select_mutex);
        selecting = nullptr;
    }
    errno = saved_errno;
    return result;
}

extern "C" EventBits_t candis_http3_wait_bits(EventGroupHandle_t group, EventBits_t bits, BaseType_t clear,
                                              BaseType_t all, TickType_t timeout) {
    if ((bits != kLoopStopped && bits != kAsyncStopped) || timeout != pdMS_TO_TICKS(1000)) {
        return xEventGroupWaitBits(group, bits, clear, all, timeout);
    }
    EventBits_t result;
    {
        std::lock_guard gate(micropixel::platform::candis::Http3StopMutex());
        result = xEventGroupWaitBits(group, bits, clear, all, timeout);
    }
    if (bits == kLoopStopped && (result & bits) == 0) {
        ESP_LOGW(kTag, "waiting for HTTP/3 worker to exit before transport cleanup");
        // The owner remains alive even if the worker is slow. The board can sleep
        // during this recovery wait: elapsed ticks can no longer trigger deletion.
        do {
            {
                std::lock_guard lock(select_mutex);
                if (selecting != nullptr) {
                    sys_sem_signal(selecting);
                }
            }
            result = xEventGroupWaitBits(group, bits, clear, all, pdMS_TO_TICKS(5000));
        } while ((result & bits) == 0);
    }
    return result;
}
