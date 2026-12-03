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

esp_err_t PowerKey::Start(drivers::Tg28Esp& chip) {
    ESP_RETURN_ON_FALSE(recheck_timer_ == nullptr, ESP_ERR_INVALID_STATE, kTag, "power key already started");
    // REG40=0x0f, REG41=0x0c, REG42=0x07. All reserved bits stay zero. VBUS insert shares the
    // line so that a USB supply wakes a sleeping board.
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
    // left an event pending. It is the one press that must never put the board to sleep
    // again, so it is dropped here, before the line is armed. Charger fault flags remain
    // latched for the charge policy.
    uint32_t pending = 0U;
    ESP_RETURN_ON_ERROR(chip.ReadInterrupts(pending), kTag, "read the pending interrupts");
    if ((pending & (kKeyEvent | kVbusEvent)) != 0U) {
        ESP_LOGI(kTag, "dropping the power events pending at boot: 0x%06" PRIx32, pending & (kKeyEvent | kVbusEvent));
        ESP_RETURN_ON_ERROR(chip.ClearInterrupts(pending & (kKeyEvent | kVbusEvent)), kTag, "clear the boot events");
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
    short_press_us_ = 0;
    retry_interrupt_ = false;
    mode_.store(KeyMode::kAwake, std::memory_order_release);
    suppress_clicks_until_us_.store(0, std::memory_order_release);
    const esp_err_t status = gpio_isr_handler_add(board::kPmuInterrupt, OnInterrupt, this);
    if (status != ESP_OK) {
        (void)esp_timer_delete(recheck_timer_);
        recheck_timer_ = nullptr;
        chip_ = nullptr;
        return status;
    }
    // A line already low at installation has no new falling edge to deliver.
    PostRecheckIfLow(this);
    ESP_LOGI(kTag, "armed: a short press of the power key is a power-button click");
    return ESP_OK;
}

void PowerKey::Stop() {
    if (recheck_timer_ == nullptr) {
        return;
    }
    sink_.store(nullptr);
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
}

void PowerKey::SetShortPressSink(device::PowerButtonSink sink, void* context) {
    sink_context_.store(context);
    sink_.store(sink);
}

void PowerKey::SetLatchedFaultSink(LatchedFaultSink sink, void* context) {
    fault_sink_context_.store(context);
    fault_sink_.store(sink);
}

void PowerKey::BeginSleepTransition() {
    // Anchor for the release window below: the press that asked for this cycle is still
    // under the finger, and its release latches another key event.
    sleep_transition_at_us_.store(esp_timer_get_time(), std::memory_order_release);
    mode_.store(KeyMode::kTransition, std::memory_order_release);
    ESP_LOGI(kTag, "power key: clicks suspended for the sleep cycle");
}

bool PowerKey::IsSleepPressRelease(int64_t now_us) const {
    // A key event inside this window belongs to the finger coming off the press that asked
    // for the sleep, not to a new request. Without it the release either aborted the sleep
    // through ReleaseLine()'s SLEEP_REJECT or ended connected standby within a second, so
    // the board woke itself with no key press.
    const int64_t began_us = sleep_transition_at_us_.load(std::memory_order_acquire);
    return began_us != 0 && now_us - began_us < kSleepReleaseSettleUs;
}

esp_err_t PowerKey::ReleaseLineEntry(void* context) { return static_cast<PowerKey*>(context)->ReleaseLine(); }

esp_err_t PowerKey::ReleaseLine() {
    if (chip_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t pending = 0U;
    esp_err_t status = chip_->ReadInterrupts(pending);
    if (status == ESP_OK) {
        const int64_t now_us = esp_timer_get_time();
        const uint32_t wake_events = pending & kWakeEvents;
        if (wake_events != 0U && !IsSleepPressRelease(now_us)) {
            ESP_LOGW(kTag, "sleep entry refused: PMU event 0x%06" PRIx32 " at %lld ms into the cycle",
                     static_cast<uint32_t>(wake_events),
                     (now_us - sleep_transition_at_us_.load(std::memory_order_acquire)) / 1000);
            return ESP_ERR_SLEEP_REJECT;
        }
        if (wake_events != 0U) {
            ESP_LOGI(kTag, "acknowledging the requesting press release: PMU event 0x%06" PRIx32,
                     static_cast<uint32_t>(wake_events));
        }
        // A key event this early is the release of the press that asked for the sleep: it is
        // acknowledged below with the other shared-line sources instead of aborting the
        // cycle, which is what used to make the board wake itself ~0.2-0.5 s after the
        // screen went off.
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
        const uint32_t events = pending & (kKeyEvent | kVbusEvent | kChargeFaultInterrupts);
        if (events != 0U) {
            status = chip_->ClearInterrupts(events);
        }
        retry_interrupt_ = status != ESP_OK;
        short_press_us_ = 0;
    }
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
    const uint32_t wake = pending & kWakeEvents;
    if ((wake & kVbusEvent) != 0U) {
        ESP_LOGI(kTag, "wake: USB supply inserted");
    }
    if ((wake & drivers::Tg28EspInterrupt::kPowerOnShort) != 0U) {
        ESP_LOGI(kTag, "wake: power key pressed");
    }
    if (wake != 0U) {
        (void)chip_->ClearInterrupts(wake);
    }
    short_press_us_ = 0;
}

esp_err_t PowerKey::WaitForConnectedWake() {
    // A full executor queue reports ESP_ERR_NO_MEM, and the standby entry is the busiest
    // moment on that queue (touch, battery and Dock all post to it). Treating that as a
    // failure skipped the whole standby and the board appeared to wake by itself
    // instantly, so the release is retried before the read is given up on.
    esp_err_t status = ESP_FAIL;
    for (uint32_t attempt = 0U; attempt < 3U; ++attempt) {
        status = executor_.Invoke(buses::I2cExecutor::Priority::kNormal, ReleaseLineEntry, this);
        if (status != ESP_ERR_NO_MEM && status != ESP_ERR_TIMEOUT) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5U));
    }
    if (status == ESP_ERR_SLEEP_REJECT) {
        return ESP_OK;  // A wake event arrived during screen or peripheral shutdown.
    }
    ESP_RETURN_ON_ERROR(status, kTag, "read PMU before connected standby");
    (void)xSemaphoreTake(standby_signal_, 0);
    mode_.store(KeyMode::kConnectedStandby, std::memory_order_release);
    PostRecheckIfLow(this);
    // The battery poll is suspended with the display. Cover a missed ISR job
    // or a shared line already held low; only a confirmed PMU event ends the wait.
    while (xSemaphoreTake(standby_signal_, pdMS_TO_TICKS(kStandbyRecheckMs)) != pdTRUE) {
        PostRecheckIfLow(this);
    }
    mode_.store(KeyMode::kTransition, std::memory_order_release);
    return ESP_OK;
}

