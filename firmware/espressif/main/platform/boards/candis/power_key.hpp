// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>

#include "device/contracts/power.hpp"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "platform/boards/candis/board_config.hpp"
#include "platform/boards/candis/power_key_policy.hpp"
#include "platform/buses/i2c_executor.hpp"
#include "platform/drivers/power/tg28_esp.hpp"

namespace micropixel::platform::candis {

// The power key of the Candis: PWRON belongs to the PMU and has no line to the SoC. The
// PMU reports it on the open-drain line it shares with the RTC: a negative edge when the key
// is pressed, a positive edge when it is released, and a long-press event once it has been
// held for the interrupt level (1.5 s). Charger faults share the line.
//
// The key works like the one on a phone, which the two edges make possible without any
// guard window (power_key_policy.hpp holds the rule): while the screen is on, a press that
// is released before the level is a click and puts the board to sleep; a hold to the level
// raises the long press and the Host shows its power menu. While the screen is off, the
// press itself wakes the board. A release never does anything.
//
// The PMU reports the edges by latching an interrupt flag and pulling the line low until
// the flag is read and cleared over I2C. That read runs on the shared I2C executor; the
// one-shot recheck timer and the battery job cover a missed edge and a line that another
// source keeps low. A six-second hold switches the PMU off by itself; the firmware is not
// part of that.
class PowerKey final {
   public:
    explicit PowerKey(buses::I2cExecutor& executor) : executor_(executor) {}
    ~PowerKey();
    PowerKey(const PowerKey&) = delete;
    PowerKey& operator=(const PowerKey&) = delete;

    // Start and Stop run on the board owner task, outside the I2C executor.
    // The shared I2C executor and PMU must outlive this object.
    [[nodiscard]] esp_err_t Start(drivers::Tg28Esp& chip);
    void Stop();
    // Called by the existing periodic battery job on the same I2C executor.
    static void PollOnExecutor(void* context);
    // The Host's sinks: a click is a power-button press, a long press asks for the power
    // menu. The return value tells whether the Host started something for this event.
    void SetShortPressSink(device::PowerButtonSink sink, void* context);
    void SetLongPressSink(device::PowerButtonSink sink, void* context);
    // Charger faults share the PMU interrupt line, and acknowledging them is the only way
    // to release it: before a sleep, so that the wake source can be armed, and while the
    // board runs, so that the line does not stay low over them. This sink receives the
    // bits first, so that the charge policy keeps the fault in mind once its hardware bit
    // is gone. Runs on the I2C executor, before the bits are cleared.
    using LatchedFaultSink = void (*)(void* context, uint32_t fault_bits);
    void SetLatchedFaultSink(LatchedFaultSink sink, void* context);

    // The board brackets a screen-off interval with the transition calls.
    //  - BeginSleepTransition(): the screen is going off. A click ends here; a press from
    //    now on can only ask the board to wake again once it is asleep.
    //  - PrepareForLightSleep(): arms the low-level wake detector once the shared line is
    //    released. The wake is the press itself.
    //  - WaitForConnectedWake(): returns on a press or a USB supply while the station is
    //    online.
    //  - FinishSleepTransition(): the board is awake again. The press that woke it is
    //    already known to the key, so its release is not a click.
    void BeginSleepTransition();
    [[nodiscard]] esp_err_t PrepareForLightSleep();
    [[nodiscard]] esp_err_t WaitForConnectedWake();
    void FinishSleepTransition();
    // True after PrepareForLightSleep() when the key was pressed after the screen started
    // going off: the board owner skips the sleep and restores instead. Sleep owner only.
    [[nodiscard]] bool WakeRequestedDuringTransition() const { return wake_requested_.load(std::memory_order_acquire); }

