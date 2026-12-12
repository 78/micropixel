// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/haptic_actuator.hpp"

#include <algorithm>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "platform/boards/candis/board_config.hpp"
#include "work/task_policy.hpp"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_motor";

}  // namespace

MotorActuator::~MotorActuator() {
    if (worker_ != nullptr) {
        requested_.store(kNoRequest);
        xTaskNotifyGive(worker_);
        (void)xSemaphoreTake(stopped_, portMAX_DELAY);
#ifdef CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
        vTaskDeleteWithCaps(worker_);
#else
        vTaskDelete(worker_);
#endif
        worker_ = nullptr;
    }
    if (stopped_ != nullptr) {
        vSemaphoreDelete(stopped_);
    }
    if (parked_ != nullptr) {
        vSemaphoreDelete(parked_);
    }
}

esp_err_t MotorActuator::Initialize() {
    if (worker_ != nullptr) {
        return ESP_OK;
    }
    // The gate has an external pull-down; keep the switch off until a PWM is configured.
    ESP_RETURN_ON_ERROR(gpio_set_level(board::kMotorPwm, 0), kTag, "preset motor gate");
    ledc_timer_config_t timer{};
    timer.speed_mode = kSpeedMode;
    timer.duty_resolution = kResolution;
    timer.timer_num = kTimer;
    timer.freq_hz = board::kMotorFrequencyHz;
    timer.clk_cfg = LEDC_AUTO_CLK;
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), kTag, "configure motor timer");
    ledc_channel_config_t channel{};
    channel.gpio_num = board::kMotorPwm;
    channel.speed_mode = kSpeedMode;
    channel.channel = kChannel;
    channel.timer_sel = kTimer;
    channel.duty = 0U;
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), kTag, "configure motor PWM");
    stopped_ = xSemaphoreCreateBinaryStatic(&stopped_storage_);
    parked_ = xSemaphoreCreateBinaryStatic(&parked_storage_);
    TaskHandle_t worker = nullptr;
#ifdef CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    const BaseType_t created =
        xTaskCreatePinnedToCoreWithCaps(Worker, "candis_motor", kWorkerStackBytes, this, kWorkerPriority, &worker,
                                        task_policy::kSystemCore, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    const BaseType_t created = xTaskCreatePinnedToCore(Worker, "candis_motor", kWorkerStackBytes, this, kWorkerPriority,
                                                       &worker, task_policy::kSystemCore);
#endif
    ESP_RETURN_ON_FALSE(created == pdPASS, ESP_ERR_NO_MEM, kTag, "create motor worker");
    worker_.store(worker, std::memory_order_release);
    return ESP_OK;
}

esp_err_t MotorActuator::SetStrength(uint16_t strength_per_mille) {
    if (worker_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    uint16_t previous = requested_.load();
    const uint16_t strength = std::min<uint16_t>(strength_per_mille, 1000U);
    do {
        if (previous == kPark || previous == kNoRequest) {
            return strength == 0U ? ESP_OK : ESP_ERR_INVALID_STATE;
        }
    } while (!requested_.compare_exchange_weak(previous, strength));
    xTaskNotifyGive(worker_);
    return ESP_OK;
}

uint32_t MotorActuator::DutyPercent(uint16_t strength_per_mille) {
    const uint32_t percent = std::max<uint32_t>(1U, strength_per_mille / 10U);
    const uint32_t span = 100U - kMinimumDutyPercent;
    return kMinimumDutyPercent + span * (percent - 1U) / 99U;
}

void MotorActuator::Worker(void* context) {
    auto& actuator = *static_cast<MotorActuator*>(context);
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            // A burst of requests is collapsed into the newest value.
            const uint32_t sequence = actuator.park_request_seq_.load(std::memory_order_acquire);
            const uint16_t strength = actuator.requested_.load();
            if (strength == kNoRequest) {
                (void)actuator.StopMotor();
                (void)xSemaphoreGive(actuator.stopped_);
                vTaskSuspend(nullptr);
                continue;
            }
            if (sequence != actuator.park_done_seq_.load(std::memory_order_relaxed)) {
                actuator.WaitOutKick();
                const esp_err_t stopped = actuator.Drive(0U);
                const esp_err_t lowered = actuator.LowerRail();
                actuator.park_status_.store(lowered != ESP_OK ? lowered : stopped, std::memory_order_release);
                actuator.park_done_seq_.store(sequence, std::memory_order_release);
                (void)xSemaphoreGive(actuator.parked_);
                continue;  // A second request may have arrived during the rail transition.
            }
            if (strength == kPark) {
                break;
            }
            if (strength == 0U) {
                // A pulse that ended inside the kick still gets the full kick: a
                // shorter burst would not be felt at all.
                actuator.WaitOutKick();
                (void)actuator.Drive(0U);
                // BLDO2 stays up for a while so the next pulse does not pay the rail ramp.
                if (!actuator.HoldRail()) {
                    break;  // the linger ran out and the rail is down; wait for the next request
                }
                continue;
            }
            if (!actuator.spinning_) {
                const esp_err_t status = actuator.Drive(1000U);
                if (status != ESP_OK) {
                    ESP_LOGW(kTag, "motor request failed: %s", esp_err_to_name(status));
                    break;  // wait for the next request instead of spinning on a fault
                }
                actuator.kick_started_us_ = esp_timer_get_time();
            }
            if (actuator.InKick()) {
                actuator.WaitOutKick();
                continue;  // re-read: settle, follow a newer strength, or stop
            }
            // Up to speed: follow the requested strength from here on.
            const esp_err_t status = actuator.Drive(strength);
            if (status != ESP_OK) {
                ESP_LOGW(kTag, "motor request failed: %s", esp_err_to_name(status));
            }
            if (status != ESP_OK || actuator.requested_.load() == strength) {
                break;
            }
        }
    }
}