void PowerKey::FinishSleepTransition() {
    // The cycle is over: the release window must not swallow the next real press.
    sleep_transition_at_us_.store(0, std::memory_order_release);
    suppress_clicks_until_us_.store(esp_timer_get_time() + kWakeGuardUs, std::memory_order_release);
    if (wake_gpio_armed_) {
        (void)gpio_wakeup_disable(board::kPmuInterrupt);
        (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
        (void)gpio_set_intr_type(board::kPmuInterrupt, GPIO_INTR_NEGEDGE);
        (void)gpio_intr_enable(board::kPmuInterrupt);
        wake_gpio_armed_ = false;
    }
    // Queue the I2C read before resuming ordinary edge processing. Polling also
    // covers a line already low when the falling-edge interrupt was restored.
    if (!executor_.Post(buses::I2cExecutor::Priority::kNormal, AcknowledgeWakeEntry, this)) {
        ESP_LOGW(kTag, "wake interrupt acknowledgement could not be queued");
    }
    mode_.store(KeyMode::kAwake, std::memory_order_release);
    PostRecheckIfLow(this);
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
    if (chip_ == nullptr || mode_.load(std::memory_order_acquire) == KeyMode::kTransition) {
        return;
    }
    ReadKeyEvents();
    if (!retry_interrupt_ && gpio_get_level(board::kPmuInterrupt) == 0 && !esp_timer_is_active(recheck_timer_)) {
        // A failed timer start falls back to the battery job just like a full job queue.
        (void)esp_timer_start_once(recheck_timer_, kHeldLineRecheckUs);
    }
}

void PowerKey::ReadKeyEvents() {
    const int64_t now_us = esp_timer_get_time();
    const bool guarded =
        edge_during_boot_.exchange(false, std::memory_order_acq_rel) || now_us - armed_at_us_ < kBootGuardUs;
    // A click that only ended a light sleep is acknowledged and dropped.
    const bool suppressed = now_us < suppress_clicks_until_us_.load(std::memory_order_acquire);
    uint32_t pending = 0U;
    esp_err_t status = chip_->ReadInterrupts(pending);
    const uint32_t events = pending & (kKeyEvent | kVbusEvent);
    if (status == ESP_OK && events != 0U) {
        if ((events & kWakeEvents) != 0U && mode_.load(std::memory_order_acquire) == KeyMode::kConnectedStandby) {
            if (IsSleepPressRelease(now_us)) {
                // The finger coming off the press that asked for the sleep, not a request to
                // wake. Acknowledge it and stay asleep; leaving it latched would also hold
                // the shared line low.
                (void)chip_->ClearInterrupts(events);
                return;
            }
            // FinishSleepTransition acknowledges the latched event after the wait.
            // The mask and the age of the standby are what a self-wake is diagnosed from:
            // kVbusInsert here means the supply moved, not the key.
            const int64_t began_us = sleep_transition_at_us_.load(std::memory_order_acquire);
            ESP_LOGI(kTag, "connected standby ended by PMU event 0x%06" PRIx32 " after %lld ms",
                     static_cast<uint32_t>(events), (now_us - began_us) / 1000);
            (void)xSemaphoreGive(standby_signal_);
            return;
        }
        if ((events & kVbusEvent) != 0U) {
            ESP_LOGI(kTag, "USB supply inserted");
        }
        if (!guarded && !suppressed && short_press_us_ == 0 &&
            (events & drivers::Tg28EspInterrupt::kPowerOnShort) != 0U) {
            short_press_us_ = now_us;
        }
        status = chip_->ClearInterrupts(events);
    }
    if (status != ESP_OK) {
        if (guarded) {
            edge_during_boot_.store(true, std::memory_order_release);
        }
        if (!retry_interrupt_) {
            ESP_LOGW(kTag, "key interrupt access failed (%s), retrying at next battery sample",
                     esp_err_to_name(status));
        }
        retry_interrupt_ = true;
        return;
    }
    retry_interrupt_ = false;
    if ((events & drivers::Tg28EspInterrupt::kPowerOnLong) != 0U) {
        ESP_LOGI(kTag, "power key held past the interrupt level");
    }
    if (short_press_us_ == 0) {
        return;
    }
    const int64_t press_us = short_press_us_;
    short_press_us_ = 0;
    const device::PowerButtonSink sink = sink_.load();
    void* context = sink_context_.load();
    if (sink == nullptr) {
        ESP_LOGW(kTag, "power key pressed, but nothing listens for it yet");
        return;
    }
    // The Host keeps the press time to tell one power request from the next.
    const bool accepted = sink(context, static_cast<uint64_t>(press_us));
    ESP_LOGI(kTag, "power key pressed: %s", accepted ? "power request accepted" : "the Host declined");
}

}  // namespace micropixel::platform::candis
