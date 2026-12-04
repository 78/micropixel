// SPDX-License-Identifier: Apache-2.0
// Each process represents one boot. The production worker lives for the whole boot.
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

#include "platform/audio/audio_engine.hpp"
#include "platform/audio/audio_output_peripheral.hpp"
#include "platform/audio/audio_power_controller.hpp"

namespace {
namespace audio = micropixel::platform::audio;
namespace device = micropixel::device;

template <typename Predicate>
void WaitFor(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (!ready()) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

class Power final : public audio::AudioPowerController {
   public:
    esp_err_t PowerOnAudio() override {
        assert(!on.exchange(true));
        ++raises;
        return fail_raise.exchange(false) ? ESP_ERR_NO_MEM : ESP_OK;
    }
    esp_err_t PowerOffAudio() override {
        assert(on);
        ++lowers;
        if (fail_lower.exchange(false)) {
            return ESP_FAIL;
        }
        on = false;
        return ESP_OK;
    }
    std::atomic<bool> on{}, fail_raise{}, fail_lower{};
    std::atomic<unsigned> raises{}, lowers{};
};

class Sink final : public audio::AudioOutputPeripheral {
   public:
    esp_err_t Initialize() override {
        ++opens;
        assert(!initialized.exchange(true));
        if (block_open.exchange(false)) {
            in_open = true;
            WaitFor([&] { return release_open.load(); });
        }
        return opens <= fail_opens.load() ? ESP_ERR_NO_MEM : ESP_OK;
    }
    esp_err_t Start(int32_t*, uint32_t) override {
        assert(initialized && !running.exchange(true));
        ++starts;
        return fail_start.exchange(false) ? ESP_FAIL : ESP_OK;
    }
    esp_err_t Write(const int32_t*, uint32_t) override {
        assert(running);
        ++writes;
        if (block_write.exchange(false)) {
            in_write = true;
            WaitFor([&] { return release_write.load(); });
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        if (const unsigned every = fail_write_every.load(); every != 0U && writes.load() % every == 0U) {
            return ESP_FAIL;
        }
        return fail_write.exchange(false) ? ESP_FAIL : ESP_OK;
    }
    esp_err_t Stop() override {
        assert(initialized && running.exchange(false));
        ++stops;
        return fail_stop.exchange(false) ? ESP_FAIL : ESP_OK;
    }
    void Shutdown() override {
        assert(initialized.exchange(false));
        running = false;
        ++closes;
    }
    const char* Name() const override { return "test-output"; }
    uint32_t SampleRate() const override { return 16000U; }

    std::atomic<unsigned> opens{}, starts{}, writes{}, closes{}, stops{}, fail_opens{}, fail_write_every{};
    std::atomic<bool> initialized{}, running{}, block_write{}, in_write{}, release_write{};
    std::atomic<bool> fail_start{}, fail_write{}, fail_stop{}, block_open{}, in_open{}, release_open{};
};

struct Completions {
    static void Record(void* context, const device::PcmCompletion& event) {
        auto& self = *static_cast<Completions*>(context);
        assert(event.status == MICROPIXEL_STATUS_INTERNAL && event.token == self.expected);
        if (self.engine != nullptr) {
            self.engine->UnbindPcmCompletionSink(context);
        }
        ++self.calls;
    }
    uint32_t expected{};
    std::atomic<unsigned> calls{};
    audio::AudioEngine* engine{};
};

device::PcmReadResult Finish(void*, int16_t*, uint32_t) { return {.frames = 0U, .finished = true}; }
device::PcmReadResult Stream(void*, int16_t*, uint32_t) { return {}; }

void CheckWriteFailure(audio::AudioEngine& engine, Sink& sink) {
    Completions old_owner{7U}, owner{8U};
    owner.engine = &engine;
    std::atomic<bool> raw_failed{};
    device::PcmStreamHandle old_handle{}, handle{}, raw_handle{};
    assert(engine.SuspendAll() == MICROPIXEL_STATUS_OK);
    engine.BindPcmCompletionSink(Completions::Record, &old_owner);
    assert(engine.StartPcm({Finish, &old_owner}, 7U, 1000U, old_handle) == MICROPIXEL_STATUS_OK);
    sink.block_write = true;
    sink.fail_write = true;
    assert(engine.ResumeAll() == MICROPIXEL_STATUS_OK);
    WaitFor([&] { return sink.in_write.load(); });
    assert(engine.StopPcm(old_handle) == MICROPIXEL_STATUS_OK);
    engine.UnbindPcmCompletionSink(&old_owner);
    engine.BindPcmCompletionSink(Completions::Record, &owner);
    assert(engine.StartPcm({Stream, &owner}, 8U, 1000U, handle) == MICROPIXEL_STATUS_OK);
    assert(handle != old_handle);
    const device::PcmSource raw{Stream, &raw_failed,
                                [](void* flag) { static_cast<std::atomic<bool>*>(flag)->store(true); }};
    assert(engine.StartPcm(raw, 0U, 1000U, raw_handle) == MICROPIXEL_STATUS_OK);
    sink.release_write = true;
    WaitFor([&] { return owner.calls == 1 && raw_failed; });
    assert(old_owner.calls == 0 && engine.StopPcm(raw_handle) == MICROPIXEL_STATUS_NOT_FOUND);
    assert(engine.StopAll() == MICROPIXEL_STATUS_OK);
    engine.UnbindPcmCompletionSink(&owner);
    WaitFor([&] { return sink.starts >= 2; });
}

}  // namespace

int main(int argc, char** argv) {
    const std::string_view scenario = argc > 1 ? argv[1] : "sink";
    audio::AudioEngine engine;
    Power power;
    Sink sink;
    micropixel_audio_info_t info{};
    assert(engine.GetInfo(info) == MICROPIXEL_STATUS_UNSUPPORTED);
    assert(engine.ResumeAll() == MICROPIXEL_STATUS_UNSUPPORTED);

    const bool persistent = scenario == "persistent" || scenario == "stop";
    if (scenario == "sink" || scenario == "persistent") {
        sink.fail_opens = 1;
    } else if (scenario == "start") {
        sink.fail_start = true;
    } else if (scenario == "stop") {
        sink.fail_stop = true;
    } else if (scenario == "rail") {
        power.fail_raise = true;
        power.fail_lower = true;
    } else if (scenario == "suspend") {
        sink.block_open = true;
    } else if (scenario == "unavailable") {
        sink.fail_opens = 100;
    } else if (scenario == "flaky") {
        // Every second block fails, for as long as the request lasts.
        sink.fail_write_every = 2U;
    } else {
        assert(scenario == "pcm");
    }
    assert(engine.Initialize(sink, sink.SampleRate(), persistent ? nullptr : &power) == ESP_OK);
    if (scenario == "pcm") {
        CheckWriteFailure(engine, sink);
    } else {
        if (scenario == "persistent") {
            WaitFor([&] { return sink.closes == 1; });  // Eager setup without a Guest.
        }
        assert(engine.ResumeAll() == MICROPIXEL_STATUS_OK);
        if (scenario == "suspend") {
            WaitFor([&] { return sink.in_open.load(); });
            assert(engine.SuspendAll() == MICROPIXEL_STATUS_OK);
            sink.release_open = true;
            WaitFor([&] { return !power.on; });
            assert(sink.starts == 0 && !sink.initialized);
            assert(engine.ResumeAll() == MICROPIXEL_STATUS_OK);
        }
        if (scenario == "unavailable") {
            WaitFor([&] { return sink.closes >= 2; });
            std::this_thread::sleep_for(std::chrono::milliseconds(650));
            assert(sink.opens == 2 && !power.on);
            assert(engine.GetInfo(info) == MICROPIXEL_STATUS_OK && info.sample_rate == sink.SampleRate());
            assert(engine.SuspendAll() == MICROPIXEL_STATUS_OK);
            sink.fail_opens = 0;
            assert(engine.ResumeAll() == MICROPIXEL_STATUS_OK);
        }
        WaitFor([&] { return sink.writes > 0; });
        if (scenario == "rail") {
            assert(power.raises == 2 && power.lowers == 2 && sink.opens == 1);
        }
        if (scenario == "sink" || scenario == "persistent" || scenario == "start") {
            assert(sink.opens == 2);
        }
        if (scenario == "flaky") {
            // A request whose output keeps failing after one block gets one retry, then
            // waits: two starts and two rail cycles, not one more per block for ever.
            WaitFor([&] { return sink.closes == 2 && !power.on; });
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            assert(sink.opens == 2 && sink.writes == 4 && power.raises == 2 && power.lowers == 2);
        }
    }
    assert(engine.SuspendAll() == MICROPIXEL_STATUS_OK);
    if (scenario == "stop") {
        WaitFor([&] { return sink.closes == 1; });
        assert(!sink.initialized);
    } else if (persistent) {
        WaitFor([&] { return sink.stops == 1; });
        assert(sink.initialized && sink.closes == 1);
    } else {
        WaitFor([&] { return !power.on; });
        assert(!sink.initialized && sink.stops == 0);
    }
    // The count before the request: a case that started the sink twice already has to show
    // a third start for it, or the request recovered nothing.
    const unsigned starts_before_resume = sink.starts;
    assert(engine.ResumeAll() == MICROPIXEL_STATUS_OK);
    const unsigned expected_starts =
        std::max((scenario == "pcm" || scenario == "start") ? 3U : 2U, starts_before_resume + 1U);
    WaitFor([&] { return sink.starts >= expected_starts; });
    if (persistent) {
        assert(sink.opens == 2);  // Only a failed eager setup or failed Stop requires a second open.
    }
    std::printf("audio recovery: %s passed\n", scenario.data());
    std::fflush(stdout);
    std::_Exit(EXIT_SUCCESS);
}