   private:
    // A key event within this time after Start() belongs to switching the board on.
    static constexpr int64_t kBootGuardUs = 5LL * 1000LL * 1000LL;
    // The hold time at which the PMU raises its long-press interrupt (REG27 IRQLEVEL).
    static constexpr int64_t kLongHoldUs = 1500LL * 1000LL;
    static constexpr uint64_t kHeldLineRecheckUs = 100'000U;
    // How often the standby task looks at the PMU while the chip auto-sleeps. The key is
    // found by this recheck rather than by a GPIO level wake, so it bounds the press-to-wake
    // latency; 200 ms keeps a timer wake roughly every 5th of a second.
    static constexpr uint32_t kStandbyRecheckMs = 200U;
    // Press, release and the long press. The PMU's own "short press" event is left
    // disabled: it is raised for both edges and says which one not.
    static constexpr uint32_t kPressEdge = drivers::Tg28EspInterrupt::kPowerOnFalling;
    static constexpr uint32_t kReleaseEdge = drivers::Tg28EspInterrupt::kPowerOnRising;
    static constexpr uint32_t kLongHold = drivers::Tg28EspInterrupt::kPowerOnLong;
    static constexpr uint32_t kKeyEvent = kPressEdge | kReleaseEdge | kLongHold;
    // Raised on the same line when a USB supply is plugged in; it wakes a sleeping board.
    static constexpr uint32_t kVbusEvent = drivers::Tg28EspInterrupt::kVbusInsert;
    // Everything this class acknowledges, so that the line is released by whoever reads it.
    static constexpr uint32_t kAcknowledged = kKeyEvent | kVbusEvent | drivers::Tg28EspInterrupt::kPowerOnShort;
    static constexpr uint32_t kLineReleases = 3U;
    static constexpr uint32_t kLineReleaseDelayMs = 2U;

    static void IRAM_ATTR OnInterrupt(void* argument);
    static void PostRecheckIfLow(void* context);
    static esp_err_t ProcessEntry(void* context);
    static esp_err_t ReleaseLineEntry(void* context);
    static esp_err_t BeginEntry(void* context);
    static esp_err_t EnterStandbyEntry(void* context);
    static esp_err_t AcknowledgeWakeEntry(void* context);
    // I2C executor only.
    void ProcessOnExecutor();
    void ReadKeyEvents();
    // Releases the line for a sleep: charger faults to their sink, key edges to the
    // policy. A press that began after the screen started going off leaves `pending_wake`
    // set in the policy state.
    [[nodiscard]] esp_err_t ReleaseLine();
    // Enters the standby phase once the line is released: the phase changes on the executor,
    // in the same job as the release, so that no key event falls between the two.
    [[nodiscard]] esp_err_t EnterStandby();
    // Ends the sleep cycle on the executor: whatever is still latched is acknowledged and a
    // wake asked for during the screen-off transition is forgotten.
    void AcknowledgeWake();
    // Runs the latched key edges through the policy in their physical order and returns
    // the one action they ask for, in the phase the key is in.
    [[nodiscard]] power_key_policy::Action ApplyEdges(uint32_t events, int64_t now_us);
    // The same in the phase given.
    [[nodiscard]] power_key_policy::Action ApplyEdgesInPhase(uint32_t events, int64_t now_us,
                                                             power_key_policy::Phase phase);
    void Deliver(power_key_policy::Action action, int64_t now_us);

    enum class KeyMode : uint8_t { kAwake, kSleeping, kStandby, kWaking };
    [[nodiscard]] static power_key_policy::Phase PhaseOf(KeyMode mode) {
        switch (mode) {
            case KeyMode::kAwake:
                return power_key_policy::Phase::kAwake;
            case KeyMode::kStandby:
                return power_key_policy::Phase::kStandby;
            case KeyMode::kSleeping:
            case KeyMode::kWaking:
            default:
                return power_key_policy::Phase::kSleeping;
        }
    }

    buses::I2cExecutor& executor_;
    esp_timer_handle_t recheck_timer_{};
    // Cleared on the executor before stopping the timer.
    drivers::Tg28Esp* chip_{};
    std::atomic<device::PowerButtonSink> sink_{};
    std::atomic<void*> sink_context_{};
    std::atomic<device::PowerButtonSink> long_press_sink_{};
    std::atomic<void*> long_press_sink_context_{};
    std::atomic<LatchedFaultSink> fault_sink_{};
    std::atomic<void*> fault_sink_context_{};
    std::atomic<bool> work_pending_{false};
    int64_t armed_at_us_{};
    // When the screen started going off; the standby log gives the wake's distance to it.
    std::atomic<int64_t> sleep_transition_at_us_{0};
    std::atomic<bool> edge_during_boot_{false};
    // Set by the board for the whole sleep cycle.
    std::atomic<KeyMode> mode_{KeyMode::kAwake};
    // Set by ReleaseLine() on the executor, read by the board task right after: the key
    // was pressed after the screen started going off.
    std::atomic<bool> wake_requested_{false};
    StaticSemaphore_t standby_signal_storage_{};
    SemaphoreHandle_t standby_signal_{xSemaphoreCreateBinaryStatic(&standby_signal_storage_)};
    bool wake_gpio_armed_{};  // Sleep owner only.
    // I2C executor only. A failed W1C can still have reached the chip.
    bool retry_interrupt_{};
    power_key_policy::State key_{};
};

}  // namespace micropixel::platform::candis
