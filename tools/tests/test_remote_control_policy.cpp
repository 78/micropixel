#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "host/controller/remote/firmware_release_notes.hpp"
#include "host/controller/remote/firmware_update_policy.hpp"
#include "host/controller/remote/remote_control_defaults.hpp"
#include "host/controller/remote/remote_pairing_policy.hpp"
#include "host/controller/remote/remote_reconnect_policy.hpp"
#include "host/controller/remote/runtime_snapshot_policy.hpp"

namespace {

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

std::vector<uint8_t> MakeFirmwareImage(std::string_view description) {
    const auto segment_size = static_cast<uint32_t>(256U + description.size());
    std::vector<uint8_t> image(32U + segment_size);
    for (size_t byte = 0U; byte < sizeof(segment_size); ++byte) {
        image[28U + byte] = static_cast<uint8_t>(segment_size >> (8U * byte));
    }
    constexpr std::array<uint8_t, 4> kAppMagic{0x32U, 0x54U, 0xcdU, 0xabU};
    std::copy(kAppMagic.begin(), kAppMagic.end(), image.begin() + 32U);
    std::copy(description.begin(), description.end(), image.begin() + 288U);
    return image;
}

void TestS31FirmwareTargets() {
    using micropixel::firmware::remote_control::MatchesS31FirmwareTarget;
    using std::literals::string_view_literals::operator""sv;
    const auto candis = MakeFirmwareImage("MPXBOARD\0candis\0"sv);
    const auto mosaico = MakeFirmwareImage("MPXBOARD\0esp-mosaico\0"sv);
    Check(MatchesS31FirmwareTarget(candis, "candis"), "the Candis descriptor must match Candis");
    Check(MatchesS31FirmwareTarget(mosaico, "esp-mosaico"), "the Mosaico descriptor must match Mosaico");
    Check(!MatchesS31FirmwareTarget(candis, "esp-mosaico"), "a Candis image must be rejected on Mosaico");
    Check(!MatchesS31FirmwareTarget(mosaico, "candis"), "a Mosaico image must be rejected on Candis");
    Check(!MatchesS31FirmwareTarget(MakeFirmwareImage("MPXBOARD\0candis"sv), "candis"),
          "a descriptor must terminate within the first segment");
    Check(!MatchesS31FirmwareTarget(std::span(candis).first(candis.size() - 1U), "candis"),
          "a first segment that extends past the image is invalid");
    Check(!MatchesS31FirmwareTarget(MakeFirmwareImage("MPXBOARD\0candis-extra\0"sv), "candis"),
          "a target prefix does not identify the board");

    const auto legacy_candis = MakeFirmwareImage("\0candis\0MicroPixel Candis\0"sv);
    const auto legacy_mosaico = MakeFirmwareImage("\0esp-mosaico\0MicroPixel ESP-Mosaico\0"sv);
    Check(MatchesS31FirmwareTarget(legacy_candis, "candis"), "a legacy Candis image still works");
    Check(MatchesS31FirmwareTarget(legacy_mosaico, "esp-mosaico"), "a legacy Mosaico image still works");
    Check(!MatchesS31FirmwareTarget(legacy_mosaico, "candis"), "a legacy Mosaico image is unsafe on Candis");
    Check(!MatchesS31FirmwareTarget(legacy_candis, "esp-mosaico"), "a legacy Candis image is unsafe on Mosaico");
    Check(!MatchesS31FirmwareTarget(MakeFirmwareImage("\0candis\0"sv), "candis"),
          "a legacy image must also identify its USB product");
    Check(!MatchesS31FirmwareTarget(
              MakeFirmwareImage("\0candis\0MicroPixel Candis\0esp-mosaico\0MicroPixel ESP-Mosaico\0"sv), "candis"),
          "an ambiguous legacy image is unsafe on either board");
}

void TestFirmwareOperationGate() {
    micropixel::firmware::remote_control::FirmwareOperationGate gate;
    for (const bool ota_first : {true, false}) {
        auto first = gate.TryReserve();
        Check(first.owns_lock(), "the first firmware or shutdown operation must reserve the gate");
        std::thread competing([&] {
            Check(!gate.TryReserve(), ota_first ? "active OTA must defer shutdown" : "active shutdown must defer OTA");
        });
        competing.join();
        first.unlock();
        std::thread retry(
            [&] { Check(gate.TryReserve().owns_lock(), "a released reservation can be acquired again"); });
        retry.join();
    }
}

void TestRemoteControlDefaults() {
    using micropixel::firmware::remote_control::EnabledByDefault;

    Check(!EnabledByDefault(""), "Remote Control should default to disabled without a service host");
    Check(EnabledByDefault("control.local"), "Remote Control should default to enabled for a DNS host");
    Check(EnabledByDefault("192.0.2.1"), "Remote Control should default to enabled for an IP host");
}

using micropixel::firmware::remote_control::ReconnectBackoff;
using micropixel::firmware::remote_control::ShouldResetIdentityForControlStatus;

void TestRemoteControlReconnectPolicy() {
    assert(ShouldResetIdentityForControlStatus(401));
    assert(!ShouldResetIdentityForControlStatus(400));
    assert(!ShouldResetIdentityForControlStatus(403));
    assert(!ShouldResetIdentityForControlStatus(500));

    ReconnectBackoff backoff;
    constexpr uint32_t kCaps[] = {10000U, 20000U, 40000U, 80000U, 160000U, 300000U, 300000U};
    for (const uint32_t cap : kCaps) {
        const uint32_t minimum = cap / 2U;
        assert(backoff.NextDelayMs(0U) == minimum);
    }

    backoff.Reset();
    assert(backoff.NextDelayMs(UINT32_MAX) >= 5000U);
    assert(backoff.NextDelayMs(0U) == 10000U);
}

void TestPairingConsumedPolicy() {
    using micropixel::firmware::remote_control::MatchesPairingConsumed;
    constexpr auto kSession = "11111111-1111-4111-8111-111111111111";
    constexpr auto kPairing = "22222222-2222-4222-8222-222222222222";
    constexpr auto kOther = "33333333-3333-4333-8333-333333333333";
    Check(MatchesPairingConsumed(1, kSession, kPairing, kSession, kPairing), "current pairing is consumed");
    Check(!MatchesPairingConsumed(1, kSession, kPairing, kSession, kOther), "late event preserves new pairing");
    Check(!MatchesPairingConsumed(1, kOther, kPairing, kSession, kPairing), "stale session is ignored");
    Check(!MatchesPairingConsumed(2, kSession, kPairing, kSession, kPairing), "wrong protocol is ignored");
    Check(!MatchesPairingConsumed(1.5, kSession, kPairing, kSession, kPairing), "fractional version is ignored");
    Check(!MatchesPairingConsumed(1, "", kPairing, "", kPairing), "no active session cannot consume");
    Check(!MatchesPairingConsumed(1, kSession, "", kSession, ""), "duplicate after clearing is ignored");
    Check(!MatchesPairingConsumed(1, "", "", kSession, kPairing), "missing IDs cannot consume");
}

void TestRuntimeSnapshotPolicy() {
    using micropixel::firmware::remote_control::RuntimeSnapshotPolicy;
    RuntimeSnapshotPolicy policy;
    constexpr int64_t kSecond = 1000000;
    constexpr int64_t kConnected = 7 * kSecond;
    Check(policy.ShouldPublish(kConnected, 0U), "new connection needs an initial snapshot");
    policy.RecordPublished(kConnected, 0U);
    Check(!policy.ShouldPublish(kConnected, 0U), "initial snapshot must not be sent twice");
    for (int64_t elapsed = 20 * kSecond; elapsed < 300 * kSecond; elapsed += 20 * kSecond) {
        Check(!policy.ShouldPublish(kConnected + elapsed, 0U), "heartbeat must not upload unchanged status");
    }
    Check(!policy.ShouldPublish(kConnected + 300 * kSecond - 1, 0U), "five-minute boundary is not early");
    Check(policy.ShouldPublish(kConnected + 300 * kSecond, 0U), "idle status refreshes after five minutes");
    Check(policy.ShouldPublish(kConnected + 320 * kSecond, 0U), "failed publication remains due");

    // A console read (or reconnect) bypasses the interval and starts a new one.
    Check(policy.ShouldPublish(kConnected + kSecond, 0U, true), "explicit reads and reconnects refresh immediately");
    policy.RecordPublished(kConnected + kSecond, 0U);
    Check(!policy.ShouldPublish(kConnected + 300 * kSecond, 0U), "explicit refresh postpones periodic duplicate");
    Check(policy.ShouldPublish(kConnected + 301 * kSecond, 0U), "periodic refresh follows last accepted snapshot");

    Check(policy.ShouldPublish(kConnected + 2 * kSecond, 1U), "lifecycle change refreshes immediately");
    policy.RecordPublished(kConnected + 2 * kSecond, 1U);
    Check(!policy.ShouldPublish(kConnected + 3 * kSecond, 1U), "published lifecycle change is not repeated");
    Check(policy.ShouldPublish(kConnected + 3 * kSecond, 2U), "change during publication is not lost");
}

}  // namespace

