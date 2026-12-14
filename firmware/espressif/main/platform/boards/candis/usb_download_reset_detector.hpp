// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

namespace micropixel::platform::candis {

enum class UsbResetRequest : uint8_t {
    kNone,
    kApplication,
    kDownload,
};

// Recognizes esptool's boot-entry control-line signature without treating an
// ordinary terminal open/close as a reset request. The RTS-only pulse emitted
// by idf_monitor is reported as an application reset, while esptool's DTR/RTS
// swap is reported as a download reset. Both the atomic Unix transition and
// the intermediate (DTR, RTS) = (1, 1) emitted by sequential Windows
// control-line updates are accepted.
//
// A host that only opens and closes the port also passes through the half-armed
// states for a few microseconds: the driver raises both lines on open and drops them
// on close. Those are not requests. The completing transition is therefore only
// accepted once the half-armed state has been held for a dwell time that a caller
// driving the lines on purpose reaches, while an open or close passes through it in
// microseconds.
class UsbDownloadResetDetector final {
   public:
    [[nodiscard]] UsbResetRequest Observe(bool dtr, bool rts, uint64_t now_us) {
        if (!dtr && rts) {
            armed_ = true;
            armed_at_us_ = now_us;
            return UsbResetRequest::kNone;
        }

        if (!armed_) {
            return UsbResetRequest::kNone;
        }

        if (now_us < armed_at_us_ || (now_us - armed_at_us_) > kSignatureWindowUs) {
            armed_ = false;
            return UsbResetRequest::kNone;
        }

        // The dwell runs from the moment the arm was asserted, so the (DTR, RTS) = (1, 1)
        // step that sequential host APIs emit in the middle of the sequence is included.
        if (now_us < armed_at_us_ || (now_us - armed_at_us_) < kMinimumDwellUs) {
            // An open or close passing through the arm, not a request.
            armed_ = false;
            return UsbResetRequest::kNone;
        }

        if (dtr && !rts) {
            armed_ = false;
            return UsbResetRequest::kDownload;
        }

        if (!dtr && !rts) {
            armed_ = false;
            return UsbResetRequest::kApplication;
        }

        // Sequential host APIs briefly assert both lines while swapping them.
        // Any other state cancels the signature so it cannot remain stale.
        if (!(dtr && rts)) {
            armed_ = false;
        }
        return UsbResetRequest::kNone;
    }

   private:
    static constexpr uint64_t kSignatureWindowUs = 500'000U;
    // esptool and idf_monitor hold the half-armed state for tens of milliseconds; a
    // driver that opens or closes the port passes through it in microseconds.
    static constexpr uint64_t kMinimumDwellUs = 40'000U;

    bool armed_{false};
    uint64_t armed_at_us_{0U};
};

}  // namespace micropixel::platform::candis
