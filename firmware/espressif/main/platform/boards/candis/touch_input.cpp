#include "platform/boards/candis/touch_input.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <cstring>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/boards/candis/board_config.hpp"
#include "platform/gpio/gpio_isr_service.hpp"
#include "work/background_executor.hpp"
#include "work/task_policy.hpp"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_touch";
constexpr uint8_t kProjectPage = 0xd2U;
constexpr uint8_t kProjectOffset = 0x04U;
constexpr size_t kProjectBytes = 4U;
constexpr uint32_t kTraceLineDelayMs = 25U;

esp_lcd_panel_io_handle_t TouchIo(const esp_lcd_touch_handle_t touch) { return touch->io; }

}  // namespace

CandisTouchInput::CandisTouchInput(int32_t width, int32_t height) : width_(width), height_(height) {}

CandisTouchInput::~CandisTouchInput() {
    const bool started = state_.exchange(State::kStopped, std::memory_order_acq_rel) != State::kStopped;
    if (started) {
        (void)gpio_isr_handler_remove(board::kTouchInterrupt);
    }
    if (recovery_timer_ != nullptr) {
        (void)esp_timer_stop_blocking(recovery_timer_, portMAX_DELAY);
    }
    if (started) {
        // A low-priority barrier runs after the queued reads and their retries.
        (void)executor_->Invoke(buses::I2cExecutor::Priority::kLow, [](void*) { return ESP_OK; }, nullptr);
    }
    if (recovery_timer_ != nullptr) {
        // A read already running at shutdown may have rearmed the timer.
        (void)esp_timer_stop_blocking(recovery_timer_, portMAX_DELAY);
        (void)esp_timer_delete(recovery_timer_);
    }
    StopDispatch();
    if (touch_ != nullptr) {
        const esp_lcd_panel_io_handle_t io = TouchIo(touch_);
        (void)esp_lcd_touch_del(touch_);
        touch_ = nullptr;
        if (io != nullptr) {
            (void)esp_lcd_panel_io_del(io);
        }
    }
}

esp_err_t CandisTouchInput::Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor) {
    ESP_RETURN_ON_FALSE(touch_ == nullptr && bus != nullptr, ESP_ERR_INVALID_ARG, kTag,
                        "touch already initialized or no bus");
    executor_ = &executor;

    // Same values as ESP_LCD_TOUCH_IO_I2C_CST9220_CONFIG(): one command byte, no
    // control phase, 400 kHz.
    esp_lcd_panel_io_i2c_config_t io_config{};
    io_config.dev_addr = ESP_LCD_TOUCH_IO_I2C_CST9220_ADDRESS;
    io_config.scl_speed_hz = 400000U;
    io_config.control_phase_bytes = 1U;
    io_config.dc_bit_offset = 0U;
    io_config.lcd_cmd_bits = 8;
    io_config.lcd_param_bits = 8;
    io_config.flags.disable_control_phase = true;
    esp_lcd_panel_io_handle_t io = nullptr;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(bus, &io_config, &io), kTag, "create CST9220 IO");

    // The driver leaves the controller on its report page (current firmware) or in
    // normal mode (legacy firmware); coordinates are mirrored here, not by the driver.
    esp_lcd_touch_config_t config{};
    config.x_max = static_cast<uint16_t>(width_ - 1);
    config.y_max = static_cast<uint16_t>(height_ - 1);
    config.rst_gpio_num = board::kTouchReset;
    config.int_gpio_num = board::kTouchInterrupt;
    config.levels.reset = 0U;
    config.levels.interrupt = 0U;
    config.flags.swap_xy = false;
    config.flags.mirror_x = false;
    config.flags.mirror_y = false;
    esp_err_t status = esp_lcd_touch_new_i2c_cst9220(io, &config, &touch_);
    if (status != ESP_OK) {
        (void)esp_lcd_panel_io_del(io);
        return status;
    }
    // Current firmware publishes the project id on the report page. Only the confirmed
    // legacy project takes the driver's filtered read path.
    const uint8_t address[] = {kProjectOffset};
    uint8_t project[kProjectBytes] = {0U};
    legacy_protocol_ = true;
    if (esp_lcd_panel_io_tx_param(io, kProjectPage, address, sizeof(address)) == ESP_OK &&
        esp_lcd_panel_io_rx_param(io, -1, project, sizeof(project)) == ESP_OK) {
        const uint16_t identifier = static_cast<uint16_t>(project[0]) | static_cast<uint16_t>(project[1]) << 8U;
        legacy_protocol_ = identifier == kLegacyProjectId;
        ESP_LOGI(kTag, "CST9220 project 0x%04" PRIx16 ": %s reports", identifier,
                 legacy_protocol_ ? "driver-filtered" : "raw");
    } else {
        ESP_LOGW(kTag, "CST9220 project id unreadable; using the driver's filtered reports");
    }
    return ESP_OK;
}

