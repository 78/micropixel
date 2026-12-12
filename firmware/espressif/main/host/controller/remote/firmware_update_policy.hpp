// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string_view>

namespace micropixel::firmware::remote_control {

// The updater and the power menu run on different tasks. Both must hold the
// reservation until they finish or hand over to the chip's reset/power-off.
class FirmwareOperationGate final {
   public:
    [[nodiscard]] std::unique_lock<std::mutex> TryReserve() { return std::unique_lock(mutex_, std::try_to_lock); }

   private:
    std::mutex mutex_;
};

// Matches the MPXBOARD descriptor used by the S31 USB flashing tool. On old
// images, require both the board target and its USB product in the first segment.
[[nodiscard]] inline bool MatchesS31FirmwareTarget(std::span<const uint8_t> image, std::string_view target) {
    using std::literals::string_view_literals::operator""sv;
    constexpr size_t kSegmentSizeOffset = 28U;
    constexpr size_t kSegmentDataOffset = 32U;
    constexpr size_t kAppDescriptionSize = 256U;
    constexpr std::string_view kBoardMarker("MPXBOARD\0", 9U);
    if (target.empty() || image.size() < kSegmentDataOffset + kAppDescriptionSize) {
        return false;
    }
    const uint8_t* size = image.data() + kSegmentSizeOffset;
    const uint32_t segment_size = static_cast<uint32_t>(size[0]) | (static_cast<uint32_t>(size[1]) << 8U) |
                                  (static_cast<uint32_t>(size[2]) << 16U) | (static_cast<uint32_t>(size[3]) << 24U);
    if (segment_size < kAppDescriptionSize || segment_size > image.size() - kSegmentDataOffset) {
        return false;
    }
    const std::string_view segment(reinterpret_cast<const char*>(image.data() + kSegmentDataOffset), segment_size);
    if (!segment.starts_with("\x32\x54\xCD\xAB"sv)) {
        return false;
    }
    auto descriptor = segment.substr(kAppDescriptionSize);
    if (descriptor.starts_with(kBoardMarker)) {
        descriptor.remove_prefix(kBoardMarker.size());
        const size_t end = descriptor.find('\0');
        return end != std::string_view::npos && descriptor.substr(0, end) == target;
    }
    const bool candis = segment.contains("\0candis\0"sv) && segment.contains("MicroPixel Candis\0"sv);
    const bool mosaico = segment.contains("\0esp-mosaico\0"sv) && segment.contains("MicroPixel ESP-Mosaico\0"sv);
    return candis != mosaico && target == (candis ? "candis" : "esp-mosaico");
}

}  // namespace micropixel::firmware::remote_control
