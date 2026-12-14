#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/transports/ascii_line_framer.hpp"
#include "platform/transports/development_local_control.hpp"
#include "tinyusb_cdc_acm.h"

namespace micropixel::platform::transports {

// Event-driven local-control transport over an already initialized TinyUSB CDC
// interface. ESP-Mosaico shares this endpoint with the application console.
class TinyUsbCdcLocalControl final : public DevelopmentLocalControlTransport {
   public:
    enum class InterfaceLifetime { kPersistent, kBoardManaged };

    explicit TinyUsbCdcLocalControl(tinyusb_cdcacm_itf_t interface = TINYUSB_CDC_ACM_0,
                                    InterfaceLifetime lifetime = InterfaceLifetime::kPersistent)
        : interface_(interface), board_managed_(lifetime == InterfaceLifetime::kBoardManaged) {}

    [[nodiscard]] esp_err_t Start(DevelopmentCommandSink development_sink = nullptr,
                                  void* development_context = nullptr) override;

    void Bind(device::LocalControlCommandSink command_sink, device::LocalControlResponseSource response_source,
              void* context) override;
    void Unbind(void* context) override;
    void NotifyResponseReady() override;

    // Pair these around an uninstall/reinstall of the board-owned TinyUSB driver.
    // Suspend returns once every outstanding TinyUSB I/O call has left the driver.
    void SuspendInterface();
    void ResumeInterface();

    void LockOutput() override;
    [[nodiscard]] bool WriteAll(const void* data, size_t size) override;
    void FlushOutput(uint32_t timeout_ms) override;
    void UnlockOutput() override;

   private:
    static constexpr size_t kCommandCapacity = 4608U;
    static constexpr size_t kResponseCapacity = 2048U;

    static void TaskEntry(void* context);
    static void ReceiveEvent(int interface_number, cdcacm_event_t* event);
    void Run();
    void ProcessCommand(const char* command);
    void DispatchLocalCommands(const char* next = nullptr);
    void DrainResponses();
    [[nodiscard]] std::unique_lock<std::recursive_mutex> LockManagedInterface();

    std::atomic<device::LocalControlCommandSink> command_sink_{};
    std::atomic<device::LocalControlResponseSource> response_source_{};
    std::atomic<void*> command_context_{};
    std::atomic<bool> bound_once_{};
    DevelopmentCommandSink development_sink_{};
    void* development_context_{};
    char* command_{};
    size_t early_command_bytes_{};
    uint8_t* io_workspace_{};
    AsciiLineFramer line_framer_{};
    std::recursive_mutex interface_mutex_;
    std::atomic<bool> interface_available_{true};
    bool reset_input_{};
    TaskHandle_t task_{};
    tinyusb_cdcacm_itf_t interface_{};
    const bool board_managed_;
    inline static std::atomic<TinyUsbCdcLocalControl*> active_instance_{};
};

}  // namespace micropixel::platform::transports
