// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/power_key.hpp"

#include <cinttypes>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/boards/candis/pmic.hpp"
#include "platform/gpio/gpio_isr_service.hpp"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_power_key";

}  // namespace

PowerKey::~PowerKey() { Stop(); }

esp_err_t PowerKey::Start(drivers::Tg28Esp& chip, LatchedFaultSink fault_sink, void* fault_context) {
    ESP_RETURN_ON_FALSE(recheck_timer_ == nullptr, ESP_ERR_INVALID_STATE, kTag, "power key already started");
    ESP_RETURN_ON_FALSE(fault_sink != nullptr, ESP_ERR_INVALID_ARG, kTag, "no charger fault receiver");
    // REG41: the two key edges are off after power-on, the long press is on. All reserved
    // bits stay zero. VBUS insert shares the line so that a USB supply wakes a sleeping
    // board.
    constexpr uint32_t required = kKeyEvent | kVbusEvent | kChargeFaultInterrupts;
    ESP_RETURN_ON_ERROR(chip.SetInterruptEnables(required), kTag, "configure key and charger fault interrupts");
    uint32_t enabled = 0U;
    ESP_RETURN_ON_ERROR(chip.ReadInterruptEnables(enabled), kTag, "read back interrupt enables");
    if (enabled != required) {
        ESP_LOGE(kTag, "TG28 IRQ enable mismatch: read 0x%06" PRIx32 ", requested 0x%06" PRIx32, enabled, required);
    }
    ESP_RETURN_ON_FALSE((enabled & kKeyEvent) == kKeyEvent, ESP_ERR_INVALID_RESPONSE, kTag,
                        "power key interrupts unavailable");
    ESP_LOGI(kTag, "TG28 IRQ enables read back 0x%06" PRIx32, enabled);
    // The press that switched the PMU on, or the supply that was plugged in for it, can have
    // left an event pending. Its edges belong to a press that began before the key was
    // watched, so the policy ignores them; they are still cleared here so that the line
    // starts high. Charger fault flags remain latched for the charge policy.
    uint32_t pending = 0U;
    ESP_RETURN_ON_ERROR(chip.ReadInterrupts(pending), kTag, "read the pending interrupts");
    if ((pending & kAcknowledged) != 0U) {
        ESP_LOGI(kTag, "clearing the power events pending at boot: 0x%06" PRIx32, pending & kAcknowledged);
        ESP_RETURN_ON_ERROR(chip.ClearInterrupts(pending & kAcknowledged), kTag, "clear the boot events");
    }
    // The line is pulled up on the board and driven low by the PMU or the RTC.
    gpio_config_t line{};
    line.pin_bit_mask = BIT64(board::kPmuInterrupt);
    line.mode = GPIO_MODE_INPUT;
    line.pull_up_en = GPIO_PULLUP_DISABLE;
    line.pull_down_en = GPIO_PULLDOWN_DISABLE;
    line.intr_type = GPIO_INTR_NEGEDGE;
    ESP_RETURN_ON_ERROR(gpio_config(&line), kTag, "configure the interrupt line");
    ESP_RETURN_ON_ERROR(gpio::EnsureIsrServiceInstalled(), kTag, "install the GPIO interrupt service");
    esp_timer_create_args_t config{};
    config.callback = PostRecheckIfLow;
    config.arg = this;
    config.dispatch_method = ESP_TIMER_TASK;
    config.name = "candis_key";
    ESP_RETURN_ON_ERROR(esp_timer_create(&config, &recheck_timer_), kTag, "create shared IRQ recheck timer");
    chip_ = &chip;
    armed_at_us_ = esp_timer_get_time();
    edge_during_boot_.store(false);
    retry_interrupt_ = false;
    key_ = {};
    wake_requested_.store(false);
    mode_.store(KeyMode::kAwake, std::memory_order_release);
    // The IRQ may be low already. Publish the receiver before any worker can acknowledge it.
    fault_sink_context_.store(fault_context);
    fault_sink_.store(fault_sink, std::memory_order_release);
    const esp_err_t status = gpio_isr_handler_add(board::kPmuInterrupt, OnInterrupt, this);
    if (status != ESP_OK) {
        (void)esp_timer_delete(recheck_timer_);
        recheck_timer_ = nullptr;
        chip_ = nullptr;
        return status;
    }
    // A line already low at installation has no new falling edge to deliver.
    PostRecheckIfLow(this);
    ESP_LOGI(kTag, "armed: a click is a power-button press, a hold raises the long press, a press wakes");
    return ESP_OK;
}

