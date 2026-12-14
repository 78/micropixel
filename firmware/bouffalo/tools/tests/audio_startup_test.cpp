// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <thread>

#include "platform/audio/audio_engine.hpp"
#include "platform/audio/audio_output_peripheral.hpp"

using namespace std::chrono_literals;
namespace audio = micropixel::platform::audio;

class Sink final : public audio::AudioOutputPeripheral {
   public:
    explicit Sink(bool fails) : fails_(fails) {}

    esp_err_t Initialize() override {
        ++initializations;
        std::this_thread::sleep_for(30ms);
        return fails_ ? ESP_FAIL : ESP_OK;
    }
    esp_err_t Start(int32_t*, uint32_t) override {
        ++starts;
        return ESP_FAIL;  // Terminate the worker once its first start is observed.
    }
    esp_err_t Write(const int32_t*, uint32_t) override { return ESP_OK; }
    esp_err_t Stop() override { return ESP_OK; }
    void Shutdown() override { ++shutdowns; }
    const char* Name() const override { return "test"; }
    uint32_t SampleRate() const override { return 48000; }
    std::atomic<unsigned> initializations{}, starts{}, shutdowns{};

   private:
    const bool fails_;
};

int main(int argc, char** argv) {
    assert(argc == 2);
    const bool fails = std::strcmp(argv[1], "failure") == 0;
    static Sink sink(fails);
    audio::AudioEngine engine;
    assert(engine.Initialize(sink, sink.SampleRate()) == ESP_OK);
    assert(!engine.WaitUntilReady(0));
    assert(engine.WaitUntilReady(1000) == !fails);
    assert(sink.initializations == 1 && sink.starts == 0);
    if (!fails) assert(engine.ResumeAll() == MICROPIXEL_STATUS_OK);
    for (int wait = 0; wait < 1000 && sink.shutdowns == 0; ++wait) std::this_thread::sleep_for(1ms);
    assert(sink.initializations == 1 && sink.starts == (fails ? 0U : 1U) && sink.shutdowns == 1);
    assert(!engine.WaitUntilReady(0));
}
