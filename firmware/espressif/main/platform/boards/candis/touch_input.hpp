// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "device/contracts/input.hpp"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_cst9220.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "platform/boards/candis/touch_report.hpp"
#include "platform/buses/i2c_executor.hpp"
#include "platform/lvgl/host_pointer_event_queue.hpp"

namespace micropixel::platform::candis {

// Interrupt-driven CST9220 input that reads the controller's report page itself.
//
// The controller reports events, not a snapshot: a finger that has not moved can be
// missing from a report while another finger moves. Treating a missing record as a lift
// is what makes a held finger "drop" as soon as a second finger lands. A finger is
// therefore lifted only by its own release record. Idle, acknowledgement echoes and
// malformed reports leave every contact as it was.
//
// Threads: the GPIO ISR only counts edges and posts work. The I2C executor owns the
// controller, the report parser and the contact table. A separate task delivers the
// resulting events so a wait on the UI lock never holds the I2C executor.
class CandisTouchInput final : public device::Input {
   public:
    static constexpr uint32_t kControllerPoints = 2U;

    CandisTouchInput(int32_t width, int32_t height);
    CandisTouchInput(const CandisTouchInput&) = delete;
    CandisTouchInput& operator=(const CandisTouchInput&) = delete;
    ~CandisTouchInput() override;

    // Resets and identifies the controller on the calling task; the identification
    // sequence is the only controller access that does not run on the I2C executor.
    [[nodiscard]] esp_err_t Initialize(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor);
    // Arms the INT -> executor path once the executor runs.
    [[nodiscard]] esp_err_t Start();
    [[nodiscard]] esp_err_t SetSleeping(bool sleeping);
    [[nodiscard]] bool available() const { return touch_ != nullptr; }
    // How reports are read: the controller's raw page, or the driver's filtered list.
    [[nodiscard]] const char* protocol() const {
        return touch_ == nullptr ? "none" : (legacy_protocol_ ? "driver-filtered" : "raw");
    }

    [[nodiscard]] int32_t GetInfo(micropixel_input_info_t& info) override;
    void BindTouchSink(device::TouchSink sink, void* context) override;
    void UnbindTouchSink(void* context) override;
    [[nodiscard]] bool InjectTouch(const device::TouchSample& sample) override;

   private:
    static constexpr uint8_t kReportPage = 0xd0U;
    static constexpr uint16_t kLegacyProjectId = 0x542fU;
    static constexpr uint32_t kMaxReportsPerPass = 4U;
    // Moving contacts on this controller usually report every 10 ms.
    static constexpr uint64_t kReportRecoveryUs = 12000U;
    // Upper bound on recovery reads a dropped edge may cost before it is given up.
    static constexpr uint8_t kDroppedEdgeMaxRetries = 8U;
    // The record header carries the finger id in its upper nibble.
    static constexpr uint8_t kContactSlots = 16U;
    static constexpr size_t kDispatchCapacity = 32U;
    static constexpr uint32_t kDispatchStackBytes = 4096U;

    struct Contact final {
        bool active{};
        int32_t x{};
        int32_t y{};
    };

    using Report = std::array<uint8_t, touch_report::kBytes>;

    enum class ReadResult : uint8_t { kConsumed, kNotReady, kBusError };
    enum class State : uint8_t { kStopped, kAwake, kSleeping };

    static void IRAM_ATTR InterruptEntry(void* argument);
    static esp_err_t SleepOnWorker(void* context);
    static esp_err_t WakeOnWorker(void* context);
    static esp_err_t ProcessEntry(void* context);
    static esp_err_t RecoveryEntry(void* context);
    static void RecoveryTimerEntry(void* context);
    static void DispatchEntry(void* context);
    static int32_t Mirrored(uint16_t raw, int32_t extent);

    void Process();
    void RearmRecoveryTimer();
    [[nodiscard]] ReadResult ReadOne();
    void ApplyReport(const Report& report, int64_t timestamp_us);
    // Legacy firmware: the driver reads and filters the report and a finger that is
    // missing from it has lifted.
    [[nodiscard]] ReadResult ApplyDriverReport(int64_t timestamp_us);
    void Emit(uint8_t id, int32_t x, int32_t y, device::TouchPhase phase, int64_t timestamp_us);
    void DispatchLoop();
    void Deliver(const device::TouchSample& sample);
    [[nodiscard]] bool QueueSample(const device::TouchSample& sample);
    void StopDispatch();

    const int32_t width_;
    const int32_t height_;
    // Written by the ISR. The executor pointer is read from the ISR, so this object has
    // to live in internal memory.
    std::atomic<bool> work_pending_{false};
    // An edge arrived whose ISR job could not be queued: the controller is waiting with
    // INT low and no finger down yet, so the recovery timer has to go and read it.
    std::atomic<bool> dropped_edge_{false};
    // Recovery reads that hit a bus error for that edge; bounded by kDroppedEdgeMaxRetries.
    std::atomic<uint8_t> dropped_edge_retries_{0U};
    std::atomic<uint32_t> interrupts_{0U};
    buses::I2cExecutor* executor_{};
    esp_timer_handle_t recovery_timer_{};
    esp_lcd_touch_handle_t touch_{};
    std::array<Contact, kContactSlots> contacts_{};
    StaticSemaphore_t dispatch_stopped_storage_{};
    SemaphoreHandle_t dispatch_stopped_{};
    portMUX_TYPE sink_lock_ = portMUX_INITIALIZER_UNLOCKED;
    // The queue coalesces or discards moves before consuming space for boundaries.
    lvgl::HostPointerEventQueue<kDispatchCapacity> dispatch_queue_{};
    TaskHandle_t dispatch_task_{};
    bool dispatch_overflow_{};
    device::TouchSink sink_{};
    void* sink_context_{};
    std::atomic<State> state_{State::kStopped};
    bool legacy_protocol_{};
};

}  // namespace micropixel::platform::candis
