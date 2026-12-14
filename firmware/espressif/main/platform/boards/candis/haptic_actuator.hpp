// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>

#include "driver/ledc.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "platform/boards/candis/pmic.hpp"
#include "platform/haptics/timed_haptics_peripheral.hpp"

namespace micropixel::platform::candis {

// Dock vibration motor: a low-side switch on GPIO5 driven by a 20 kHz PWM, fed from
// the PMU's BLDO2 rail. Raising or lowering that rail takes tens of milliseconds, and
// a vibration ends from the Host's timer task, so the switch work runs on a small
// worker and callers of SetStrength only post a request.
//
// The fitted coin motor (rated 2.5 V, 95 mA, 19 ohm) starts only above 2.0 V and
// needs tens of milliseconds to spin up, so the worker shapes every pulse:
//   - the rail stays raised for kRailLingerMs after the motor stops, so a pulse that
//     follows another one skips the rail ramp and starts on time;
//   - a resting motor is driven at full duty for kKickMs before settling at the
//     requested strength, and a pulse that ends inside the kick still lasts the kick;
//   - the strength scale spans kMinimumDutyPercent..100 % so the lowest setting keeps
//     a spinning motor running.
class MotorActuator final : public haptics::HapticActuator {
   public:
    static constexpr uint16_t kNoRequest = 0xffffU;
    // A request the Host cannot make: stop now and lower the rail without the linger.
    static constexpr uint16_t kPark = 0xfffeU;

    explicit MotorActuator(PowerController& power) : power_(power) {}
    MotorActuator(const MotorActuator&) = delete;
    MotorActuator& operator=(const MotorActuator&) = delete;
    ~MotorActuator() override;

    [[nodiscard]] esp_err_t Initialize() override;
    // Asynchronous: returns once the request is queued.
    [[nodiscard]] esp_err_t SetStrength(uint16_t strength_per_mille) override;
    // Stops the motor and lowers BLDO2 at once, for the board's sleep cycle. Waits for the
    // worker to finish the transition and returns the worker's real outcome, so a rail that
    // would not lower reaches the caller instead of a hollow success. The worker stays
    // alive and parked.
    [[nodiscard]] esp_err_t Suspend();
    // Reopens strength requests after a park.
    [[nodiscard]] esp_err_t Resume();

   private:
    static constexpr ledc_mode_t kSpeedMode = LEDC_LOW_SPEED_MODE;
    static constexpr ledc_timer_t kTimer = LEDC_TIMER_0;
    static constexpr ledc_channel_t kChannel = LEDC_CHANNEL_0;
    static constexpr ledc_timer_bit_t kResolution = LEDC_TIMER_10_BIT;
    // The lowest non-zero strength maps here; below it a spinning coin motor stalls.
    static constexpr uint32_t kMinimumDutyPercent = 50U;
    static constexpr uint32_t kKickMs = 40U;
    static constexpr uint32_t kRailLingerMs = 2000U;
    static constexpr uint32_t kParkWaitMs = 200U;
    static constexpr uint32_t kWorkerStackBytes = 3072U;
    static constexpr UBaseType_t kWorkerPriority = 2U;

    static void Worker(void* context);
    static uint32_t DutyPercent(uint16_t strength_per_mille);
    // Raises the rail when needed and applies the duty for `strength_per_mille`;
    // zero releases the switch and leaves the rail up.
    [[nodiscard]] esp_err_t Drive(uint16_t strength_per_mille);
    [[nodiscard]] esp_err_t LowerRail();
    [[nodiscard]] esp_err_t StopMotor();
    // Worker task only.
    [[nodiscard]] bool InKick() const;
    void WaitOutKick();
    // True when a request arrived during the linger.
    [[nodiscard]] bool HoldRail();

    PowerController& power_;
    std::atomic<uint16_t> requested_{0U};
    // Stable for the actuator's life: the worker parks on a sleep request and never exits,
    // so every requester can hand it work directly.
    std::atomic<TaskHandle_t> worker_{};
    // Outcome of the last park, written by the worker before it signals parked_.
    std::atomic<esp_err_t> park_status_{ESP_OK};
    // Sequence numbers pairing a park request with its own completion.
    std::atomic<uint32_t> park_request_seq_{0U};
    std::atomic<uint32_t> park_done_seq_{0U};
    StaticSemaphore_t stopped_storage_{};
    SemaphoreHandle_t stopped_{};
    StaticSemaphore_t parked_storage_{};
    SemaphoreHandle_t parked_{};
    // Worker task only.
    bool rail_on_{};
    bool spinning_{};
    int64_t kick_started_us_{};
};

}  // namespace micropixel::platform::candis
