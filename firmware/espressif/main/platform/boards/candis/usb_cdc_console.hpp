// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "esp_err.h"

namespace micropixel::platform::transports {
class TinyUsbCdcLocalControl;
}

namespace micropixel::platform::candis {

// Initializes the application-mode CDC endpoint on Candis' onboard USB-C
// connector (USB OTG) and redirects standard Host logs to it.
[[nodiscard]] esp_err_t InitializeUsbCdcConsole();

// Takes the USB device down before a light sleep. The PHY is powered down by the sleep
// itself, and the TinyUSB task keeps polling it until it does: detaching first keeps the
// stack out of that window and makes the host see a clean removal. Paired with
// ReinitializeUsbCdcAfterSleep() after the wake.
[[nodiscard]] esp_err_t SuspendUsbCdcForSleep(transports::TinyUsbCdcLocalControl& local_control);

// Restarts the USB device after a light sleep. The PHY loses its state with the sleep:
// nothing is enumerated until the driver is installed again, and the standard streams are
// reattached to the persistent CDC VFS. The CDC function itself is kept across the sleep so that the
// callbacks other components registered on it (the Host's local-control RX) survive.
[[nodiscard]] esp_err_t ReinitializeUsbCdcAfterSleep(transports::TinyUsbCdcLocalControl& local_control);

}  // namespace micropixel::platform::candis
