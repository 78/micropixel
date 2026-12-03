// SPDX-License-Identifier: Apache-2.0
// CST9220 report decoder (HYN212 protocol): contact and release records, a missing
// second record, and the frames that carry no touch at all.
#include <array>
#include <cstdio>

#include "platform/boards/candis/touch_report.hpp"

namespace {

namespace wire = micropixel::platform::candis::touch_report;

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

// Builds a report with one record per finger that is listed in `on`. Records are
// packed from slot 0; a finger is identified by the id in its record, not by the slot.
std::array<uint8_t, wire::kBytes> MakeReport(std::array<bool, 2> on, std::array<bool, 2> contact) {
    std::array<uint8_t, wire::kBytes> report{};
    uint8_t count = 0U;
    for (uint8_t finger = 0U; finger < 2U; ++finger) {
        if (!on[finger]) {
            continue;
        }
        uint8_t* record = &report[count == 0U ? 0U : wire::kSecondRecordOffset];
        record[0] = static_cast<uint8_t>((finger << 4U) | (contact[finger] ? 0x06U : 0x00U));
        // x = 0x123, y = 0x0AB
        record[1] = 0x12U;
        record[2] = 0x0aU;
        record[3] = 0x3bU;
        ++count;
    }
    report[wire::kFingerCountIndex] = count;
    report[wire::kHeaderMarkerIndex] = wire::kAcknowledge;
    return report;
}
}  // namespace

int main() {
    {
        // Single finger on the panel.
        const auto report = MakeReport({{true, false}}, {{true, false}});
        Check(wire::Classify(report.data()) == wire::Kind::kFingers, "one-finger report is a fingers report");
        Check(wire::FingerCount(report.data()) == 1U, "one finger counted");
        const wire::Finger finger = wire::FingerAt(report.data(), 0U);
        Check(finger.id == 0U && finger.state == wire::FingerState::kContact, "finger 0 is in contact");
        Check(finger.x == 0x123U && finger.y == 0x0abU, "coordinates split across bytes 1..3");
    }
    {
        // Two fingers: the second record starts at byte 7, after count and marker.
        const auto report = MakeReport({{true, true}}, {{true, true}});
        Check(wire::Classify(report.data()) == wire::Kind::kFingers, "two-finger report is a fingers report");
        Check(wire::FingerCount(report.data()) == 2U, "two fingers counted");
        const wire::Finger second = wire::FingerAt(report.data(), 1U);
        Check(
            second.id == 1U && second.state == wire::FingerState::kContact && second.x == 0x123U && second.y == 0x0abU,
            "second finger decodes from offset 7");
    }
    {
        // A lift keeps the record and the count but changes the status nibble.
        const auto report = MakeReport({{true, true}}, {{true, false}});
        Check(wire::Classify(report.data()) == wire::Kind::kFingers, "release report is still a fingers report");
        Check(wire::FingerCount(report.data()) == 2U, "release report keeps the finger count");
        Check(wire::FingerAt(report.data(), 0U).state == wire::FingerState::kContact, "first finger still in contact");
        Check(wire::FingerAt(report.data(), 1U).state == wire::FingerState::kLift, "second finger reported as lifted");
        Check(wire::FingerAt(report.data(), 1U).x == 0x123U, "lift record keeps the coordinate");
    }
    {
        // Only the moving finger is listed; the held one has no record at all.
        const auto report = MakeReport({{false, true}}, {{false, true}});
        Check(wire::FingerCount(report.data()) == 1U, "one record when only finger 1 is listed");
        Check(wire::FingerAt(report.data(), 0U).id == 1U, "the listed record belongs to finger 1");
    }
    {
        // Only recognized contact and lift codes change state.
        for (uint8_t status = 0U; status < 16U; ++status) {
            auto report = MakeReport({{true, false}}, {{true, false}});
            report[0] = static_cast<uint8_t>(0x20U | status);
            auto expected = wire::FingerState::kUnknown;
            if (status <= 0x01U) {
                expected = wire::FingerState::kLift;
            } else if (status == 0x06U || status == 0x07U) {
                expected = wire::FingerState::kContact;
            }
            if (wire::FingerAt(report.data(), 0U).state != expected) {
                Check(false, "status nibble classification");
                break;
            }
            if (wire::FingerAt(report.data(), 0U).id != 2U) {
                Check(false, "id comes from the upper nibble");
                break;
            }
        }
    }
    {
        std::array<uint8_t, wire::kBytes> report{};
        Check(wire::Classify(report.data()) == wire::Kind::kIdle, "all-zero header is idle");

        // Recorded with both fingers still held on Candis. The controller reuses
        // the coordinate bytes and sets the count to 0x80 between events.
        report = {0x80U, 0x07U, 0x1bU, 0xd3U, 0x0aU, 0x80U, 0xabU, 0x17U,
                  0x08U, 0x1aU, 0x85U, 0x0eU, 0x00U, 0x00U, 0x00U};
        const auto idle = wire::Classify(report.data());
        Check(idle == wire::Kind::kIdle && !wire::ShouldAcknowledge(idle), "marked zero-count frame is idle");
        report[0] = 0xabU;
        report[5] = 0x01U;
        const auto echo = wire::Classify(report.data());
        Check(echo == wire::Kind::kEcho && !wire::ShouldAcknowledge(echo), "stale records in an ACK echo are ignored");

        report = {0x10U, 0x06U, 0x1bU, 0xd3U, 0x04U, 0x01U, 0xabU, 0x17U,
                  0x08U, 0x1aU, 0x85U, 0x0eU, 0x00U, 0x00U, 0x00U};
        const auto lift = wire::Classify(report.data());
        const auto second = wire::FingerAt(report.data(), 0U);
        Check(lift == wire::Kind::kFingers && wire::ShouldAcknowledge(lift) && second.id == 1U &&
                  second.state == wire::FingerState::kLift,
              "lift of second finger is acknowledged as its own event");

        report.fill(0U);
        report[0] = 0x26U;  // id 2 in contact
        report[1] = 0x12U;
        report[2] = 0x0aU;
        report[3] = 0x3bU;
        report[wire::kFingerCountIndex] = 1U;
        report[wire::kHeaderMarkerIndex] = 0x00U;
        Check(wire::Classify(report.data()) == wire::Kind::kMalformed, "missing header marker is malformed");
        report[wire::kHeaderMarkerIndex] = wire::kAcknowledge;
        report[wire::kFingerCountIndex] = 3U;
        Check(wire::Classify(report.data()) == wire::Kind::kMalformed, "three fingers is malformed");
        report[wire::kFingerCountIndex] = 0x81U;
        Check(wire::Classify(report.data()) == wire::Kind::kFingers && wire::FingerCount(report.data()) == 1U,
              "top bit of the count byte is ignored (1 finger)");
        report[wire::kFingerCountIndex] = 0U;
        Check(wire::Classify(report.data()) == wire::Kind::kIdle, "zero records with a marker is idle");
        report[wire::kFingerCountIndex] = 1U;
        Check(wire::Classify(report.data()) == wire::Kind::kFingers && wire::FingerAt(report.data(), 0U).id == 2U &&
                  wire::FingerAt(report.data(), 0U).x == 0x123U,
              "count byte with the top bit set still decodes one record");
        Check(wire::Classify(nullptr) == wire::Kind::kMalformed, "null report is malformed");
    }
    static_assert(wire::kBytes == 15U && wire::kSecondRecordOffset == 7U && wire::kHeaderMarkerIndex == 6U);

    if (failures == 0) {
        std::printf("touch report tests passed (decode, release records, missing records, classification)\n");
    }
    return failures == 0 ? 0 : 1;
}
