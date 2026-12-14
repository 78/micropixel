#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "platform/boards/esp-mosaico/usb_cdc_early_log_buffer.hpp"
#include "platform/boards/esp-mosaico/usb_download_reset_detector.hpp"
#include "platform/transports/ascii_line_framer.hpp"
#include "platform/transports/tinyusb_cdc_local_control.hpp"
#include "tinyusb_cdc_acm.h"

namespace {

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

void TestAsciiLineFramer() {
    micropixel::platform::transports::AsciiLineFramer framer;
    char storage[16]{};
    framer.Bind(storage, sizeof(storage));
    uint32_t lines = 0U;
    char latest[16]{};
    const auto receive = [&](const char* line) {
        ++lines;
        std::strncpy(latest, line, sizeof(latest) - 1U);
    };

    const uint8_t first[] = {'M', 'P', 'X'};
    const uint8_t second[] = {'1', ' ', '1', '\r', '\n'};
    framer.Consume(first, sizeof(first), receive);
    framer.Consume(second, sizeof(second), receive);
    Check(lines == 1U && std::strcmp(latest, "MPX1 1") == 0, "fragmented CRLF line must be reconstructed");

    const uint8_t overlong[] = "0123456789abcdef trailing\nOK\n";
    framer.Consume(overlong, sizeof(overlong) - 1U, receive);
    Check(lines == 2U && std::strcmp(latest, "OK") == 0,
          "overlong input must be discarded through newline and then resynchronize");

    const uint8_t invalid[] = {'B', 'A', 'D', 0x01U, 'X', '\n', 'N', 'E', 'X', 'T', '\n'};
    framer.Consume(invalid, sizeof(invalid), receive);
    Check(lines == 3U && std::strcmp(latest, "NEXT") == 0,
          "non-printable input must discard the complete affected line");
}

using micropixel::platform::UsbDownloadResetDetector;
using micropixel::platform::UsbResetRequest;

void OrdinaryTerminalTransitionsDoNotReset() {
    UsbDownloadResetDetector detector;
    Check(detector.Observe(false, false, 0U) == UsbResetRequest::kNone, "idle lines must not reset");
    Check(detector.Observe(true, false, 10U) == UsbResetRequest::kNone, "opening a terminal with DTR must not reset");
    Check(detector.Observe(true, true, 20U) == UsbResetRequest::kNone, "asserting both terminal lines must not reset");
    Check(detector.Observe(false, false, 30U) == UsbResetRequest::kNone, "closing a terminal must not reset");
}

void IdfMonitorRtsPulseRestartsApplication() {
    UsbDownloadResetDetector detector;
    Check(detector.Observe(false, true, 100U) == UsbResetRequest::kNone, "RTS assertion must only arm reset detection");
    Check(detector.Observe(false, false, 100'100U) == UsbResetRequest::kApplication,
          "RTS release must request an application reset");
    Check(detector.Observe(false, false, 100'200U) == UsbResetRequest::kNone, "one RTS pulse must fire only once");
}

void UnixEsptoolSignatureResets() {
    UsbDownloadResetDetector detector;
    Check(detector.Observe(false, true, 100U) == UsbResetRequest::kNone, "RTS assertion must only arm download reset");
    Check(detector.Observe(true, false, 100'100U) == UsbResetRequest::kDownload,
          "atomic esptool line swap must request download reset");
    Check(detector.Observe(true, false, 100'200U) == UsbResetRequest::kNone, "one signature must fire only once");
}

void SequentialEsptoolSignatureResets() {
    UsbDownloadResetDetector detector;
    Check(detector.Observe(false, true, 200U) == UsbResetRequest::kNone, "classic reset must arm on RTS");
    Check(detector.Observe(true, true, 50'200U) == UsbResetRequest::kNone,
          "the sequential both-high transition must remain armed");
    Check(detector.Observe(true, false, 100'200U) == UsbResetRequest::kDownload,
          "classic sequential line swap must request download reset");
}

void StaleOrCancelledSignaturesDoNotReset() {
    UsbDownloadResetDetector detector;
    Check(detector.Observe(false, true, 0U) == UsbResetRequest::kNone, "signature must arm");
    Check(detector.Observe(true, false, 500'001U) == UsbResetRequest::kNone, "an expired signature must not reset");
    Check(detector.Observe(true, false, 500'002U) == UsbResetRequest::kNone,
          "an expired signature must stay cancelled");
}

using micropixel::platform::esp_mosaico::UsbCdcEarlyLogBuffer;

void Require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(1);
    }
}

std::string Contents(const UsbCdcEarlyLogBuffer& buffer) {
    std::string result;
    for (std::span<const char> segment : buffer.Segments()) {
        result.append(segment.data(), segment.size());
    }
    return result;
}

void TestUsbCdcEarlyLogBuffer() {
    std::array<char, 8U> storage{};
    UsbCdcEarlyLogBuffer buffer(storage);
    buffer.Append(std::span<const char>("abcde", 5U));
    Require(Contents(buffer) == "abcde", "initial bytes should remain in order");
    Require(buffer.dropped_bytes() == 0U, "initial append should not drop bytes");

    buffer.Append(std::span<const char>("FGHI", 4U));
    Require(Contents(buffer) == "bcdeFGHI", "wrapped buffer should retain the newest bytes in order");
    Require(buffer.dropped_bytes() == 1U, "wrap should report the displaced byte");

    buffer.Append(std::span<const char>("0123456789", 10U));
    Require(Contents(buffer) == "23456789", "oversized append should retain its newest capacity bytes");
    Require(buffer.dropped_bytes() == 11U, "oversized append should count old and excess bytes as dropped");

    buffer.Clear();
    Require(Contents(buffer).empty(), "clear should remove buffered bytes");
    Require(buffer.dropped_bytes() == 0U, "clear should reset the dropped-byte counter");

    buffer.AccountDropped(3U);
    Require(buffer.dropped_bytes() == 3U, "external formatting loss should be included in the dropped-byte counter");

    buffer.Release();
    Require(!buffer.has_storage(), "release should detach the caller-owned storage");
    buffer.Append(std::span<const char>("ignored", 7U));
    Require(Contents(buffer).empty(), "released buffer should ignore later appends");
}

struct CommandCapture final {
    std::mutex mutex;
    std::vector<std::string> commands;
    std::deque<size_t> responses;
    bool development_command_received{};
};

void CaptureCommand(void* context, const char* command) {
    auto& capture = *static_cast<CommandCapture*>(context);
    std::lock_guard lock(capture.mutex);
    capture.commands.emplace_back(command);
    // Match the Host command sink's bounded response queue.
    if (capture.responses.size() < 8U) {
        capture.responses.push_back(capture.commands.size());
    }
}

void CaptureDevelopmentCommand(void* context, const char* command) {
    auto& capture = *static_cast<CommandCapture*>(context);
    std::lock_guard lock(capture.mutex);
    capture.development_command_received = std::strcmp(command, "MICROPIXEL_CAPTURE") == 0;
}

bool CaptureResponse(void* context, char* response, size_t capacity) {
    auto& capture = *static_cast<CommandCapture*>(context);
    std::lock_guard lock(capture.mutex);
    if (capture.responses.empty()) {
        return false;
    }
    std::snprintf(response, capacity, "OK %zu", capture.responses.front());
    capture.responses.pop_front();
    return true;
}

void WaitForDevelopmentCommand(CommandCapture& capture) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard lock(capture.mutex);
            if (capture.development_command_received) {
                return;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Require(false, "the worker must service development commands before Bind");
}

void TestBufferedRequestsAreServedWhenTheSinkIsBound(bool deliver_after_start) {
    // The transport owns a process-lifetime worker, as it does in the firmware.
    using Cdc = micropixel::platform::transports::TinyUsbCdcLocalControl;
    static Cdc before_start{TINYUSB_CDC_ACM_0, Cdc::InterfaceLifetime::kBoardManaged};
    static Cdc before_bind{TINYUSB_CDC_ACM_0, Cdc::InterfaceLifetime::kBoardManaged};
    static CommandCapture before_start_capture, before_bind_capture;
    auto& transport = deliver_after_start ? before_bind : before_start;
    auto& capture = deliver_after_start ? before_bind_capture : before_start_capture;
    MicropixelTestCdcReset();
    std::vector<std::string> expected;
    std::string input;
    // More commands than the sink can queue in one batch, spread across several reads.
    for (size_t id = 1U; id <= 12U; ++id) {
        expected.push_back("MPX1 " + std::to_string(id) + " HELLO" + std::string(80U, ' '));
        input += expected.back() + "\r\n";
    }
    if (!deliver_after_start) {
        // No RX event follows for data that arrived before the callback was installed.
        MicropixelTestCdcSeedRx(input);
    }
    Require(transport.Start(CaptureDevelopmentCommand, &capture) == ESP_OK,
            "the transport must start on an initialized interface");
    if (deliver_after_start) {
        Require(MicropixelTestCdcDeliverRx(input + "MICROPIXEL_CAPTURE\n"),
                "the worker must have installed the RX callback");
        // The development callback proves the worker has already framed the MPX1
        // commands before Bind. Development commands must still work in this window.
        WaitForDevelopmentCommand(capture);
    }

    transport.Bind(CaptureCommand, CaptureResponse, &capture);

    // The worker drains on its own thread and queues the response behind the command, so
    // wait for the response rather than for the command alone.
    std::string queued;
    std::string expected_responses;
    for (size_t id = 1U; id <= expected.size(); ++id) {
        expected_responses += "\nOK " + std::to_string(id) + "\n";
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        queued += MicropixelTestCdcTakeTx();
        if (queued.size() >= expected_responses.size()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    {
        std::lock_guard lock(capture.mutex);
        Require(capture.commands == expected, "early MPX1 commands must reach the sink once and in order");
    }
    Require(queued == expected_responses, "each early MPX1 command must receive a response");
    transport.SuspendInterface();
    transport.Unbind(&capture);
}

void TestPersistentInterfaceUsesTheExistingCommandPath() {
    static micropixel::platform::transports::TinyUsbCdcLocalControl transport;
    static CommandCapture capture;
    MicropixelTestCdcReset();
    Require(transport.Start(CaptureDevelopmentCommand, &capture) == ESP_OK, "persistent CDC must start");
    Require(MicropixelTestCdcDeliverRx("MPX1 1 HELLO\nMICROPIXEL_CAPTURE\n"), "persistent CDC must receive input");
    WaitForDevelopmentCommand(capture);
    transport.Bind(CaptureCommand, CaptureResponse, &capture);
    Require(MicropixelTestCdcDeliverRx("MPX1 2 HELLO\n"), "persistent CDC must receive bound input");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::string response;
    while (response.size() < sizeof("\nOK 1\n") - 1U && std::chrono::steady_clock::now() < deadline) {
        response += MicropixelTestCdcTakeTx();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Require(response == "\nOK 1\n", "persistent CDC must handle the bound command only");
    std::lock_guard lock(capture.mutex);
    Require(capture.commands == std::vector<std::string>{"MPX1 2 HELLO"},
            "persistent CDC did not preserve its input path");
}

}  // namespace

int main() {
    TestAsciiLineFramer();
    OrdinaryTerminalTransitionsDoNotReset();
    IdfMonitorRtsPulseRestartsApplication();
    UnixEsptoolSignatureResets();
    SequentialEsptoolSignatureResets();
    StaleOrCancelledSignaturesDoNotReset();
    TestUsbCdcEarlyLogBuffer();
    TestBufferedRequestsAreServedWhenTheSinkIsBound(false);
    TestBufferedRequestsAreServedWhenTheSinkIsBound(true);
    TestPersistentInterfaceUsesTheExistingCommandPath();
    return 0;
}
