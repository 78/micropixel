#pragma once

#include <atomic>
#include <cstdint>

#include "device/contracts/power.hpp"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "platform/boards/candis/board_config.hpp"
#include "platform/buses/i2c_executor.hpp"
#include "platform/drivers/power/tg28_esp.hpp"

namespace micropixel::platform::candis {

// The power key of the Candis: PWRON belongs to the PMU and has no line to the SoC. The
// PMU reports a short press as an interrupt on the open-drain line it shares with the RTC.
//
// PWRON and the charger fault sources share the PMU output. A fault or the RTC
// can hold the line low. A one-shot recheck covers that interval; the battery job
// also checks the line if an interrupt or timer job could not be queued.
//
// A short press is handed to the Host as a power-button click: it puts a running board
// to sleep and wakes a sleeping one, because the same PMU interrupt line is the light
// sleep wake source. Plugging in a USB supply raises the PMU's VBUS-insert interrupt on
// the same line and wakes the board too. A press held for six seconds switches the PMU
// off by itself; the firmware is not part of that.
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
    // The Host's power-button click sink; the return value tells whether the Host
    // started a power transition for this click.
    void SetShortPressSink(device::PowerButtonSink sink, void* context);
    // Charger faults share the PMU interrupt line. Before a sleep the line has to be
    // released, which means acknowledging those latched bits; this sink receives them
    // first so the charge policy can keep the fault in mind across the sleep. Runs on
    // the I2C executor, before the bits are cleared.
    using LatchedFaultSink = void (*)(void* context, uint32_t fault_bits);
    void SetLatchedFaultSink(LatchedFaultSink sink, void* context);

    // The board brackets a screen-off interval with the transition calls.
    //  - BeginSleepTransition(): clicks are no longer forwarded; the interrupt that
    //    wakes the board must not read as the next click.
    //  - PrepareForLightSleep(): arms the low-level wake detector once the shared
    //    line is released. A new wake event during entry cancels the transition.
    //  - FinishSleepTransition(): removes the wake source, acknowledges the interrupt that
    //    ended the sleep and keeps clicks suppressed for a short guard window.
    void BeginSleepTransition();
    [[nodiscard]] esp_err_t PrepareForLightSleep();
    // While the station remains online, the ordinary GPIO ISR and I2C worker
    // can identify a PWRON or VBUS event and unblock the Host power task.
    [[nodiscard]] esp_err_t WaitForConnectedWake();
    void FinishSleepTransition();

   private:
    // A key event within this time after Start() belongs to switching the board on.
    static constexpr int64_t kBootGuardUs = 5LL * 1000LL * 1000LL;
    // Clicks this long after a wake are the wake press itself, not a new request.
    static constexpr int64_t kWakeGuardUs = 2LL * 1000LL * 1000LL;
    // A key event this soon after the sleep request began is the release of the press that
    // asked for the sleep, not a wake request: it arrives as a second latched short press
    // and used to abort the cycle or end connected standby within a second.
    static constexpr int64_t kSleepReleaseSettleUs = 1500LL * 1000LL;
    static constexpr uint64_t kHeldLineRecheckUs = 100'000U;
    // How often the standby task looks at the PMU while the chip auto-sleeps. The key is
    // found by this recheck rather than by a GPIO level wake, so it bounds the press-to-wake
    // latency; 200 ms keeps a timer wake roughly every 5th of a second.
    static constexpr uint32_t kStandbyRecheckMs = 200U;
    static constexpr uint32_t kKeyEvent =
        drivers::Tg28EspInterrupt::kPowerOnShort | drivers::Tg28EspInterrupt::kPowerOnLong;
    // Raised on the same line when a USB supply is plugged in; it wakes a sleeping board.
    static constexpr uint32_t kVbusEvent = drivers::Tg28EspInterrupt::kVbusInsert;
    static constexpr uint32_t kWakeEvents = drivers::Tg28EspInterrupt::kPowerOnShort | kVbusEvent;
    static constexpr uint32_t kLineReleases = 3U;
    static constexpr uint32_t kLineReleaseDelayMs = 2U;

    static void IRAM_ATTR OnInterrupt(void* argument);    static void PostRecheckIfLow(void* context);
    static esp_err_t ProcessEntry(void* context);
    static esp_err_t ReleaseLineEntry(void* context);
    static esp_err_t AcknowledgeWakeEntry(void* context);
    // I2C executor only.
    void ProcessOnExecutor();
    void ReadKeyEvents();
    // Leaves a newly arrived wake event latched for AcknowledgeWake().
    [[nodiscard]] esp_err_t ReleaseLine();
    // True while a key event is the release of the press that started this sleep cycle.
    [[nodiscard]] bool IsSleepPressRelease(int64_t now_us) const;
    void AcknowledgeWake();

    buses::I2cExecutor& executor_;
    esp_timer_handle_t recheck_timer_{};
    // Cleared on the executor before stopping the timer.
    drivers::Tg28Esp* chip_{};
    std::atomic<device::PowerButtonSink> sink_{};
    std::atomic<void*> sink_context_{};
    std::atomic<LatchedFaultSink> fault_sink_{};
    std::atomic<void*> fault_sink_context_{};
    std::atomic<bool> work_pending_{false};
    int64_t armed_at_us_{};
    // When the current sleep cycle began; the release window is measured from here.
    std::atomic<int64_t> sleep_transition_at_us_{0};
    std::atomic<bool> edge_during_boot_{false};
    // Set by the board for the whole sleep cycle; the guard window cannot be timed from
    // before the sleep, so it is started by the wake itself.
    enum class KeyMode : uint8_t { kAwake, kTransition, kConnectedStandby };
    std::atomic<KeyMode> mode_{KeyMode::kAwake};
    StaticSemaphore_t standby_signal_storage_{};
    SemaphoreHandle_t standby_signal_{xSemaphoreCreateBinaryStatic(&standby_signal_storage_)};
    bool wake_gpio_armed_{};  // Sleep owner only.
    std::atomic<int64_t> suppress_clicks_until_us_{0};
    // Worker-only state. A failed W1C can still have reached the chip.
    bool retry_interrupt_{};
    int64_t short_press_us_{};
};

}  // namespace micropixel::platform::candis