void PowerKey::Stop() {
    if (recheck_timer_ == nullptr) {
        return;
    }
    sink_.store(nullptr);
    long_press_sink_.store(nullptr);
    // The system-core I2C worker shares the GPIO ISR's core on Candis. Removing the
    // handler there also serializes teardown with any register read or rearm in progress.
    const auto run_on_worker = [this](buses::I2cExecutor::Operation operation) {
        esp_err_t status;
        do {
            status = executor_.Invoke(buses::I2cExecutor::Priority::kNormal, operation, this);
            if (status == ESP_ERR_NO_MEM) {
                vTaskDelay(1U);
            }
        } while (status == ESP_ERR_NO_MEM);
        ESP_ERROR_CHECK(status);
    };
    run_on_worker([](void* context) {
        auto& key = *static_cast<PowerKey*>(context);
        key.chip_ = nullptr;
        return gpio_isr_handler_remove(board::kPmuInterrupt);
    });
    ESP_ERROR_CHECK(esp_timer_stop_blocking(recheck_timer_, portMAX_DELAY));
    // The last timer callback or ISR may already have posted a normal-priority job.
    run_on_worker([](void*) { return ESP_OK; });
    ESP_ERROR_CHECK(esp_timer_delete(recheck_timer_));
    recheck_timer_ = nullptr;
    sink_context_.store(nullptr);
    long_press_sink_context_.store(nullptr);
}

void PowerKey::SetShortPressSink(device::PowerButtonSink sink, void* context) {
    sink_context_.store(context);
    sink_.store(sink);
}

void PowerKey::SetLongPressSink(device::PowerButtonSink sink, void* context) {
    long_press_sink_context_.store(context);
    long_press_sink_.store(sink);
}

esp_err_t PowerKey::BeginEntry(void* context) {
    static_cast<PowerKey*>(context)->key_.pending_wake = false;
    return ESP_OK;
}

void PowerKey::BeginSleepTransition() {
    sleep_transition_at_us_.store(esp_timer_get_time(), std::memory_order_release);
    wake_requested_.store(false);
    // A press that landed while the previous wake was still restoring asked to wake a
    // board that was already waking. It has had its effect: a new sleep cycle starts
    // with no request pending, or the board would wake from it at once.
    for (uint32_t attempt = 0U; attempt < 3U; ++attempt) {
        const esp_err_t cleared = executor_.Invoke(buses::I2cExecutor::Priority::kNormal, BeginEntry, this);
        if (cleared != ESP_ERR_NO_MEM && cleared != ESP_ERR_TIMEOUT) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5U));
    }
    mode_.store(KeyMode::kSleeping, std::memory_order_release);
    ESP_LOGI(kTag, "power key: the click is over, a press from now on only wakes");
}

esp_err_t PowerKey::ReleaseLineEntry(void* context) { return static_cast<PowerKey*>(context)->ReleaseLine(); }

esp_err_t PowerKey::EnterStandbyEntry(void* context) { return static_cast<PowerKey*>(context)->EnterStandby(); }

esp_err_t PowerKey::EnterStandby() {
    const esp_err_t status = ReleaseLine();
    if (status == ESP_OK && !key_.pending_wake) {
        // The standby phase starts here, on the executor, between two key jobs. A press the
        // read above did not see is handled by the next job, in the standby phase. Decided
        // on the board's task after the job instead, a press that landed in between was
        // applied to the sleep-entry phase, which only notes it, and had to be repeated.
        (void)xSemaphoreTake(standby_signal_, 0);
        mode_.store(KeyMode::kStandby, std::memory_order_release);
        PostRecheckIfLow(this);
    }
    return status;
}