bool MotorActuator::InKick() const {
    return spinning_ && esp_timer_get_time() - kick_started_us_ < static_cast<int64_t>(kKickMs) * 1000;
}

void MotorActuator::WaitOutKick() {
    for (;;) {
        const int64_t remaining_us = kick_started_us_ + static_cast<int64_t>(kKickMs) * 1000 - esp_timer_get_time();
        if (!spinning_ || remaining_us <= 0) {
            return;
        }
        // A newer request wakes the wait early; the caller re-reads it afterwards and
        // comes back here until the kick has lasted.
        const auto ticks = pdMS_TO_TICKS(static_cast<uint32_t>(remaining_us + 999) / 1000);
        (void)ulTaskNotifyTake(pdTRUE, std::max<TickType_t>(1U, ticks));
    }
}

bool MotorActuator::HoldRail() {
    // Returns true when a request arrived during the linger; otherwise the rail is
    // lowered after the linger so an idle board does not keep BLDO2 raised.
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kRailLingerMs)) != 0) {
        return true;
    }
    if (requested_.load() == 0U) {
        (void)LowerRail();
        return false;
    }
    return true;
}

esp_err_t MotorActuator::Drive(uint16_t strength_per_mille) {
    if (strength_per_mille != 0U) {
        if (!rail_on_) {
            ESP_RETURN_ON_ERROR(ledc_stop(kSpeedMode, kChannel, 0U), kTag, "hold motor gate low");
            ESP_RETURN_ON_ERROR(power_.EnableRail(Rail::kMotor), kTag, "enable motor supply");
            rail_on_ = true;
        }
        const uint32_t duty = ((1U << kResolution) - 1U) * DutyPercent(strength_per_mille) / 100U;
        esp_err_t status = ledc_set_duty(kSpeedMode, kChannel, duty);
        if (status == ESP_OK) {
            status = ledc_update_duty(kSpeedMode, kChannel);
        }
        spinning_ = status == ESP_OK;
        if (status != ESP_OK) {
            (void)ledc_stop(kSpeedMode, kChannel, 0U);
        }
        return status;
    }
    spinning_ = false;
    return ledc_stop(kSpeedMode, kChannel, 0U);
}

esp_err_t MotorActuator::LowerRail() {
    if (!rail_on_) {
        return ESP_OK;
    }
    const esp_err_t supply = power_.DisableRail(Rail::kMotor);
    if (supply == ESP_OK) {
        rail_on_ = false;
    } else {
        ESP_LOGE(kTag, "could not release motor supply: %s", esp_err_to_name(supply));
    }
    return supply;
}

esp_err_t MotorActuator::StopMotor() {
    spinning_ = false;
    if (!rail_on_) {
        return ESP_OK;
    }
    const esp_err_t gate = ledc_stop(kSpeedMode, kChannel, 0U);
    return LowerRail() == ESP_OK ? gate : ESP_FAIL;
}

esp_err_t MotorActuator::Suspend() {
    if (worker_.load(std::memory_order_acquire) == nullptr || parked_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    // Each park gets its own sequence number; a completion bearing an older one (left
    // over from a request whose wait timed out) is drained and not counted.
    requested_.store(kPark);
    const uint32_t sequence = ++park_request_seq_;
    xTaskNotifyGive(worker_.load(std::memory_order_acquire));
    // A transition that was already running finishes first; the worker parks afterwards.
    const TickType_t started = xTaskGetTickCount();
    constexpr TickType_t timeout = pdMS_TO_TICKS(kParkWaitMs);
    while (park_done_seq_.load(std::memory_order_acquire) != sequence) {
        const TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= timeout) {
            return ESP_ERR_TIMEOUT;
        }
        (void)xSemaphoreTake(parked_, timeout - elapsed);
    }
    return park_status_.load(std::memory_order_acquire);
}

esp_err_t MotorActuator::Resume() {
    uint16_t parked = kPark;
    (void)requested_.compare_exchange_strong(parked, 0U);
    return worker_.load(std::memory_order_acquire) != nullptr ? ESP_OK : ESP_ERR_INVALID_STATE;
}
}  // namespace micropixel::platform::candis