esp_err_t CandisTouchInput::Start() {
    ESP_RETURN_ON_FALSE(touch_ != nullptr && executor_ != nullptr, ESP_ERR_INVALID_STATE, kTag, "touch not ready");
    State expected = State::kStopped;
    if (!state_.compare_exchange_strong(expected, State::kAwake)) {
        return expected == State::kAwake ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    esp_err_t status = gpio::EnsureIsrServiceInstalled();
    if (status == ESP_OK) {
        // Created for both protocols: besides chasing a report between IRQs, this timer is
        // the only retry an edge gets when its ISR job could not be queued, and that loss
        // does not depend on the protocol. The legacy path uses it for that alone.
        const esp_timer_create_args_t args{.callback = RecoveryTimerEntry,
                                           .arg = this,
                                           .dispatch_method = ESP_TIMER_TASK,
                                           .name = "candis_touch_retry",
                                           .skip_unhandled_events = true};
        status = esp_timer_create(&args, &recovery_timer_);
    }
    if (status == ESP_OK) {
        dispatch_stopped_ = xSemaphoreCreateBinaryStatic(&dispatch_stopped_storage_);
        if (dispatch_stopped_ == nullptr ||
            xTaskCreatePinnedToCore(DispatchEntry, "candis_touch", kDispatchStackBytes, this,
                                    task_policy::kHostPriority, &dispatch_task_, task_policy::kSystemCore) != pdPASS) {
            status = ESP_ERR_NO_MEM;
        }
    }
    if (status == ESP_OK) {
        status = gpio_isr_handler_add(board::kTouchInterrupt, InterruptEntry, this);
    }
    if (status != ESP_OK) {
        state_.store(State::kStopped, std::memory_order_release);
        if (recovery_timer_ != nullptr) {
            (void)esp_timer_delete(recovery_timer_);
            recovery_timer_ = nullptr;
        }
        StopDispatch();
    }
    return status;
}

esp_err_t CandisTouchInput::SetSleeping(bool sleeping) {
    if (executor_ == nullptr || state_.load(std::memory_order_acquire) == State::kStopped) {
        return ESP_ERR_INVALID_STATE;
    }
    return executor_->Invoke(buses::I2cExecutor::Priority::kLow, sleeping ? SleepOnWorker : WakeOnWorker, this);
}

esp_err_t CandisTouchInput::SleepOnWorker(void* context) {
    auto& input = *static_cast<CandisTouchInput*>(context);
    if (input.state_.load(std::memory_order_acquire) == State::kSleeping) {
        return ESP_OK;
    }
    // The board installs the INT handler itself, outside the CST9220 driver.
    ESP_RETURN_ON_ERROR(gpio_intr_disable(board::kTouchInterrupt), kTag, "mask touch interrupt");
    input.state_.store(State::kSleeping, std::memory_order_release);
    if (input.recovery_timer_ != nullptr) {
        ESP_RETURN_ON_ERROR(esp_timer_stop_blocking(input.recovery_timer_, portMAX_DELAY), kTag, "stop touch retry");
    }
    for (uint8_t id = 0; id < kContactSlots; ++id) {
        auto& contact = input.contacts_[id];
        if (contact.active) {
            input.Emit(id, contact.x, contact.y, device::TouchPhase::kCancel, esp_timer_get_time());
        }
        contact = {};
    }
    input.trace_multitouch_ = false;
    return esp_lcd_touch_enter_sleep(input.touch_);
}

esp_err_t CandisTouchInput::WakeOnWorker(void* context) {
    auto& input = *static_cast<CandisTouchInput*>(context);
    if (input.state_.load(std::memory_order_acquire) == State::kAwake) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(esp_lcd_touch_exit_sleep(input.touch_), kTag, "restore touch report mode");
    input.work_pending_.store(false, std::memory_order_release);
    input.state_.store(State::kAwake, std::memory_order_release);
    const esp_err_t status = gpio_intr_enable(board::kTouchInterrupt);
    if (status != ESP_OK) {
        input.state_.store(State::kSleeping, std::memory_order_release);
    } else if (gpio_get_level(board::kTouchInterrupt) == 0 && !input.work_pending_.exchange(true)) {
        input.Process(true);
    }
    return status;
}

int32_t CandisTouchInput::Mirrored(uint16_t raw, int32_t extent) {
    const int32_t limited = raw >= static_cast<uint16_t>(extent) ? extent - 1 : static_cast<int32_t>(raw);
    return extent - 1 - limited;
}

void IRAM_ATTR CandisTouchInput::InterruptEntry(void* argument) {
    auto& input = *static_cast<CandisTouchInput*>(argument);
    if (input.state_.load(std::memory_order_acquire) != State::kAwake) {
        return;
    }
    (void)input.interrupts_.fetch_add(1U, std::memory_order_relaxed);
    input.dropped_edge_retries_.store(0U, std::memory_order_relaxed);
    input.interrupt_us_.store(static_cast<uint32_t>(esp_timer_get_time()), std::memory_order_relaxed);
    if (input.executor_ == nullptr || input.work_pending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    BaseType_t higher_priority_task_woken = pdFALSE;
    if (!input.executor_->PostFromIsr(buses::I2cExecutor::Priority::kHigh, ProcessEntry, &input,
                                      &higher_priority_task_woken)) {
        input.work_pending_.store(false, std::memory_order_release);
        // The report that edge announced is still waiting in the controller, which holds
        // INT low until it is read. No new edge will come for it, and with no finger down
        // yet the recovery timer has nothing to chase: without a retry the very first tap
        // is lost. Arm the recovery timer from here (esp_timer_start_once is IRAM and takes
        // the list lock with a critical section, so it is callable from an ISR); a timer
        // already armed answers INVALID_STATE and that is fine.
        input.dropped_edge_.store(true, std::memory_order_release);
        if (input.recovery_timer_ != nullptr) {
            (void)esp_timer_start_once(input.recovery_timer_, kReportRecoveryUs);
        }
    }
    if (higher_priority_task_woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

esp_err_t CandisTouchInput::ProcessEntry(void* context) {
    auto& input = *static_cast<CandisTouchInput*>(context);
    if (input.state_.load(std::memory_order_acquire) == State::kAwake) {
        input.Process(false);
    }
    return ESP_OK;
}

esp_err_t CandisTouchInput::RecoveryEntry(void* context) {
    auto& input = *static_cast<CandisTouchInput*>(context);
    if (input.state_.load(std::memory_order_acquire) == State::kAwake) {
        input.Process(true);
    }
    return ESP_OK;
}

void CandisTouchInput::RecoveryTimerEntry(void* context) {
    auto& input = *static_cast<CandisTouchInput*>(context);
    if (input.state_.load(std::memory_order_acquire) != State::kAwake ||
        input.work_pending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!input.executor_->Post(buses::I2cExecutor::Priority::kNormal, RecoveryEntry, &input)) {
        input.work_pending_.store(false, std::memory_order_release);
        input.dropped_edge_.store(true, std::memory_order_release);
        if (input.state_.load(std::memory_order_acquire) == State::kAwake &&
            input.dropped_edge_retries_.load(std::memory_order_relaxed) < kDroppedEdgeMaxRetries) {
            ++input.dropped_edge_retries_;
            (void)esp_timer_start_once(input.recovery_timer_, kReportRecoveryUs);
        }
    }
}

void CandisTouchInput::RearmRecoveryTimer() {
    if (recovery_timer_ == nullptr || state_.load(std::memory_order_acquire) != State::kAwake) {
        return;
    }
    const bool finger_down =
        std::any_of(contacts_.begin(), contacts_.end(), [](const Contact& contact) { return contact.active; });
    // An edge whose ISR job was dropped leaves the controller waiting with INT low and no
    // finger registered yet; keep the timer alive so the next recovery read picks it up,
    // bounded so a controller that never answers cannot keep the timer alive forever.
    const bool unserved_edge =
        dropped_edge_.load(std::memory_order_acquire) && gpio_get_level(board::kTouchInterrupt) == 0;
    const bool retry =
        unserved_edge ? dropped_edge_retries_ < kDroppedEdgeMaxRetries : finger_down && !legacy_protocol_;
    if (!retry) {
        (void)esp_timer_stop(recovery_timer_);
        return;
    }
    // Normal IRQ reads keep pushing the deadline back. The timer only reads
    // between reports while a finger remains on the panel.
    if (esp_timer_restart(recovery_timer_, kReportRecoveryUs) == ESP_ERR_INVALID_STATE) {
        (void)esp_timer_start_once(recovery_timer_, kReportRecoveryUs);
    }
}

void CandisTouchInput::Process(bool recovery) {
    uint32_t observed = 0U;
    ReadResult result = ReadResult::kNotReady;
    if (!recovery) {
        const uint32_t delay =
            static_cast<uint32_t>(esp_timer_get_time()) - interrupt_us_.load(std::memory_order_relaxed);
        irq_delay_max_us_ = std::max(irq_delay_max_us_, delay);
    }
    for (uint32_t pass = 0U; pass < kMaxReportsPerPass; ++pass) {
        // Only a read started after an edge can consume the report it announced.
        observed = interrupts_.load(std::memory_order_acquire);
        result = ReadOne(recovery);
        if (interrupts_.load(std::memory_order_acquire) != observed) {
            recovery = false;
            continue;
        }
        // INT can stay low after a successful ACK. A new edge, rather than the
        // tail of the same pulse, announces the next report.
        if (result == ReadResult::kConsumed || pass + 1U == kMaxReportsPerPass ||
            (result == ReadResult::kNotReady && gpio_get_level(board::kTouchInterrupt) != 0)) {
            break;
        }
        vTaskDelay(1U);
        if (result == ReadResult::kNotReady && gpio_get_level(board::kTouchInterrupt) != 0 &&
            interrupts_.load(std::memory_order_acquire) == observed) {
            break;
        }
    }
    // The dropped edge is served once its report was consumed, or once the controller has
    // let INT go (no report waiting). Anything else — a bus error, or a controller that
    // keeps INT low without ever offering a report — leaves it pending and costs one unit
    // of a bounded budget: the recovery timer tries again until the budget runs out, so a
    // wedged controller cannot keep the timer alive forever.
    if (result == ReadResult::kConsumed || gpio_get_level(board::kTouchInterrupt) != 0) {
        dropped_edge_.store(false, std::memory_order_release);
        dropped_edge_retries_ = 0U;
    } else {
        dropped_edge_.store(true, std::memory_order_release);
        if (dropped_edge_retries_ < kDroppedEdgeMaxRetries) {
            ++dropped_edge_retries_;
        }
    }
    work_pending_.store(false, std::memory_order_release);
    RearmRecoveryTimer();
    const uint32_t current = interrupts_.load(std::memory_order_acquire);
    // A fresh edge beyond the batch budget continues behind queued power and codec work.
    if (current != observed && state_.load(std::memory_order_acquire) == State::kAwake &&
        !work_pending_.exchange(true, std::memory_order_acq_rel) &&
        !executor_->Post(buses::I2cExecutor::Priority::kNormal, ProcessEntry, this)) {
        // The continuation could not be queued: same situation as a dropped ISR job, so it
        // takes the same route — the recovery timer reads it later.
        work_pending_.store(false, std::memory_order_release);
        dropped_edge_.store(true, std::memory_order_release);
        if (recovery_timer_ != nullptr) {
            (void)esp_timer_start_once(recovery_timer_, kReportRecoveryUs);
        }
    }
}

CandisTouchInput::ReadResult CandisTouchInput::ReadOne(bool recovery) {
    const int64_t timestamp_us = esp_timer_get_time();
    if (legacy_protocol_) {
        return ApplyDriverReport(timestamp_us);
    }
    const uint32_t interrupt_flag =
        (gpio_get_level(board::kTouchInterrupt) == 0 ? static_cast<uint32_t>(kTraceInterruptLow) : 0U) |
        (recovery ? static_cast<uint32_t>(kTraceRecovery) : 0U);
    Report report{};
    const uint8_t address[] = {0x00U};
    esp_err_t status = esp_lcd_panel_io_tx_param(TouchIo(touch_), kReportPage, address, sizeof(address));
    if (status == ESP_OK) {
        status = esp_lcd_panel_io_rx_param(TouchIo(touch_), -1, report.data(), report.size());
    }
    if (status != ESP_OK) {
        RecordTrace(report, interrupt_flag | kTraceReadError);
        return ReadResult::kBusError;
    }
    const touch_report::Kind kind = touch_report::Classify(report.data());
    if (!touch_report::ShouldAcknowledge(kind)) {
        RecordTrace(report, interrupt_flag | (kind == touch_report::Kind::kEcho ? kTraceAckEcho : kTraceIdle));
        return ReadResult::kNotReady;
    }
    const uint8_t acknowledge[] = {0x00U, touch_report::kAcknowledge};
    if (esp_lcd_panel_io_tx_param(TouchIo(touch_), kReportPage, acknowledge, sizeof(acknowledge)) != ESP_OK) {
        RecordTrace(report, interrupt_flag | kTraceReadError);
        return ReadResult::kBusError;
    }
    if (kind == touch_report::Kind::kMalformed) {
        RecordTrace(report, interrupt_flag | kTraceMalformed);
        RequestTraceDump(timestamp_us);
        return ReadResult::kConsumed;
    }
    const bool completed_multitouch = ApplyReport(report, timestamp_us, recovery);
    RecordTrace(report, interrupt_flag);
    if (completed_multitouch) {
        RequestTraceDump(timestamp_us);
    }
    return ReadResult::kConsumed;
}

bool CandisTouchInput::ApplyReport(const Report& report, int64_t timestamp_us, bool recovery) {
    uint32_t active = 0U;
    for (const Contact& contact : contacts_) {
        active += contact.active ? 1U : 0U;
    }
    const uint8_t count = touch_report::FingerCount(report.data());
    for (uint8_t index = 0U; index < count; ++index) {
        const touch_report::Finger finger = touch_report::FingerAt(report.data(), index);
        const uint8_t id = finger.id;
        const int32_t x = Mirrored(finger.x, width_);
        const int32_t y = Mirrored(finger.y, height_);
        Contact& contact = contacts_[id];
        if (finger.state == touch_report::FingerState::kContact) {
            if (!contact.active) {
                ++active;
                contact = {.active = true,
                           .x = x,
                           .y = y,
                           .start_x = x,
                           .start_y = y,
                           .down_us = timestamp_us,
                           .previous_up_us = last_single_up_us_,
                           .last_report_us = timestamp_us,
                           .reports = 1U,
                           .recovered_reports = recovery ? 1U : 0U};
                Emit(id, x, y, device::TouchPhase::kDown, timestamp_us);
            } else {
                const auto gap =
                    static_cast<uint32_t>(std::min<int64_t>(timestamp_us - contact.last_report_us, UINT32_MAX));
                if (gap > kGapTraceUs) {
                    // The reads around the pause are what tells a still finger from a
                    // report that never arrived or could not be read.
                    RequestTraceDump(timestamp_us);
                }
                contact.max_report_gap_us = std::max(contact.max_report_gap_us, gap);
                contact.last_report_us = timestamp_us;
                ++contact.reports;
                contact.recovered_reports += recovery ? 1U : 0U;
                if (x != contact.x || y != contact.y) {
                    Emit(id, x, y, device::TouchPhase::kMove, timestamp_us);
                    contact.x = x;
                    contact.y = y;
                }
            }
        } else if (finger.state == touch_report::FingerState::kLift && contact.active) {
            Emit(id, contact.x, contact.y, device::TouchPhase::kUp, timestamp_us);
            if (active == 1U && !trace_multitouch_) {
                RequestSwipeTrace(id, contact, timestamp_us);
                last_single_up_us_ = timestamp_us;
            }
            contact = {};
            --active;
        }
    }
    // A finger absent from this report keeps its state: the controller reports events,
    // and a finger that has not moved since the last report has no record here.
    if (active >= 2U) {
        trace_multitouch_ = true;
    }
    const bool completed_multitouch = active == 0U && trace_multitouch_;
    if (completed_multitouch) {
        trace_multitouch_ = false;
        last_single_up_us_ = 0;
    }
    return completed_multitouch;
}

CandisTouchInput::ReadResult CandisTouchInput::ApplyDriverReport(int64_t timestamp_us) {
    const esp_err_t status = esp_lcd_touch_read_data(touch_);
    if (status == ESP_ERR_NOT_FINISHED) {
        return ReadResult::kNotReady;
    }
    if (status != ESP_OK) {
        return ReadResult::kBusError;
    }
    esp_lcd_touch_point_data_t points[kControllerPoints]{};
    uint8_t count = 0U;
    if (esp_lcd_touch_get_data(touch_, points, &count, kControllerPoints) != ESP_OK) {
        return ReadResult::kBusError;
    }
    bool seen[kContactSlots]{};
    for (uint8_t index = 0U; index < count; ++index) {
        const esp_lcd_touch_point_data_t& point = points[index];
        const uint8_t id = static_cast<uint8_t>(point.track_id & 0x0fU);
        const int32_t x = Mirrored(point.x, width_);
        const int32_t y = Mirrored(point.y, height_);
        seen[id] = true;
        Emit(id, x, y, contacts_[id].active ? device::TouchPhase::kMove : device::TouchPhase::kDown, timestamp_us);
        contacts_[id] = {.active = true, .x = x, .y = y};
    }
    for (size_t id = 0U; id < contacts_.size(); ++id) {
        if (contacts_[id].active && !seen[id]) {
            Emit(static_cast<uint8_t>(id), contacts_[id].x, contacts_[id].y, device::TouchPhase::kUp, timestamp_us);
            contacts_[id] = {};
        }
    }
    return ReadResult::kConsumed;
}

void CandisTouchInput::Emit(uint8_t id, int32_t x, int32_t y, device::TouchPhase phase, int64_t timestamp_us) {
    const device::TouchSample sample{.timestamp_us = static_cast<uint64_t>(timestamp_us),
                                     .id = id,
                                     .x = x,
                                     .y = y,
                                     .pressure_per_mille = 1000U,
                                     .phase = phase};
    portENTER_CRITICAL(&sink_lock_);
    const TaskHandle_t task = sink_ == nullptr ? nullptr : dispatch_task_;
    if (task != nullptr && !dispatch_overflow_) {
        dispatch_overflow_ = dispatch_queue_.Push(sample) == lvgl::HostPointerPushResult::kFull;
    }
    portEXIT_CRITICAL(&sink_lock_);
    if (task != nullptr) {
        xTaskNotifyGive(task);
    }
}

void CandisTouchInput::DispatchEntry(void* context) {
    static_cast<CandisTouchInput*>(context)->DispatchLoop();
    vTaskDelete(nullptr);
}

void CandisTouchInput::DispatchLoop() {
    std::array<device::TouchSample, kContactSlots> last_dispatched{};
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            device::TouchSample sample{};
            portENTER_CRITICAL(&sink_lock_);
            const bool stopped = dispatch_task_ == nullptr;
            const bool overflow = dispatch_overflow_;
            if (overflow) {
                dispatch_queue_.Clear();
                dispatch_overflow_ = false;
            }
            const bool have_sample = !stopped && dispatch_queue_.Pop(sample);
            portEXIT_CRITICAL(&sink_lock_);
            if (stopped) {
                (void)xSemaphoreGive(dispatch_stopped_);
                return;
            }
            if (overflow) {
                // Only boundaries can overflow the queue. Cancel delivered
                // contacts so a discarded release cannot leave the Host pressed.
                ESP_LOGW(kTag, "touch boundary queue overflow; cancelling delivered contacts");
                for (auto& last : last_dispatched) {
                    if (last.phase == device::TouchPhase::kDown || last.phase == device::TouchPhase::kMove) {
                        last.phase = device::TouchPhase::kCancel;
                        last.timestamp_us = static_cast<uint64_t>(esp_timer_get_time());
                        Deliver(last);
                    }
                }
            } else if (have_sample) {
                const int64_t started_us = esp_timer_get_time();
                Deliver(sample);
                RecordDispatchTiming(static_cast<uint32_t>(static_cast<uint64_t>(started_us) - sample.timestamp_us),
                                     static_cast<uint32_t>(esp_timer_get_time() - started_us));
                last_dispatched[sample.id] = sample;
            } else {
                break;
            }
        }
    }
}

void CandisTouchInput::Deliver(const device::TouchSample& sample) {
    portENTER_CRITICAL(&sink_lock_);
    const device::TouchSink sink = sink_;
    void* context = sink_context_;
    portEXIT_CRITICAL(&sink_lock_);
    if (sink != nullptr) {
        (void)sink(context, sample);
    }
}

void CandisTouchInput::RecordDispatchTiming(uint32_t queue_us, uint32_t sink_us, bool injected) {
    constexpr uint32_t kTimingWindow = 64U;
    constexpr uint32_t kFrameBudgetUs = 16667U;
    DispatchTiming completed{};
    portENTER_CRITICAL(&sink_lock_);
    auto& timing = dispatch_timing_[injected ? 1U : 0U];
    ++timing.samples;
    timing.queue_total_us += queue_us;
    timing.sink_total_us += sink_us;
    timing.queue_max_us = std::max(timing.queue_max_us, queue_us);
    timing.sink_max_us = std::max(timing.sink_max_us, sink_us);
    timing.queue_over_16ms += queue_us > kFrameBudgetUs ? 1U : 0U;
    timing.sink_over_16ms += sink_us > kFrameBudgetUs ? 1U : 0U;
    if (timing.samples >= kTimingWindow) {
        completed = timing;
        completed.injected = injected;
        timing = {};
    }
    portEXIT_CRITICAL(&sink_lock_);
    auto* background = background_.load(std::memory_order_acquire);
    if (completed.samples != 0U && background != nullptr) {
        auto* trace =
            static_cast<DispatchTiming*>(heap_caps_malloc(sizeof(DispatchTiming), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (trace != nullptr) {
            *trace = completed;
            if (!background->Submit(EmitDispatchTiming, trace)) {
                heap_caps_free(trace);
            }
        }
    }
}

void CandisTouchInput::EmitDispatchTiming(void* context) {
    auto* timing = static_cast<DispatchTiming*>(context);
    ESP_LOGI(kTag,
             "dispatch %s n=%" PRIu32 " queue_avg=%" PRIu32 " us queue_max=%" PRIu32 " us queue_over16=%" PRIu32
             " sink_avg=%" PRIu32 " us sink_max=%" PRIu32 " us sink_over16=%" PRIu32,
             timing->injected ? "sdk" : "physical", timing->samples,
             static_cast<uint32_t>(timing->queue_total_us / timing->samples), timing->queue_max_us,
             timing->queue_over_16ms, static_cast<uint32_t>(timing->sink_total_us / timing->samples),
             timing->sink_max_us, timing->sink_over_16ms);
    heap_caps_free(timing);
}

void CandisTouchInput::StopDispatch() {
    portENTER_CRITICAL(&sink_lock_);
    const TaskHandle_t task = dispatch_task_;
    dispatch_task_ = nullptr;
    portEXIT_CRITICAL(&sink_lock_);
    if (task != nullptr) {
        xTaskNotifyGive(task);
        (void)xSemaphoreTake(dispatch_stopped_, portMAX_DELAY);
    }
}

int32_t CandisTouchInput::GetInfo(micropixel_input_info_t& info) {
    if (touch_ == nullptr) {
        return MICROPIXEL_STATUS_INTERNAL;
    }
    info = {};
    info.size = sizeof(info);
    info.capabilities = 0U;
    info.logical_width = width_;
    info.logical_height = height_;
    info.max_touch_points = kControllerPoints;
    return MICROPIXEL_STATUS_OK;
}

void CandisTouchInput::BindTouchSink(device::TouchSink sink, void* context) {
    portENTER_CRITICAL(&sink_lock_);
    sink_ = sink;
    sink_context_ = context;
    portEXIT_CRITICAL(&sink_lock_);
}

void CandisTouchInput::UnbindTouchSink(void* context) {
    portENTER_CRITICAL(&sink_lock_);
    if (sink_context_ == context) {
        sink_ = nullptr;
        sink_context_ = nullptr;
    }
    portEXIT_CRITICAL(&sink_lock_);
}

bool CandisTouchInput::InjectTouch(const device::TouchSample& sample) {
    if (touch_ == nullptr || sample.x < 0 || sample.y < 0 || sample.x >= width_ || sample.y >= height_ ||
        sample.pressure_per_mille > 1000U) {
        return false;
    }
    device::TouchSample injected = sample;
    injected.id &= 0x0fU;
    injected.pressure_per_mille = 1000U;
    const int64_t started_us = esp_timer_get_time();
    Deliver(injected);
    RecordDispatchTiming(0U, static_cast<uint32_t>(esp_timer_get_time() - started_us), true);
    return true;
}

void CandisTouchInput::RecordTrace(const Report& report, uint32_t flags) {
    uint16_t active_ids = 0U;
    for (size_t id = 0U; id < contacts_.size(); ++id) {
        if (contacts_[id].active) {
            active_ids |= static_cast<uint16_t>(1U << id);
        }
    }
    portENTER_CRITICAL(&sink_lock_);
    TouchTraceRecord& record = trace_[trace_head_];
    record = {.timestamp_us = esp_timer_get_time(), .flags = flags, .active_ids = active_ids, .report = report};
    trace_head_ = (trace_head_ + 1U) % kTraceRecords;
    trace_size_ = std::min<uint32_t>(trace_size_ + 1U, static_cast<uint32_t>(kTraceRecords));
    portEXIT_CRITICAL(&sink_lock_);
}

void CandisTouchInput::RequestTraceDump(int64_t now_us) {
    auto* background = background_.load(std::memory_order_acquire);
    if (background == nullptr || now_us - last_dump_us_ < kTraceMinimumGapUs) {
        return;
    }
    last_dump_us_ = now_us;
    auto* snapshot =
        static_cast<TraceSnapshot*>(heap_caps_calloc(1U, sizeof(TraceSnapshot), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (snapshot == nullptr) {
        return;
    }
    portENTER_CRITICAL(&sink_lock_);
    snapshot->count = trace_size_;
    const uint32_t first = (trace_head_ + kTraceRecords - trace_size_) % kTraceRecords;
    for (uint32_t index = 0U; index < trace_size_; ++index) {
        snapshot->records[index] = trace_[(first + index) % kTraceRecords];
    }
    portEXIT_CRITICAL(&sink_lock_);
    if (!background->Submit(EmitTrace, snapshot)) {
        heap_caps_free(snapshot);
    }
}

void CandisTouchInput::RequestSwipeTrace(uint8_t id, const Contact& contact, int64_t up_us) {
    constexpr int64_t kMaxSwipeUs = 700000;
    constexpr int64_t kMinTraceIntervalUs = 750000;
    constexpr int64_t kFollowUpWindowUs = 250000;
    constexpr int32_t kMinTravelPixels = 8;
    const bool follow_up = contact.previous_up_us != 0 && contact.down_us - contact.previous_up_us < kFollowUpWindowUs;
    auto* background = background_.load(std::memory_order_acquire);
    if (background == nullptr || (!follow_up && up_us - last_swipe_trace_us_ < kMinTraceIntervalUs) ||
        up_us - contact.down_us > kMaxSwipeUs ||
        (std::abs(contact.x - contact.start_x) < kMinTravelPixels &&
         std::abs(contact.y - contact.start_y) < kMinTravelPixels)) {
        return;
    }
    auto* trace = static_cast<SwipeTrace*>(heap_caps_malloc(sizeof(SwipeTrace), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (trace != nullptr) {
        *trace = {.contact = contact, .up_us = up_us, .irq_delay_max_us = irq_delay_max_us_, .id = id};
        if (background->Submit(EmitSwipeTrace, trace)) {
            last_swipe_trace_us_ = up_us;
            irq_delay_max_us_ = 0U;
        } else {
            heap_caps_free(trace);
        }
    }
}

void CandisTouchInput::EmitSwipeTrace(void* context) {
    auto* trace = static_cast<SwipeTrace*>(context);
    const Contact& contact = trace->contact;
    const int64_t press_gap_us = contact.previous_up_us == 0 ? -1 : contact.down_us - contact.previous_up_us;
    ESP_LOGI(kTag,
             "swipe id=%u from=%" PRId32 ",%" PRId32 " to=%" PRId32 ",%" PRId32 " duration=%" PRIi64
             " us reports=%" PRIu32 " max_gap=%" PRIu32 " us lift_gap=%" PRIi64 " us recovered=%" PRIu32
             " irq_delay=%" PRIu32 " us press_gap=%" PRIi64 " us",
             trace->id, contact.start_x, contact.start_y, contact.x, contact.y, trace->up_us - contact.down_us,
             contact.reports, contact.max_report_gap_us, trace->up_us - contact.last_report_us,
             contact.recovered_reports, trace->irq_delay_max_us, press_gap_us);
    heap_caps_free(trace);
}

void CandisTouchInput::EmitTrace(void* context) {
    auto* snapshot = static_cast<TraceSnapshot*>(context);
    const int64_t origin = snapshot->count != 0U ? snapshot->records[0].timestamp_us : 0;
    ESP_LOGI(kTag, "touch trace: %u reports", snapshot->count);
    for (uint32_t index = 0U; index < snapshot->count; ++index) {
        const TouchTraceRecord& record = snapshot->records[index];
        const auto& report = record.report;
        ESP_LOGI(kTag,
                 "  +%8" PRIi64 " us int=%u f=%02" PRIx32
                 " %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x"
                 " | %02x %02x %02x active=%04" PRIx16,
                 record.timestamp_us - origin, (record.flags & kTraceInterruptLow) != 0U ? 1U : 0U, record.flags,
                 report[0], report[1], report[2], report[3], report[4], report[5], report[6], report[7], report[8],
                 report[9], report[10], report[11], report[12], report[13], report[14], record.active_ids);
        vTaskDelay(pdMS_TO_TICKS(kTraceLineDelayMs));
    }
    heap_caps_free(snapshot);
}

}  // namespace micropixel::platform::candis
