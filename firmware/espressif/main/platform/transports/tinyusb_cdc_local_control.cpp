#include "platform/transports/tinyusb_cdc_local_control.hpp"

#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "platform/transports/log_output_lock.hpp"
#include "work/task_policy.hpp"

namespace micropixel::platform::transports {
namespace {

constexpr char kTag[] = "tinyusb_local_control";
constexpr char kProtocolPrefix[] = "MPX1 ";
constexpr size_t kReadCapacity = 512U;
// Command buffers already live on the heap; the remaining depth is libc
// printf, mbedtls base64 and TinyUSB write paths. 4 KiB left ~220 B of
// headroom while serving diagnostics, which is one bad day away from
// corrupting the transport we rely on for recovery.
constexpr uint32_t kTaskStackSize = 8U * 1024U;

}  // namespace

esp_err_t TinyUsbCdcLocalControl::Start(DevelopmentCommandSink development_sink, void* development_context) {
    if (task_ != nullptr) {
        return ESP_OK;
    }
    if (!tinyusb_cdcacm_initialized(interface_)) {
        return ESP_ERR_INVALID_STATE;
    }
    development_sink_ = development_sink;
    development_context_ = development_context;
    command_ =
        static_cast<char*>(heap_caps_calloc(kCommandCapacity, sizeof(char), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    io_workspace_ = static_cast<uint8_t*>(
        heap_caps_calloc(kResponseCapacity, sizeof(uint8_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (command_ == nullptr || io_workspace_ == nullptr) {
        heap_caps_free(command_);
        command_ = nullptr;
        heap_caps_free(io_workspace_);
        io_workspace_ = nullptr;
        return ESP_ERR_NO_MEM;
    }
    line_framer_.Bind(command_, kCommandCapacity);
    if (xTaskCreatePinnedToCore(TaskEntry, "micropixel_cdc", kTaskStackSize, this,
                                task_policy::kUsbLocalControlPriority, &task_, task_policy::kSystemCore) != pdPASS) {
        heap_caps_free(command_);
        command_ = nullptr;
        heap_caps_free(io_workspace_);
        io_workspace_ = nullptr;
        return ESP_ERR_NO_MEM;
    }
    active_instance_.store(this, std::memory_order_release);
    const esp_err_t status = tinyusb_cdcacm_register_callback(interface_, CDC_EVENT_RX, ReceiveEvent);
    if (status != ESP_OK) {
        active_instance_.store(nullptr, std::memory_order_release);
        vTaskDelete(task_);
        task_ = nullptr;
        heap_caps_free(command_);
        command_ = nullptr;
        heap_caps_free(io_workspace_);
        io_workspace_ = nullptr;
        return status;
    }
    ESP_LOGI(kTag, "TinyUSB CDC transport ready; protocol=MPX1, command_buffer=%zu", kCommandCapacity);
    return ESP_OK;
}

void TinyUsbCdcLocalControl::Bind(device::LocalControlCommandSink command_sink,
                                  device::LocalControlResponseSource response_source, void* context) {
    command_context_.store(context, std::memory_order_release);
    response_source_.store(response_source, std::memory_order_release);
    command_sink_.store(command_sink, std::memory_order_release);
    // The worker reads only after a notification, and the USB stack reports new data only
    // from the moment Start() installed its callback. A request that arrived earlier is
    // still in the RX buffer with nothing to wake it, so it is woken here: this is the
    // point where the commands it holds have somewhere to go.
    NotifyResponseReady();
}

void TinyUsbCdcLocalControl::Unbind(void* context) {
    if (command_context_.load(std::memory_order_acquire) != context) {
        return;
    }
    command_sink_.store(nullptr, std::memory_order_release);
    response_source_.store(nullptr, std::memory_order_release);
    command_context_.store(nullptr, std::memory_order_release);
}

void TinyUsbCdcLocalControl::NotifyResponseReady() {
    if (task_ != nullptr) {
        xTaskNotifyGive(task_);
    }
}

void TinyUsbCdcLocalControl::SuspendInterface() {
    // Cancel long writes before waiting for an in-progress read or flush.
    interface_available_.store(false, std::memory_order_release);
    std::lock_guard lock(interface_mutex_);
    reset_input_ = true;
}

void TinyUsbCdcLocalControl::ResumeInterface() {
    interface_available_.store(true, std::memory_order_release);
    NotifyResponseReady();
}

void TinyUsbCdcLocalControl::LockOutput() {
    // Take the interface first: a driver read or flush can itself emit a log.
    interface_mutex_.lock();
    LockLogOutput();
    FlushOutput(1000U);
}

bool TinyUsbCdcLocalControl::WriteAll(const void* data, size_t size) {
    std::lock_guard lock(interface_mutex_);
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (size > 0U) {
        if (!interface_available_.load(std::memory_order_acquire)) {
            return false;
        }
        const size_t queued = tinyusb_cdcacm_write_queue(interface_, bytes, size);
        if (queued > 0U) {
            bytes += queued;
            size -= queued;
        }
        if (size > 0U && tinyusb_cdcacm_write_flush(interface_, pdMS_TO_TICKS(1000U)) != ESP_OK) {
            return false;
        }
    }
    return true;
}

void TinyUsbCdcLocalControl::FlushOutput(uint32_t timeout_ms) {
    std::lock_guard lock(interface_mutex_);
    if (interface_available_.load(std::memory_order_acquire)) {
        (void)tinyusb_cdcacm_write_flush(interface_, pdMS_TO_TICKS(timeout_ms));
    }
}

void TinyUsbCdcLocalControl::UnlockOutput() {
    UnlockLogOutput();
    interface_mutex_.unlock();
}

void TinyUsbCdcLocalControl::TaskEntry(void* context) { static_cast<TinyUsbCdcLocalControl*>(context)->Run(); }

void TinyUsbCdcLocalControl::ReceiveEvent(int interface_number, cdcacm_event_t* event) {
    TinyUsbCdcLocalControl* instance = active_instance_.load(std::memory_order_acquire);
    if (instance == nullptr || event == nullptr || event->type != CDC_EVENT_RX ||
        interface_number != static_cast<int>(instance->interface_) || instance->task_ == nullptr) {
        return;
    }
    xTaskNotifyGive(instance->task_);
}

void TinyUsbCdcLocalControl::Run() {
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        size_t received = 0U;
        do {
            received = 0U;
            esp_err_t status;
            {
                std::lock_guard lock(interface_mutex_);
                if (!interface_available_.load(std::memory_order_acquire)) {
                    break;
                }
                if (reset_input_) {
                    line_framer_.Bind(command_, kCommandCapacity);
                    reset_input_ = false;
                }
                status = tinyusb_cdcacm_read(interface_, io_workspace_, kReadCapacity, &received);
            }
            if (status != ESP_OK) {
                ESP_LOGW(kTag, "TinyUSB CDC read failed: %s", esp_err_to_name(status));
                break;
            }
            if (received > 0U) {
                line_framer_.Consume(io_workspace_, received, [this](const char* command) { ProcessCommand(command); });
            }
            DrainResponses();
        } while (received > 0U);
    }
}

void TinyUsbCdcLocalControl::ProcessCommand(const char* command) {
    if (std::strncmp(command, kProtocolPrefix, sizeof(kProtocolPrefix) - 1U) == 0) {
        const device::LocalControlCommandSink sink = command_sink_.load(std::memory_order_acquire);
        void* context = command_context_.load(std::memory_order_acquire);
        if (sink != nullptr && context != nullptr) {
            sink(context, command);
        }
        return;
    }
    if (development_sink_ != nullptr) {
        development_sink_(development_context_, command);
    }
}

void TinyUsbCdcLocalControl::DrainResponses() {
    const device::LocalControlResponseSource source = response_source_.load(std::memory_order_acquire);
    void* context = command_context_.load(std::memory_order_acquire);
    if (source == nullptr || context == nullptr) {
        return;
    }
    auto* response = reinterpret_cast<char*>(io_workspace_);
    std::memset(response, 0, kResponseCapacity);
    while (source(context, response, kResponseCapacity)) {
        const size_t length = ::strnlen(response, kResponseCapacity);
        if (length == 0U || length == kResponseCapacity) {
            continue;
        }
        LockOutput();
        const char newline = '\n';
        const bool written =
            WriteAll(&newline, sizeof(newline)) && WriteAll(response, length) && WriteAll(&newline, sizeof(newline));
        FlushOutput(1000U);
        UnlockOutput();
        if (!written) {
            ESP_LOGW(kTag, "local control response write failed");
            return;
        }
        std::memset(response, 0, kResponseCapacity);
    }
}

}  // namespace micropixel::platform::transports