esp_err_t PowerKey::ReleaseLine() {
    if (chip_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t pending = 0U;
    esp_err_t status = chip_->ReadInterrupts(pending);
    if (status == ESP_OK) {
        const int64_t now_us = esp_timer_get_time();
        // Charger faults latch too and share the line. Monitoring is stopped for the sleep
        // and the charge policy runs again when VBUS returns, so the latched bits are
        // acknowledged here: left alone they hold GPIO0 low and the wake source can never
        // be armed. They are handed to the charge policy first, on this same executor
        // operation, so the policy keeps blocking a current raise until a new charge cycle.
        const uint32_t faults = pending & kChargeFaultInterrupts;
        if (faults != 0U) {
            if (const LatchedFaultSink fault_sink = fault_sink_.load(std::memory_order_acquire);
                fault_sink != nullptr) {
                fault_sink(fault_sink_context_.load(std::memory_order_acquire), faults);
            }
        }
        const uint32_t events = pending & kAcknowledged;
        if (events != 0U) {
            // The screen is going off, so the policy raises nothing; it only notes a press
            // that began after the click, which is a request to wake again.
            (void)ApplyEdges(events, now_us);
        }
        // The fault bits go with the key events in the same write. Left latched they keep
        // the shared line low, and a low line refuses the light sleep: the board then
        // stands by awake instead of sleeping. A failed write is retried by the caller
        // (retry_interrupt_ is set) and everything is read again, so a fault handed over
        // but not yet cleared is handed over once more, which the policy tolerates.
        const uint32_t acknowledge = events | faults;
        if (acknowledge != 0U) {
            status = chip_->ClearInterrupts(acknowledge);
        }
        retry_interrupt_ = status != ESP_OK;
    }
    wake_requested_.store(key_.pending_wake, std::memory_order_release);
    return status;
}

esp_err_t PowerKey::PrepareForLightSleep() {
    for (uint32_t attempt = 0U; attempt < kLineReleases; ++attempt) {
        esp_err_t status = executor_.Invoke(buses::I2cExecutor::Priority::kNormal, ReleaseLineEntry, this);
        if (status != ESP_OK) {
            return status;
        }
        if (gpio_get_level(board::kPmuInterrupt) != 0) {
            if (wake_gpio_armed_) {
                return ESP_OK;
            }
            // The wake detector uses the same interrupt-type register as the CPU ISR.
            // The TG28 holds the line low until a task clears its latched status over I2C.
            ESP_RETURN_ON_ERROR(gpio_intr_disable(board::kPmuInterrupt), kTag, "mask GPIO0 CPU interrupt");
            wake_gpio_armed_ = true;
            status = gpio_wakeup_enable(board::kPmuInterrupt, GPIO_INTR_LOW_LEVEL);
            if (status == ESP_OK) {
                status = esp_sleep_enable_gpio_wakeup();
            }
            return status;
        }
        if (attempt + 1U < kLineReleases) {
            vTaskDelay(pdMS_TO_TICKS(kLineReleaseDelayMs));
        }
    }
    ESP_LOGW(kTag, "power key line stayed low; another interrupt source holds it");
    return ESP_ERR_INVALID_STATE;
}

esp_err_t PowerKey::WaitForConnectedWake() {
    // A full executor queue reports ESP_ERR_NO_MEM, and the standby entry is the busiest
    // moment on that queue (touch, battery and Dock all post to it). Treating that as a
    // failure skipped the whole standby and the board appeared to wake by itself
    // instantly, so the release is retried before the wait is given up on.
    esp_err_t status = ESP_FAIL;
    for (uint32_t attempt = 0U; attempt < 3U; ++attempt) {
        status = executor_.Invoke(buses::I2cExecutor::Priority::kNormal, EnterStandbyEntry, this);
        if (status != ESP_ERR_NO_MEM && status != ESP_ERR_TIMEOUT) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5U));
    }
    ESP_RETURN_ON_ERROR(status, kTag, "release the line before connected standby");
    if (wake_requested_.load(std::memory_order_acquire)) {
        // A quick second tap, as on a phone: the screen goes off and comes straight back.
        ESP_LOGI(kTag, "the key was pressed while the screen was going off: waking again");
        return ESP_OK;
    }
    // The standby phase was entered by the job above. The battery poll is suspended with
    // the display: cover a missed ISR job or a shared line already held low; only a
    // confirmed PMU event ends the wait.
    while (xSemaphoreTake(standby_signal_, pdMS_TO_TICKS(kStandbyRecheckMs)) != pdTRUE) {
        PostRecheckIfLow(this);
    }
    mode_.store(KeyMode::kWaking, std::memory_order_release);
    return ESP_OK;
}

