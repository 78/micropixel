#include "platform/boards/candis/usb_cdc_console.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "host/logging/system_log_buffer.hpp"
#include "platform/boards/candis/usb_cdc_early_log_buffer.hpp"
#include "platform/boards/candis/usb_download_reset_detector.hpp"
#include "platform/transports/tinyusb_cdc_local_control.hpp"
#include "soc/lp_system_struct.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"
#include "vfs_tinyusb.h"
#include "work/task_policy.hpp"

namespace micropixel::platform::candis {
namespace {

char kLanguageId[] = {0x09, 0x04};
char gUsbSerialNumber[13] = {};
const char* gUsbStringDescriptors[] = {
    kLanguageId, "Espressif Systems", "MicroPixel Candis", gUsbSerialNumber, "MicroPixel CDC Console",
};
UsbDownloadResetDetector gDownloadResetDetector;
esp_timer_handle_t gApplicationRestartTimer = nullptr;
esp_timer_handle_t gDownloadRestartTimer = nullptr;
esp_timer_handle_t gEarlyLogReplayTimer = nullptr;
esp_timer_handle_t gEarlyLogExpiryTimer = nullptr;

constexpr size_t kEarlyLogCapacity = 16U * 1024U;
constexpr uint64_t kEarlyLogLifetimeUs = 10U * 1000U * 1000U;
// One record is replayed per write. The CDC console driver drops whatever does
// not fit its transmit buffer, so a record must always fit with room to spare,
// including the "[APP <id>] " prefix of a Guest record.
constexpr size_t kEarlyLogLine = 512U;
static_assert(kEarlyLogLine + 80U < CONFIG_TINYUSB_CDC_TX_BUFSIZE);
// Long enough for one record to leave the transmit buffer before the next one.
constexpr uint64_t kReplayLineDelayUs = 4'000U;
// A terminal that opened the port has this long to settle before the replay starts.
constexpr uint64_t kReplaySettleUs = 100'000U;
// esptool and the IDF tools request this line coding to reach the ROM of a chip
// whose download port is its USB OTG controller.
constexpr uint32_t kDownloadTouchBaud = 1200U;

struct HeapCapsDeleter final {
    void operator()(char* storage) const { heap_caps_free(storage); }
};

using EarlyLogStorage = std::unique_ptr<char[], HeapCapsDeleter>;
UsbCdcEarlyLogBuffer gEarlyLogBuffer;
EarlyLogStorage gEarlyLogStorage;
portMUX_TYPE gEarlyLogLock = portMUX_INITIALIZER_UNLOCKED;
// All three are guarded by gEarlyLogLock.
bool gEarlyLogCaptureActive = false;
// Set while a replay is scheduled or running; cleared to end it.
bool gEarlyLogReplayScheduled = false;
// Set only while the replay callback is between its lock sections.
bool gEarlyLogReplayRunning = false;
bool gSystemLogSubscribed = false;
// Owned by the serialized board power transitions.
bool gUsbDriverInstalled{};
bool gVfsRegistered{};
bool gConsoleAttached{};
esp_err_t gDriverTeardownError{ESP_OK};
std::atomic<transports::TinyUsbCdcLocalControl*> gLocalControl{};
// esptool and a terminal that reopens the port after a wake both drive DTR/RTS through the
// same sequence. The host's own enumeration after a restart looks like the reset signature
// for a moment, so reset requests are ignored until the line has been quiet this long.
constexpr int64_t kRestartGuardUs = 1500LL * 1000LL;
std::atomic<int64_t> gIgnoreResetsUntilUs{0};

// True while the restart-on-signature logic is still in its guard window.
bool ResetRequestsIgnored() {
    const int64_t until = gIgnoreResetsUntilUs.load(std::memory_order_acquire);
    return until != 0 && esp_timer_get_time() < until;
}

void CaptureEarlyLog(void*, const firmware::logging::LogRecordView& record) {
    // Copying one bounded record is the only work done with interrupts masked.
    constexpr std::string_view kAppPrefix = "[APP ";
    constexpr std::string_view kAppSeparator = "] ";
    constexpr std::string_view kNewline = "\n";
    const std::string_view message = record.message.substr(0U, kEarlyLogLine);
    portENTER_CRITICAL(&gEarlyLogLock);
    if (gEarlyLogCaptureActive) {
        if (record.source == firmware::logging::LogSource::kApp) {
            gEarlyLogBuffer.Append(std::span<const char>(kAppPrefix));
            gEarlyLogBuffer.Append(std::span<const char>(record.app_id));
            gEarlyLogBuffer.Append(std::span<const char>(kAppSeparator));
        }
        gEarlyLogBuffer.Append(std::span<const char>(message));
        if (!message.ends_with('\n')) {
            gEarlyLogBuffer.Append(std::span<const char>(kNewline));
        }
    }
    portEXIT_CRITICAL(&gEarlyLogLock);
}

// Returns the ring's PSRAM. The caller makes sure no replay callback reads the
// ring afterwards: either it is that callback, or gEarlyLogReplayRunning is false.
void ReleaseEarlyLogStorage() {
    portENTER_CRITICAL(&gEarlyLogLock);
    EarlyLogStorage storage = std::move(gEarlyLogStorage);
    gEarlyLogBuffer.Release();
    portEXIT_CRITICAL(&gEarlyLogLock);
}

// Ends capture and any scheduled replay. Safe from any task; a replay callback
// that is already running releases the ring itself when its record is out.
void StopEarlyLogCapture() {
    portENTER_CRITICAL(&gEarlyLogLock);
    gEarlyLogCaptureActive = false;
    gEarlyLogReplayScheduled = false;
    const bool replay_running = gEarlyLogReplayRunning;
    portEXIT_CRITICAL(&gEarlyLogLock);
    if (gEarlyLogReplayTimer != nullptr) {
        (void)esp_timer_stop(gEarlyLogReplayTimer);
    }
    if (gEarlyLogExpiryTimer != nullptr) {
        (void)esp_timer_stop(gEarlyLogExpiryTimer);
    }
    if (!replay_running) {
        ReleaseEarlyLogStorage();
    }
}

void ArmEarlyLogExpiry() {
    portENTER_CRITICAL(&gEarlyLogLock);
    const bool capture_active = gEarlyLogCaptureActive;
    portEXIT_CRITICAL(&gEarlyLogLock);
    if (capture_active && gEarlyLogExpiryTimer != nullptr) {
        (void)esp_timer_stop(gEarlyLogExpiryTimer);
        if (esp_timer_start_once(gEarlyLogExpiryTimer, kEarlyLogLifetimeUs) != ESP_OK) {
            StopEarlyLogCapture();
        }
    }
}

void ScheduleEarlyLogReplay() {
    portENTER_CRITICAL(&gEarlyLogLock);
    const bool should_schedule = gEarlyLogCaptureActive && !gEarlyLogReplayScheduled;
    if (should_schedule) {
        gEarlyLogReplayScheduled = true;
    }
    portEXIT_CRITICAL(&gEarlyLogLock);
    if (!should_schedule) {
        return;
    }
    if (gEarlyLogExpiryTimer != nullptr) {
        (void)esp_timer_stop(gEarlyLogExpiryTimer);
    }
    if (gEarlyLogReplayTimer == nullptr || esp_timer_start_once(gEarlyLogReplayTimer, kReplaySettleUs) != ESP_OK) {
        StopEarlyLogCapture();
    }
}

void CancelEarlyLogReplay(bool resume_expiry) {
    portENTER_CRITICAL(&gEarlyLogLock);
    const bool replay_running = gEarlyLogReplayRunning;
    const bool capture_active = gEarlyLogCaptureActive;
    gEarlyLogReplayScheduled = false;
    portEXIT_CRITICAL(&gEarlyLogLock);
    if (gEarlyLogReplayTimer != nullptr) {
        (void)esp_timer_stop(gEarlyLogReplayTimer);
    }
    // A replay that already started has ended capture, so its ring is the
    // last reference to the storage.
    if (!replay_running && !capture_active) {
        ReleaseEarlyLogStorage();
    }
    if (resume_expiry) {
        ArmEarlyLogExpiry();
    }
}

// Position of the replay in the ring. The replay callbacks all run on the timer
// task and the ring is never written to while they run.
size_t gReplaySegment = 0U;
size_t gReplayOffset = 0U;

// Next record of the ring, or an empty span once every record was replayed.
std::span<const char> NextReplayLine() {
    portENTER_CRITICAL(&gEarlyLogLock);
    const std::array<std::span<const char>, 2U> segments = gEarlyLogBuffer.Segments();
    portEXIT_CRITICAL(&gEarlyLogLock);
    while (gReplaySegment < segments.size()) {
        const std::span<const char> segment = segments[gReplaySegment];
        if (segment.empty()) {
            ++gReplaySegment;
            continue;
        }
        const auto begin = segment.begin() + static_cast<std::ptrdiff_t>(gReplayOffset);
        const auto newline = std::find(begin, segment.end(), '\n');
        const size_t end =
            newline != segment.end() ? static_cast<size_t>(newline - segment.begin()) + 1U : segment.size();
        const std::span<const char> record(segment.data() + gReplayOffset, end - gReplayOffset);
        gReplayOffset = end;
        if (end == segment.size()) {
            ++gReplaySegment;
            gReplayOffset = 0U;
        }
        if (!record.empty()) {
            return record;
        }
    }
    return {};
}

void FinishEarlyLogReplay() {
    portENTER_CRITICAL(&gEarlyLogLock);
    gEarlyLogReplayScheduled = false;
    gEarlyLogReplayRunning = false;
    portEXIT_CRITICAL(&gEarlyLogLock);
    ReleaseEarlyLogStorage();
}

void WriteReplayHeading(size_t buffered_bytes, size_t dropped_bytes) {
    std::array<char, 128U> heading{};
    const int heading_size = std::snprintf(heading.data(), heading.size(),
                                           "\r\n--- MicroPixel early boot log: %zu bytes, %zu dropped ---\r\n",
                                           buffered_bytes, dropped_bytes);
    if (heading_size > 0) {
        (void)std::fwrite(heading.data(), 1U, std::min(static_cast<size_t>(heading_size), heading.size() - 1U), stdout);
        (void)std::fflush(stdout);
    }
}

// The first tick freezes the ring. Each later tick continues from the same cursor.
void ReplayEarlyLog(void*) {
    portENTER_CRITICAL(&gEarlyLogLock);
    if (!gEarlyLogReplayScheduled) {
        portEXIT_CRITICAL(&gEarlyLogLock);
        return;
    }
    gEarlyLogReplayRunning = true;
    const bool first = gEarlyLogCaptureActive;
    gEarlyLogCaptureActive = false;
    const size_t buffered_bytes = gEarlyLogBuffer.size();
    const size_t dropped_bytes = gEarlyLogBuffer.dropped_bytes();
    portEXIT_CRITICAL(&gEarlyLogLock);
    if (first) {
        WriteReplayHeading(buffered_bytes, dropped_bytes);
        gReplaySegment = 0U;
        gReplayOffset = 0U;
    }
    const std::span<const char> record = NextReplayLine();
    if (record.empty()) {
        constexpr char kFooter[] = "\r\n--- end MicroPixel early boot log ---\r\n";
        (void)std::fwrite(kFooter, 1U, sizeof(kFooter) - 1U, stdout);
        (void)std::fflush(stdout);
        FinishEarlyLogReplay();
        return;
    }
    (void)std::fwrite(record.data(), 1U, record.size(), stdout);
    (void)std::fflush(stdout);
    portENTER_CRITICAL(&gEarlyLogLock);
    const bool continuing = gEarlyLogReplayScheduled;
    gEarlyLogReplayRunning = false;
    portEXIT_CRITICAL(&gEarlyLogLock);
    if (!continuing || esp_timer_start_once(gEarlyLogReplayTimer, kReplayLineDelayUs) != ESP_OK) {
        FinishEarlyLogReplay();
    }
}

void ExpireEarlyLog(void*) {
    portENTER_CRITICAL(&gEarlyLogLock);
    const bool expired = gEarlyLogCaptureActive && !gEarlyLogReplayScheduled;
    if (expired) {
        gEarlyLogCaptureActive = false;
    }
    portEXIT_CRITICAL(&gEarlyLogLock);
    if (expired) {
        ReleaseEarlyLogStorage();
    }
}

bool StartEarlyLogCapture() {
    portENTER_CRITICAL(&gEarlyLogLock);
    const bool already_active = gEarlyLogCaptureActive;
    portEXIT_CRITICAL(&gEarlyLogLock);
    if (already_active) {
        return true;
    }

    EarlyLogStorage storage(
        static_cast<char*>(heap_caps_malloc(kEarlyLogCapacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
    if (storage == nullptr) {
        return false;
    }
    if (!gSystemLogSubscribed) {
        gSystemLogSubscribed = firmware::logging::SystemLogs().Subscribe(CaptureEarlyLog, nullptr);
        if (!gSystemLogSubscribed) {
            return false;
        }
    }
    portENTER_CRITICAL(&gEarlyLogLock);
    gEarlyLogStorage = std::move(storage);
    gEarlyLogBuffer.Reset(std::span<char>(gEarlyLogStorage.get(), kEarlyLogCapacity));
    gEarlyLogCaptureActive = true;
    gEarlyLogReplayScheduled = false;
    portEXIT_CRITICAL(&gEarlyLogLock);
    return true;
}

void RestartApplication(void*) { esp_restart(); }

void RestartInDownloadMode(void*) { esp_restart(); }

// The host finished enumerating: the CDC data endpoints exist from here on. Logged
// because a port that enumerates but takes no writes is what an un-armed RX endpoint
// looks like from the outside.
void OnUsbDeviceEvent(tinyusb_event_t* event, void*) {
    if (event == nullptr) {
        return;
    }
    if (event->id == TINYUSB_EVENT_ATTACHED) {
        ESP_LOGI("candis_usb", "USB attached: cdc initialized=%d mounted=%d connected=%d rx available=%u",
                 tinyusb_cdcacm_initialized(TINYUSB_CDC_ACM_0) ? 1 : 0, tud_mounted() ? 1 : 0,
                 tud_cdc_n_connected(TINYUSB_CDC_ACM_0) ? 1 : 0,
                 static_cast<unsigned>(tud_cdc_n_available(TINYUSB_CDC_ACM_0)));
    } else if (event->id == TINYUSB_EVENT_DETACHED) {
        ESP_LOGI("candis_usb", "USB detached");
    }
}

// ESP32-S31 exposes USB-OTG on the onboard Type-C connector. Request ROM
// download boot before resetting, then defer the restart so the current CDC
// control transfer can complete and esptool can reopen the port.
void RequestDownloadRestart() {
    CancelEarlyLogReplay(false);
    if (gApplicationRestartTimer != nullptr) {
        (void)esp_timer_stop(gApplicationRestartTimer);
    }
    LP_SYS.sys_ctrl.force_download_boot = 1;
    if (gDownloadRestartTimer == nullptr || esp_timer_start_once(gDownloadRestartTimer, 50'000U) != ESP_OK) {
        esp_restart();
    }
}

void OnUsbLineStateChanged(int interface_number, cdcacm_event_t* event) {
    if (interface_number != TINYUSB_CDC_ACM_0 || event == nullptr || event->type != CDC_EVENT_LINE_STATE_CHANGED) {
        return;
    }

    const auto& state = event->line_state_changed_data;
    const UsbResetRequest request =
        gDownloadResetDetector.Observe(state.dtr, state.rts, static_cast<uint64_t>(esp_timer_get_time()));
    if (request == UsbResetRequest::kNone) {
        // Nothing is being asked of us; the replay decision below still applies.
    } else if (ResetRequestsIgnored()) {
        // The host re-enumerating a device that just came back drives the lines through the
        // reset signature. That is not a request, and acting on it would restart the board
        // on every wake.
        ESP_LOGW("candis_usb", "reset signature ignored during the restart guard window");
        return;
    }
    if (request == UsbResetRequest::kApplication) {
        CancelEarlyLogReplay(false);
        if (gApplicationRestartTimer == nullptr || esp_timer_start_once(gApplicationRestartTimer, 50'000U) != ESP_OK) {
            esp_restart();
        }
        return;
    }
    if (request == UsbResetRequest::kDownload) {
        RequestDownloadRestart();
        return;
    }
    if (state.dtr && !state.rts) {
        ScheduleEarlyLogReplay();
    } else {
        // Only a terminal with DTR alone asserted should receive text. A close,
        // a reset preamble or the local-control client cancels a pending replay.
        CancelEarlyLogReplay(true);
    }
}

void OnUsbLineCodingChanged(int interface_number, cdcacm_event_t* event) {
    if (interface_number != TINYUSB_CDC_ACM_0 || event == nullptr || event->type != CDC_EVENT_LINE_CODING_CHANGED ||
        event->line_coding_changed_data.p_line_coding == nullptr ||
        event->line_coding_changed_data.p_line_coding->bit_rate != kDownloadTouchBaud) {
        return;
    }
    RequestDownloadRestart();
}

esp_err_t InitializeUsbIdentity() {
    uint8_t base_mac[6] = {};
    const esp_err_t error = esp_efuse_mac_get_default(base_mac);
    if (error != ESP_OK) {
        return error;
    }
    const int length = std::snprintf(gUsbSerialNumber, sizeof(gUsbSerialNumber), "%02X%02X%02X%02X%02X%02X",
                                     base_mac[0], base_mac[1], base_mac[2], base_mac[3], base_mac[4], base_mac[5]);
    return length == (sizeof(gUsbSerialNumber) - 1U) ? ESP_OK : ESP_FAIL;
}

esp_err_t CreateTimer(const char* name, esp_timer_cb_t callback, esp_timer_handle_t& timer) {
    const esp_timer_create_args_t config = {
        .callback = callback,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = name,
        .skip_unhandled_events = true,
    };
    return esp_timer_create(&config, &timer);
}

void DeleteTimer(esp_timer_handle_t& timer) {
    if (timer != nullptr) {
        (void)esp_timer_delete(timer);
        timer = nullptr;
    }
}

esp_err_t RedirectStdStreams(const char* path) {
    const bool in = std::freopen(path, "r", stdin) != nullptr;
    const bool out = std::freopen(path, "w", stdout) != nullptr;
    const bool err = std::freopen(path, "w", stderr) != nullptr;
    return in && out && err ? ESP_OK : ESP_FAIL;
}

void NotifyLocalRx(int interface_number, cdcacm_event_t* event) {
    auto* control = gLocalControl.load(std::memory_order_acquire);
    if (control != nullptr && interface_number == TINYUSB_CDC_ACM_0 && event != nullptr &&
        event->type == CDC_EVENT_RX) {
        control->NotifyResponseReady();
    }
}

esp_err_t AttachConsole() {
    if (gDriverTeardownError != ESP_OK) {
        // The component may have already deleted its USB task before uninstall returned an error.
        return gDriverTeardownError;
    }
    if (!gUsbDriverInstalled) {
        tinyusb_config_t config = TINYUSB_DEFAULT_CONFIG();
        config.descriptor.string = gUsbStringDescriptors;
        config.descriptor.string_count = sizeof(gUsbStringDescriptors) / sizeof(gUsbStringDescriptors[0]);
        config.task.xCoreID = task_policy::kSystemCore;
        config.event_cb = OnUsbDeviceEvent;
        ESP_RETURN_ON_ERROR(tinyusb_driver_install(&config), "candis_usb", "install driver");
        gUsbDriverInstalled = true;
    }
    if (!tinyusb_cdcacm_initialized(TINYUSB_CDC_ACM_0)) {
        const tinyusb_config_cdcacm_t cdc = {
            .cdc_port = TINYUSB_CDC_ACM_0,
            .callback_rx = NotifyLocalRx,
            .callback_rx_wanted_char = nullptr,
            .callback_line_state_changed = OnUsbLineStateChanged,
            .callback_line_coding_changed = OnUsbLineCodingChanged,
        };
        ESP_RETURN_ON_ERROR(tinyusb_cdcacm_init(&cdc), "candis_usb", "initialize CDC");
    }
    if (!gVfsRegistered) {
        ESP_RETURN_ON_ERROR(esp_vfs_tusb_cdc_register(TINYUSB_CDC_ACM_0, nullptr), "candis_usb", "register CDC VFS");
        gVfsRegistered = true;
    }
    if (!gConsoleAttached) {
        ESP_RETURN_ON_ERROR(RedirectStdStreams(VFS_TUSB_PATH_DEFAULT), "candis_usb", "redirect standard streams");
        gConsoleAttached = true;
    }
    return ESP_OK;
}

}  // namespace

bool BeginUsbCdcEarlyLogCapture() { return StartEarlyLogCapture(); }

esp_err_t InitializeUsbCdcConsole() {
    (void)BeginUsbCdcEarlyLogCapture();
    esp_err_t error = InitializeUsbIdentity();
    if (error != ESP_OK) {
        return error;
    }

    error = CreateTimer("candis_restart", RestartApplication, gApplicationRestartTimer);
    if (error == ESP_OK) {
        error = CreateTimer("candis_download", RestartInDownloadMode, gDownloadRestartTimer);
    }
    if (error == ESP_OK) {
        error = CreateTimer("candis_log", ReplayEarlyLog, gEarlyLogReplayTimer);
    }
    if (error == ESP_OK) {
        error = CreateTimer("candis_log_gc", ExpireEarlyLog, gEarlyLogExpiryTimer);
    }

    if (error == ESP_OK) {
        error = AttachConsole();
    }
    if (error != ESP_OK) {
        if (gVfsRegistered) {
            (void)RedirectStdStreams("/dev/null");
            (void)esp_vfs_tusb_cdc_unregister(nullptr);
            gVfsRegistered = false;
        }
        if (tinyusb_cdcacm_initialized(TINYUSB_CDC_ACM_0)) {
            (void)tinyusb_cdcacm_deinit(TINYUSB_CDC_ACM_0);
        }
        if (gUsbDriverInstalled) {
            gDriverTeardownError = tinyusb_driver_uninstall();
            gUsbDriverInstalled = false;
        }
        StopEarlyLogCapture();
        DeleteTimer(gApplicationRestartTimer);
        DeleteTimer(gDownloadRestartTimer);
        DeleteTimer(gEarlyLogReplayTimer);
        DeleteTimer(gEarlyLogExpiryTimer);
        return error;
    }
    ArmEarlyLogExpiry();
    return ESP_OK;
}

esp_err_t SuspendUsbCdcForSleep() {
    if (gDriverTeardownError != ESP_OK || !gUsbDriverInstalled) {
        return gDriverTeardownError;
    }
    StopEarlyLogCapture();
    if (gVfsRegistered) {
        gConsoleAttached = false;
        // Parking the streams keeps the console from writing into a torn-down CDC stack.
        // A failure here must not abort the suspend, though: it used to leave the port
        // half-torn-down and cost every log line of the following wake, which is exactly
        // the window a sleep defect has to be diagnosed from.
        const esp_err_t parked = RedirectStdStreams("/dev/null");
        if (parked != ESP_OK) {
            ESP_LOGW("candis_usb", "console streams not parked before sleep: %s", esp_err_to_name(parked));
        }
        const esp_err_t unregistered = esp_vfs_tusb_cdc_unregister(nullptr);
        if (unregistered != ESP_OK) {
            ESP_LOGW("candis_usb", "CDC VFS unregister before sleep: %s", esp_err_to_name(unregistered));
        }
        gVfsRegistered = false;
    }
    // Keep the CDC function and its RX callback. Only the device task and PHY restart.
    gDriverTeardownError = tinyusb_driver_uninstall();
    if (gDriverTeardownError == ESP_OK) {
        gUsbDriverInstalled = false;
        gDownloadResetDetector = UsbDownloadResetDetector{};
    }
    return gDriverTeardownError;
}

esp_err_t ReinitializeUsbCdcAfterSleep(transports::TinyUsbCdcLocalControl& local_control) {
    gLocalControl.store(&local_control, std::memory_order_release);
    if (!gUsbDriverInstalled) {
        gIgnoreResetsUntilUs.store(esp_timer_get_time() + kRestartGuardUs, std::memory_order_release);
    }
    return AttachConsole();
}

}  // namespace micropixel::platform::candis