void TestFirmwareReleaseNotes() {
    using micropixel::firmware::remote_control::FirmwareReleaseNotesBuilder;
    std::array<char, 16> text{};
    FirmwareReleaseNotesBuilder notes(text);
    notes.Append("");
    notes.Append("Fix one");
    notes.Append("Fix two");
    assert(std::string(text.data()) == "Fix one\nFix two");
    notes.Append("extra");
    assert(std::string(text.data()) == "Fix one\nFix ...");
    notes.Append("ignored");
    assert(std::string(text.data()) == "Fix one\nFix ...");
    FirmwareReleaseNotesBuilder utf8(text);
    utf8.Append("修复显示错误与问题");
    assert(std::string(text.data()) == "修复显示...");
    FirmwareReleaseNotesBuilder reset(text);
    assert(text[0] == '\0');
    reset.Append("012345678901234");
    assert(std::string(text.data()) == "012345678901234");
    std::array<char, 1> tiny{'x'};
    FirmwareReleaseNotesBuilder small(tiny);
    small.Append("修复");
    assert(tiny[0] == '\0');
    FirmwareReleaseNotesBuilder empty({});
    empty.Append("ignored");
}

int main() {
    TestFirmwareOperationGate();
    TestS31FirmwareTargets();
    TestFirmwareReleaseNotes();
    TestRemoteControlDefaults();
    TestRemoteControlReconnectPolicy();
    TestPairingConsumedPolicy();
    TestRuntimeSnapshotPolicy();
    return 0;
}