void PowerKey::FinishSleepTransition() {
    // The cycle is over: the next press that is released as a click puts the board to
    // sleep again. The release of the press that woke it is still the end of that press.
    sleep_transition_at_us_.store(0, std::memory_order_release);
    // The wake acknowledgement goes first: whatever is still latched, the press that woke
    // the board included, is applied before an edge taken from the line again can be.
    // A queue too full for it would leave that press to the next read, as a press of the
    // awake phase, so it is asked for more than once.
    bool queued = false;
    for (uint32_t attempt = 0U; attempt < 3U && !queued; ++attempt) {
        queued = executor_.Post(buses::I2cExecutor::Priority::kNormal, AcknowledgeWakeEntry, this);
        if (!queued) {
            vTaskDelay(pdMS_TO_TICKS(5U));
        }
    }
    if (!queued) {
        ESP_LOGW(kTag, "wake interrupt acknowledgement could not be queued");
    }
    // Awake again before the edge interrupt is restored: an edge that arrives after this
    // is a press of the awake key. Polling also covers a line already low when the
    // falling-edge interrupt is back.
    mode_.store(KeyMode::kAwake, std::memory_order_release);
    if (wake_gpio_armed_) {
        (void)gpio_wakeup_disable(board::kPmuInterrupt);
        (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
        (void)gpio_set_intr_type(board::kPmuInterrupt, GPIO_INTR_NEGEDGE);
        (void)gpio_intr_enable(board::kPmuInterrupt);
        wake_gpio_armed_ = false;
    }
    PostRecheckIfLow(this);
}

esp_err_t PowerKey::AcknowledgeWakeEntry(void* context) {
    static_cast<PowerKey*>(context)->AcknowledgeWake();
    return ESP_OK;
}

void PowerKey::AcknowledgeWake() {
    if (chip_ == nullptr) {
        return;
    }
    uint32_t pending = 0U;
    if (chip_->ReadInterrupts(pending) != ESP_OK) {
        ESP_LOGW(kTag, "could not read the wake interrupt");
        return;
    }
    const uint32_t events = pending & kAcknowledged;
    if ((events & kVbusEvent) != 0U) {
        ESP_LOGI(kTag, "wake: USB supply inserted");
    }
    if ((events & (kPressEdge | drivers::Tg28EspInterrupt::kPowerOnShort)) != 0U) {
        ESP_LOGI(kTag, "wake: power key pressed");
    }
    if (events != 0U) {
        // The press that woke the board from light sleep is applied here, and for the
        // first time: nothing reads the key while the board sleeps. The key is awake again
        // by now, and as a press of the awake phase its release would be a click, so that a
        // tap woke the board and put it straight back to sleep. As a press of the sleeping
        // phase it is only noted, and the release is the end of it. A press the standby
        // phase applied already left the key down: what is latched then came after the
        // wake, and is applied as it is.
        const bool wake_press = !key_.down && (events & kPressEdge) != 0U;
        (void)ApplyEdgesInPhase(
            events, esp_timer_get_time(),
            wake_press ? power_key_policy::Phase::kSleeping : PhaseOf(mode_.load(std::memory_order_acquire)));
        (void)chip_->ClearInterrupts(events);
    }
    // A press that asked to wake while the screen was going off has done its job.
    key_.pending_wake = false;
    wake_requested_.store(false);
}

// Minimal state only: the register access runs on the I2C executor.
void IRAM_ATTR PowerKey::OnInterrupt(void* argument) {
    auto& key = *static_cast<PowerKey*>(argument);
    if (esp_timer_get_time() - key.armed_at_us_ < kBootGuardUs) {
        key.edge_during_boot_.store(true, std::memory_order_release);
    }
    if (key.work_pending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    BaseType_t higher_priority_task_woken = pdFALSE;
    if (!key.executor_.PostFromIsr(buses::I2cExecutor::Priority::kNormal, ProcessEntry, &key,
                                   &higher_priority_task_woken)) {
        key.work_pending_.store(false, std::memory_order_release);
    }
    if (higher_priority_task_woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

esp_err_t PowerKey::ProcessEntry(void* context) {
    auto& key = *static_cast<PowerKey*>(context);
    key.work_pending_.store(false, std::memory_order_release);
    key.ProcessOnExecutor();
    return ESP_OK;
}

void PowerKey::PostRecheckIfLow(void* context) {
    if (gpio_get_level(board::kPmuInterrupt) != 0) {
        return;
    }
    auto& key = *static_cast<PowerKey*>(context);
    (void)key.executor_.Post(
        buses::I2cExecutor::Priority::kNormal,
        [](void* arg) {
            PollOnExecutor(arg);
            return ESP_OK;
        },
        context);
}

void PowerKey::PollOnExecutor(void* context) {
    auto& key = *static_cast<PowerKey*>(context);
    // A full ISR queue, an I2C error or the RTC holding the shared line low can hide the next edge.
    if (key.retry_interrupt_ || gpio_get_level(board::kPmuInterrupt) == 0) {
        key.ProcessOnExecutor();
    }
}

void PowerKey::ProcessOnExecutor() {
    if (chip_ == nullptr) {
        return;
    }
    ReadKeyEvents();
    if (!retry_interrupt_ && gpio_get_level(board::kPmuInterrupt) == 0 && !esp_timer_is_active(recheck_timer_)) {
        // A failed timer start falls back to the battery job just like a full job queue.
        (void)esp_timer_start_once(recheck_timer_, kHeldLineRecheckUs);
    }
}

power_key_policy::Action PowerKey::ApplyEdges(uint32_t events, int64_t now_us) {
    return ApplyEdgesInPhase(events, now_us, PhaseOf(mode_.load(std::memory_order_acquire)));
}

power_key_policy::Action PowerKey::ApplyEdgesInPhase(uint32_t events, int64_t now_us, power_key_policy::Phase phase) {
    power_key_policy::Action action = power_key_policy::Action::kNone;
    const auto apply = [this, phase, now_us, &action](power_key_policy::Event event) {
        const power_key_policy::Action raised = power_key_policy::OnEvent(key_, phase, event, now_us, kLongHoldUs);
        if (raised != power_key_policy::Action::kNone) {
            action = raised;
        }
    };
    // In the order they happened, for a tap shorter than the time the read took.
    if ((events & kVbusEvent) != 0U) {
        apply(power_key_policy::Event::kSupply);
    }
    if ((events & kPressEdge) != 0U) {
        apply(power_key_policy::Event::kPress);
    }
    if ((events & kLongHold) != 0U) {
        apply(power_key_policy::Event::kLongHold);
    }
    if ((events & kReleaseEdge) != 0U) {
        apply(power_key_policy::Event::kRelease);
    }
    return action;
}

void PowerKey::ReadKeyEvents() {
    const int64_t now_us = esp_timer_get_time();
    uint32_t pending = 0U;
    esp_err_t status = chip_->ReadInterrupts(pending);
    if (status != ESP_OK) {
        if (!retry_interrupt_) {
            ESP_LOGW(kTag, "key interrupt access failed (%s), retrying at next battery sample",
                     esp_err_to_name(status));
        }
        retry_interrupt_ = true;
        return;
    }
    retry_interrupt_ = false;
    // Charger faults latch on the same line. Left for the next sleep to release, they
    // held the line low for as long as they lasted, and the key was read again every
    // kHeldLineRecheckUs over them. They are handed to the charge policy as they are
    // before a sleep, on this same executor operation, which keeps the raise of the
    // charge current blocked for as long as the policy requires, and acknowledged with
    // the key events.
    const uint32_t faults = pending & kChargeFaultInterrupts;
    if (faults != 0U) {
        if (const LatchedFaultSink fault_sink = fault_sink_.load(std::memory_order_acquire); fault_sink != nullptr) {
            fault_sink(fault_sink_context_.load(std::memory_order_acquire), faults);
        }
    }
    const uint32_t events = pending & kAcknowledged;
    const uint32_t acknowledge = events | faults;
    if (acknowledge == 0U) {
        return;
    }
    // Acknowledged before anything is derived from them. A failed write leaves the edges
    // latched and the next pass reads them again: applied first, that pass would find the
    // key already released, or the hold already reported, and the click or the hold would
    // be lost. Edges that latch between the read and the write are not touched by it, and
    // a fault handed over but not cleared is handed over once more, which the policy
    // tolerates.
    status = chip_->ClearInterrupts(acknowledge);
    if (status != ESP_OK) {
        if (!retry_interrupt_) {
            ESP_LOGW(kTag, "key interrupt access failed (%s), retrying at next battery sample",
                     esp_err_to_name(status));
        }
        retry_interrupt_ = true;
        return;
    }
    const power_key_policy::Action action = ApplyEdges(events, now_us);
    const KeyMode mode = mode_.load(std::memory_order_acquire);
    if ((events & kVbusEvent) != 0U && mode == KeyMode::kAwake) {
        ESP_LOGI(kTag, "USB supply inserted");
    }
    if ((events & kLongHold) != 0U) {
        ESP_LOGI(kTag, "power key held past the interrupt level");
    }
    if (action == power_key_policy::Action::kWake && mode == KeyMode::kStandby) {
        // The mask is what a self-wake is diagnosed from: kVbusInsert here means the
        // supply moved, not the key.
        const int64_t began_us = sleep_transition_at_us_.load(std::memory_order_acquire);
        ESP_LOGI(kTag, "connected standby ended by PMU event 0x%06" PRIx32 " after %lld ms",
                 static_cast<uint32_t>(events), (now_us - began_us) / 1000);
        mode_.store(KeyMode::kWaking, std::memory_order_release);
        (void)xSemaphoreGive(standby_signal_);
        return;
    }
    // A key event within the boot guard belongs to switching the board on.
    const bool guarded =
        edge_during_boot_.exchange(false, std::memory_order_acq_rel) || now_us - armed_at_us_ < kBootGuardUs;
    if (guarded) {
        if (action != power_key_policy::Action::kNone) {
            ESP_LOGI(kTag, "key event within the boot guard dropped");
        }
        return;
    }
    Deliver(action, now_us);
}

void PowerKey::Deliver(power_key_policy::Action action, int64_t now_us) {
    switch (action) {
        case power_key_policy::Action::kClick: {
            const device::PowerButtonSink sink = sink_.load();
            void* const context = sink_context_.load();
            if (sink == nullptr) {
                ESP_LOGW(kTag, "power key clicked, but nothing listens for it yet");
                return;
            }
            // The Host keeps the press time to tell one power request from the next.
            const bool accepted = sink(context, static_cast<uint64_t>(now_us));
            ESP_LOGI(kTag, "power key clicked: %s", accepted ? "sleep request accepted" : "the Host declined");
            return;
        }
        case power_key_policy::Action::kLongPress: {
            const device::PowerButtonSink sink = long_press_sink_.load();
            void* const context = long_press_sink_context_.load();
            if (sink == nullptr) {
                ESP_LOGW(kTag, "power key held, but nothing listens for it yet");
                return;
            }
            const bool accepted = sink(context, static_cast<uint64_t>(now_us));
            ESP_LOGI(kTag, "power key held: %s", accepted ? "power menu requested" : "the Host declined");
            return;
        }
        case power_key_policy::Action::kWake:
        case power_key_policy::Action::kNone:
            break;
    }
}

}  // namespace micropixel::platform::candis
