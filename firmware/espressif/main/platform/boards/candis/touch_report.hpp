// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

namespace micropixel::platform::candis {

// Wire format of one CST9220 report (15 bytes read from register page 0xD000 on the
// D101 page). Kept free of ESP-IDF so the decoding can be checked on the host.
//
// Layout: finger 0 record (bytes 0..4), finger count (byte 5), header marker 0xAB
// (byte 6), finger 1 record (bytes 7..11). A record is: id in the upper nibble and
// the finger status in the lower nibble, X[11:4], Y[11:4], X[3:0] in the high nibble
// and Y[3:0] in the low nibble, then a reserved byte.
//
// The controller reports events: a finger that has not changed since the previous
// report has no record. A lift keeps the record and its coordinates but changes the
// status nibble, so "record missing" and "record says lift" are different facts.
namespace touch_report {

inline constexpr size_t kBytes = 15U;
inline constexpr uint8_t kAcknowledge = 0xabU;
inline constexpr uint8_t kFingerCountIndex = 5U;
inline constexpr uint8_t kHeaderMarkerIndex = 6U;
inline constexpr size_t kHeaderBytes = 7U;
inline constexpr uint8_t kMaxFingers = 2U;
inline constexpr size_t kRecordBytes = 5U;
inline constexpr size_t kSecondRecordOffset = 7U;
// Bits [3:1] of the status nibble select a finger that is on the panel.
inline constexpr uint8_t kContactStatusMask = 0x0eU;
inline constexpr uint8_t kContactStatus = 0x06U;

enum class Kind : uint8_t {
    // The controller answered with its own acknowledgement byte: no new report.
    kEcho,
    // There are no new events. A held contact can still be active.
    kIdle,
    // A report whose header marker or finger count is not valid.
    kMalformed,
    kFingers,
};

enum class FingerState : uint8_t { kUnknown, kContact, kLift };

struct Finger final {
    uint8_t id{};
    FingerState state{};
    uint16_t x{};
    uint16_t y{};
};

[[nodiscard]] constexpr Kind Classify(const uint8_t* report) {
    if (report == nullptr) {
        return Kind::kMalformed;
    }
    if (report[0] == kAcknowledge) {
        return Kind::kEcho;
    }
    bool empty = true;
    for (size_t index = 0U; index < kHeaderBytes; ++index) {
        empty = empty && report[index] == 0U;
    }
    if (empty) {
        return Kind::kIdle;
    }
    const uint8_t count = report[kFingerCountIndex] & 0x7fU;
    if (report[kHeaderMarkerIndex] != kAcknowledge || count > kMaxFingers) {
        return Kind::kMalformed;
    }
    return count == 0U ? Kind::kIdle : Kind::kFingers;
}

[[nodiscard]] constexpr bool ShouldAcknowledge(Kind kind) {
    // An echo or an idle buffer can be followed by a new report at any time.
    // Writing another ACK there can overwrite the new report.
    return kind == Kind::kFingers || kind == Kind::kMalformed;
}

[[nodiscard]] constexpr uint8_t FingerCount(const uint8_t* report) {
    return static_cast<uint8_t>(report[kFingerCountIndex] & 0x7fU);
}

// `index` is below FingerCount(); the caller does not pass a higher one.
[[nodiscard]] constexpr Finger FingerAt(const uint8_t* report, uint8_t index) {
    const uint8_t* record = report + (index == 0U ? 0U : kSecondRecordOffset + (index - 1U) * kRecordBytes);
    const uint8_t status = record[0] & kContactStatusMask;
    FingerState state = FingerState::kUnknown;
    if (status == kContactStatus) {
        state = FingerState::kContact;
    } else if (status == 0U) {
        state = FingerState::kLift;
    }
    return {
        .id = static_cast<uint8_t>(record[0] >> 4U),
        .state = state,
        .x = static_cast<uint16_t>((static_cast<uint16_t>(record[1]) << 4U) | (record[3] >> 4U)),
        .y = static_cast<uint16_t>((static_cast<uint16_t>(record[2]) << 4U) | (record[3] & 0x0fU)),
    };
}

}  // namespace touch_report

}  // namespace micropixel::platform::candis
