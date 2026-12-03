// The Candis USB download-reset detector: a host that only opens and closes the port
// must never reset the board, while esptool's download handshake and idf_monitor's
// reset pulse still do.
#include <cstdio>
#include <cstdlib>

#include "platform/boards/candis/usb_download_reset_detector.hpp"

namespace {

using micropixel::platform::candis::UsbDownloadResetDetector;
using micropixel::platform::candis::UsbResetRequest;

int g_failures = 0;

// A host keeps the port open between transitions; the detector sees every change.
void Observe(UsbDownloadResetDetector& detector, bool dtr, bool rts, uint64_t at_us, UsbResetRequest expected,
             const char* what) {
    const UsbResetRequest actual = detector.Observe(dtr, rts, at_us);
    if (actual != expected) {
        ++g_failures;
        std::printf("  FAIL: %s (expected %d, got %d)\n", what, static_cast<int>(expected), static_cast<int>(actual));
    }
}

// What a plain pyserial open/close does on Linux: the driver raises both lines on open
// and drops them on close, passing through the half-armed states within microseconds.
void PlainOpenCloseNeverResets() {
    UsbDownloadResetDetector detector;
    Observe(detector, true, true, 1'000'000U, UsbResetRequest::kNone, "open: both lines driven");
    Observe(detector, false, true, 1'000'050U, UsbResetRequest::kNone, "open: transient RTS-only");
    Observe(detector, true, true, 1'000'080U, UsbResetRequest::kNone, "open: settled");
    // Close: HUPCL drops the lines; the armed state is only microseconds old.
    Observe(detector, false, true, 2'000'000U, UsbResetRequest::kNone, "close: transient RTS-only");
    Observe(detector, false, false, 2'000'030U, UsbResetRequest::kNone, "close: both released");
}

void DownloadSignatureStillWorks() {
    UsbDownloadResetDetector detector;
    // tools/firmware.py: dtr=False, rts=True, sleep 100 ms, dtr=True, rts=False.
    Observe(detector, true, true, 10'000'000U, UsbResetRequest::kNone, "download: idle");
    Observe(detector, false, true, 10'000'100U, UsbResetRequest::kNone, "download: arm");
    Observe(detector, true, false, 10'100'100U, UsbResetRequest::kDownload, "download: complete");
}

// The exact sequence tools/firmware.py emits, including the (1, 1) step that the
// sequential control-line updates produce between the arm and the swap.
void DownloadSequenceWithIntermediateState() {
    UsbDownloadResetDetector detector;
    Observe(detector, false, false, 11'000'000U, UsbResetRequest::kNone, "sequence: idle");
    Observe(detector, false, true, 11'000'100U, UsbResetRequest::kNone, "sequence: arm");
    Observe(detector, true, true, 11'100'100U, UsbResetRequest::kNone, "sequence: both asserted");
    Observe(detector, true, false, 11'100'150U, UsbResetRequest::kDownload, "sequence: swap");
}

void ApplicationResetStillWorks() {
    UsbDownloadResetDetector detector;
    // The RTS-only pulse idf_monitor uses: arm, hold, then release both lines.
    Observe(detector, false, true, 20'000'000U, UsbResetRequest::kNone, "reset: arm");
    Observe(detector, false, false, 20'100'000U, UsbResetRequest::kApplication, "reset: complete");
}

void StaleArmedStateExpires() {
    UsbDownloadResetDetector detector;
    Observe(detector, false, true, 30'000'000U, UsbResetRequest::kNone, "stale: arm");
    // Past the 500 ms signature window the arm is forgotten, whatever follows.
    Observe(detector, true, false, 30'900'000U, UsbResetRequest::kNone, "stale: window expired");
    Observe(detector, false, false, 30'900'100U, UsbResetRequest::kNone, "stale: nothing to complete");
}

void ArmedStateMustBeHeldNotFlickered() {
    UsbDownloadResetDetector detector;
    // 39 ms is below the dwell: a host that is only toggling lines is not resetting.
    Observe(detector, false, true, 40'000'000U, UsbResetRequest::kNone, "flicker: arm");
    Observe(detector, true, false, 40'039'000U, UsbResetRequest::kNone, "flicker: too short");
    // The next genuine request still works.
    Observe(detector, false, true, 41'000'000U, UsbResetRequest::kNone, "flicker: arm again");
    Observe(detector, true, false, 41'100'000U, UsbResetRequest::kDownload, "flicker: held long enough");
}

}  // namespace

int main() {
    PlainOpenCloseNeverResets();
    DownloadSignatureStillWorks();
    DownloadSequenceWithIntermediateState();
    ApplicationResetStillWorks();
    StaleArmedStateExpires();
    ArmedStateMustBeHeldNotFlickered();
    if (g_failures == 0) {
        std::printf("USB download-reset detector tests passed\n");
    }
    return g_failures == 0 ? 0 : 1;
}
