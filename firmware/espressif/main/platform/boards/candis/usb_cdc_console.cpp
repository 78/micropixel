// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/usb_cdc_console.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_vfs.h"
#include "freertos/FreeRTOS.h"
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
// esptool and the IDF tools request this line coding to reach the ROM of a chip
// whose download port is its USB OTG controller.
constexpr uint32_t kDownloadTouchBaud = 1200U;

// Owned by the serialized board power transitions.
bool gUsbDriverInstalled{};
bool gVfsRegistered{};
bool gSleepSinkRegistered{};
constexpr char kSleepSinkPath[] = "/dev/cdc-sleep";
bool gSleepSuspensionPending{};
bool gConsoleAttached{};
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

void RestartApplication(void*) { esp_restart(); }

void RestartInDownloadMode(void*) { esp_restart(); }

// ESP32-S31 exposes USB-OTG on the onboard Type-C connector. Request ROM
// download boot before resetting, then defer the restart so the current CDC
// control transfer can complete and esptool can reopen the port.
void RequestDownloadRestart() {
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
        return;
    }
    if (ResetRequestsIgnored()) {
        // The host re-enumerating a device that just came back drives the lines through the
        // reset signature. That is not a request, and acting on it would restart the board
        // on every wake.
        ESP_LOGW("candis_usb", "reset signature ignored during the restart guard window");
        return;
    }
    if (request == UsbResetRequest::kApplication) {
        if (gApplicationRestartTimer == nullptr || esp_timer_start_once(gApplicationRestartTimer, 50'000U) != ESP_OK) {
            esp_restart();
        }
        return;
    }
    if (request == UsbResetRequest::kDownload) {
        RequestDownloadRestart();
        return;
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
    // This descriptor uses MAC-48 even on chips with an IEEE 802.15.4 EUI-64.
    const esp_err_t error = esp_read_mac(base_mac, ESP_MAC_EFUSE_FACTORY);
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

// This IDF nullfs uses OR to set its per-fd flags, including on close with
// flags=0. Reopening /dev/null for all three streams exhausts its local slots.
// This sink needs no per-open state. VFS owns and releases the global fds.
esp_err_t RegisterSleepSink() {
    if (gSleepSinkRegistered) {
        return ESP_OK;
    }
    esp_vfs_t ops{};
    ops.flags = ESP_VFS_FLAG_CONTEXT_PTR;
    ops.write_p = [](void*, int, const void*, size_t size) -> ssize_t { return static_cast<ssize_t>(size); };
    ops.read_p = [](void*, int, void*, size_t) -> ssize_t { return 0; };
    ops.open_p = [](void*, const char*, int, int) { return 0; };
    ops.close_p = [](void*, int) { return 0; };
    ESP_RETURN_ON_ERROR(esp_vfs_register(kSleepSinkPath, &ops, nullptr), "candis_usb", "register sleep console sink");
    gSleepSinkRegistered = true;
    return ESP_OK;
}

esp_err_t RedirectStdStreams(const char* path) {
    const struct {
        const char* name;
        const char* mode;
        FILE* stream;
    } streams[] = {{"stdin", "r", stdin}, {"stdout", "w", stdout}, {"stderr", "w", stderr}};
    esp_err_t status = ESP_OK;
    for (const auto& stream : streams) {
        errno = 0;
        if (std::freopen(path, stream.mode, stream.stream) == nullptr) {
            // errno tells the cases apart: a closed stream, a path that is not there, or a
            // filesystem out of descriptors.
            ESP_LOGW("candis_usb", "%s could not be redirected to %s: errno %d", stream.name, path, errno);
            status = ESP_FAIL;
        }
    }
    return status;
}

void NotifyLocalRx(int interface_number, cdcacm_event_t* event) {
    auto* control = gLocalControl.load(std::memory_order_acquire);
    if (control != nullptr && interface_number == TINYUSB_CDC_ACM_0 && event != nullptr &&
        event->type == CDC_EVENT_RX) {
        control->NotifyResponseReady();
    }
}

// Each part is brought up only when it is down, so that a start after a partial unload
// completes what that unload left, instead of failing on what is still there.
esp_err_t AttachConsole() {
    if (!gUsbDriverInstalled) {
        tinyusb_config_t config = TINYUSB_DEFAULT_CONFIG();
        config.descriptor.string = gUsbStringDescriptors;
        config.descriptor.string_count = sizeof(gUsbStringDescriptors) / sizeof(gUsbStringDescriptors[0]);
        config.task.xCoreID = task_policy::kSystemCore;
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

esp_err_t InitializeUsbCdcConsole() {
    ESP_RETURN_ON_ERROR(RegisterSleepSink(), "candis_usb", "initialize sleep console");
    esp_err_t error = InitializeUsbIdentity();
    if (error != ESP_OK) {
        return error;
    }

    error = CreateTimer("candis_restart", RestartApplication, gApplicationRestartTimer);
    if (error == ESP_OK) {
        error = CreateTimer("candis_download", RestartInDownloadMode, gDownloadRestartTimer);
    }

    if (error == ESP_OK) {
        error = AttachConsole();
    }
    if (error != ESP_OK) {
        if (gVfsRegistered) {
            (void)RedirectStdStreams(kSleepSinkPath);
            (void)esp_vfs_tusb_cdc_unregister(nullptr);
            gVfsRegistered = false;
        }
        if (tinyusb_cdcacm_initialized(TINYUSB_CDC_ACM_0)) {
            (void)tinyusb_cdcacm_deinit(TINYUSB_CDC_ACM_0);
        }
        if (gUsbDriverInstalled) {
            (void)tinyusb_driver_uninstall();
            gUsbDriverInstalled = false;
        }
        DeleteTimer(gApplicationRestartTimer);
        DeleteTimer(gDownloadRestartTimer);
        return error;
    }
    return ESP_OK;
}

esp_err_t SuspendUsbCdcForSleep(transports::TinyUsbCdcLocalControl& local_control) {
    gSleepSuspensionPending = true;
    local_control.SuspendInterface();
    if (gVfsRegistered) {
        // select() in the live network worker walks the VFS registry, including
        // drivers unrelated to its descriptors. Keep the CDC registration stable;
        // only park the streams and suspend the hardware underneath it.
        gConsoleAttached = false;
        ESP_RETURN_ON_ERROR(RedirectStdStreams(kSleepSinkPath), "candis_usb", "park CDC streams before sleep");
    }
    if (gUsbDriverInstalled) {
        const esp_err_t uninstalled = tinyusb_driver_uninstall();
        // The component stops its task before it tears down the stack and PHY.
        // Restore the driver on the recovery path even after a partial uninstall.
        gUsbDriverInstalled = false;
        ESP_RETURN_ON_ERROR(uninstalled, "candis_usb", "suspend USB driver");
        gDownloadResetDetector = UsbDownloadResetDetector{};
    }
    return ESP_OK;
}

esp_err_t ReinitializeUsbCdcAfterSleep(transports::TinyUsbCdcLocalControl& local_control) {
    if (!gSleepSuspensionPending) {
        return ESP_OK;
    }
    gLocalControl.store(&local_control, std::memory_order_release);
    if (!gUsbDriverInstalled) {
        gIgnoreResetsUntilUs.store(esp_timer_get_time() + kRestartGuardUs, std::memory_order_release);
    }
    const esp_err_t status = AttachConsole();
    if (status == ESP_OK) {
        local_control.ResumeInterface();
        gSleepSuspensionPending = false;
    }
    return status;
}

}  // namespace micropixel::platform::candis
