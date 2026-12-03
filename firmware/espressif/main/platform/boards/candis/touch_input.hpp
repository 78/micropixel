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

namespace micropixel::work {
class BackgroundExecutor;
}

namespace micropixel::platform::candis {

// One raw controller report as it left the CST9220, for the multi-touch trace.
struct TouchTraceRecord final {
    int64_t timestamp_us{};
    uint32_t flags{};
    uint16_t active_ids{};
    std::array<uint8_t, touch_report::kBytes> report{};
};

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
    static constexpr size_t kTraceRecords = 32U;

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
    // Without a background executor the raw-report trace is kept but never printed.
    void BindBackgroundExecutor(work::BackgroundExecutor& executor) {
        background_.store(&executor, std::memory_order_release);
    }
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
    static constexpr int64_t kTraceMinimumGapUs = 2000000;
    // A pause this long between the reports of one contact dumps the read trace: it
    // shows whether the controller sent nothing, the reads failed or no edge arrived.
    static constexpr uint32_t kGapTraceUs = 20000U;
    // The record header carries the finger id in its upper nibble.
    static constexpr uint8_t kContactSlots = 16U;
    static constexpr size_t kDispatchCapacity = 32U;
    static constexpr uint32_t kDispatchStackBytes = 4096U;

    enum TraceFlags : uint32_t {
        kTraceInterruptLow = 1U << 0U,
        kTraceReadError = 1U << 1U,
        kTraceAckEcho = 1U << 2U,
        kTraceMalformed = 1U << 3U,
        kTraceIdle = 1U << 4U,
        kTraceRecovery = 1U << 5U,
    };

    struct Contact final {
        bool active{};
        int32_t x{};
        int32_t y{};
        int32_t start_x{};
        int32_t start_y{};
        int64_t down_us{};
        int64_t previous_up_us{};
        int64_t last_report_us{};
        uint32_t reports{};
        uint32_t max_report_gap_us{};
        uint32_t recovered_reports{};
    };

    // Trace snapshot handed to the background executor; allocate it in PSRAM.
    struct TraceSnapshot final {
        uint32_t count{};
        TouchTraceRecord records[kTraceRecords]{};
    };

    struct SwipeTrace final {
        Contact contact{};
        int64_t up_us{};
        uint32_t irq_delay_max_us{};
        uint8_t id{};
    };

    struct DispatchTiming final {
        uint32_t samples{};
        uint32_t queue_max_us{};
        uint32_t sink_max_us{};
        uint32_t queue_over_16ms{};
        uint32_t sink_over_16ms{};
        uint64_t queue_total_us{};
        uint64_t sink_total_us{};
        bool injected{};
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
    static void EmitTrace(void* context);
    static void EmitSwipeTrace(void* context);
    static void EmitDispatchTiming(void* context);
    static int32_t Mirrored(uint16_t raw, int32_t extent);

    void Process(bool recovery);
    void RearmRecoveryTimer();
    [[nodiscard]] ReadResult ReadOne(bool recovery);
    // Returns true when the last finger of a multi-touch gesture lifts.
    [[nodiscard]] bool ApplyReport(const Report& report, int64_t timestamp_us, bool recovery);
    // Legacy firmware: the driver reads and filters the report and a finger that is
    // missing from it has lifted.
    [[nodiscard]] ReadResult ApplyDriverReport(int64_t timestamp_us);
    void Emit(uint8_t id, int32_t x, int32_t y, device::TouchPhase phase, int64_t timestamp_us);
    void DispatchLoop();
    void Deliver(const device::TouchSample& sample);
    void RecordDispatchTiming(uint32_t queue_us, uint32_t sink_us, bool injected = false);
    void StopDispatch();
    void RecordTrace(const Report& report, uint32_t flags);
    void RequestTraceDump(int64_t now_us);
    void RequestSwipeTrace(uint8_t id, const Contact& contact, int64_t up_us);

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
    // Only short intervals are measured, so subtraction handles timer wrap.
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    std::atomic<uint32_t> interrupt_us_{};
    buses::I2cExecutor* executor_{};
    esp_timer_handle_t recovery_timer_{};
    std::atomic<work::BackgroundExecutor*> background_{};
    esp_lcd_touch_handle_t touch_{};
    std::array<Contact, kContactSlots> contacts_{};
    // Longest wait between an edge and the executor starting its read.
    uint32_t irq_delay_max_us_{};
    // Guarded by sink_lock_: written on the I2C executor, copied for a trace dump.
    std::array<TouchTraceRecord, kTraceRecords> trace_{};
    uint32_t trace_head_{};
    uint32_t trace_size_{};
    bool trace_multitouch_{};
    int64_t last_dump_us_{};
    int64_t last_swipe_trace_us_{};
    int64_t last_single_up_us_{};
    StaticSemaphore_t dispatch_stopped_storage_{};
    SemaphoreHandle_t dispatch_stopped_{};
    portMUX_TYPE sink_lock_ = portMUX_INITIALIZER_UNLOCKED;
    // The queue coalesces or discards moves before consuming space for boundaries.
    lvgl::HostPointerEventQueue<kDispatchCapacity> dispatch_queue_{};
    TaskHandle_t dispatch_task_{};
    bool dispatch_overflow_{};
    std::array<DispatchTiming, 2> dispatch_timing_{};
    device::TouchSink sink_{};
    void* sink_context_{};
    std::atomic<State> state_{State::kStopped};
    bool legacy_protocol_{};
};

}  // namespace micropixel::platform::candis
