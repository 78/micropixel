#include "platform/audio/audio_engine.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#ifdef CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
#include "freertos/idf_additions.h"
#endif
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "platform/audio/audio_mixer.hpp"
#include "platform/audio/audio_output_peripheral.hpp"
#include "platform/audio/audio_output_policy.hpp"
#include "platform/audio/audio_power_controller.hpp"
#include "platform/audio/volume_curve.hpp"
#include "work/task_policy.hpp"

namespace micropixel::platform::audio {
namespace {

constexpr char kTag[] = "micropixel_audio";
constexpr uint32_t kFramesPerChunk = 128U;
// Pull-model PCM voices: two Opus playbacks plus one Guest PCM stream. The
// runtime services enforce the per-kind quota; the mixer only sizes its slots.
constexpr uint32_t kMaxCompressedPlaybacks = 2U;
constexpr uint32_t kMaxGuestPcmStreams = 1U;
constexpr uint32_t kPcmVoiceCount = kMaxCompressedPlaybacks + kMaxGuestPcmStreams;
constexpr uint32_t kAudioTaskStackSize = 4096U;
constexpr BaseType_t kAudioTaskCore = task_policy::kSystemCore;
constexpr uint32_t kAudioIdleGraceMs = 10000U;
constexpr uint32_t kOutputRetryDelayMs = 250U;
// Automatic retries for one playback request. A sink that takes each attempt and then
// fails on a later block used to be started again for as long as the request lasted, and
// with it the codec rail on boards that power the codec per request (observed: four power
// cycles for one foreground request). One retry is kept for the transient failure; the
// budget is replenished only by output that ran for a while, so a request that keeps
// failing from the start is given up until the next one.
constexpr uint32_t kOutputRetryBudget = 1U;
constexpr uint32_t kOutputStableChunks = 256U;
constexpr uint32_t kPowerOffRetryDelayMs = 2000U;

// The BOX-3 mute GPIO ISR writes only this gate. It must not enter State(),
// follow board pointers, initialize objects, or touch mixer/PSRAM buffers.
DRAM_ATTR std::atomic<bool> hardware_muted{};

enum class EngineState : uint8_t {
    kStopped,
    kInitializing,
    kReady,
    kOutputUnavailable,
};

struct PcmVoice final {
    device::PcmSource source{};
    uint32_t token{};
    uint32_t generation{};
    uint32_t completion_owner{};
    uint16_t volume_per_mille{};
    bool active{};
    bool paused{};
};

constexpr uint32_t kMaxVoices = 8U;

struct AudioEngineState final {
    std::atomic<EngineState> engine_state{EngineState::kStopped};
    std::atomic<bool> suspended{};
    std::atomic<bool> app_foreground{};
    std::atomic<uint16_t> master_volume_per_ten_thousand{static_cast<uint16_t>(VolumeOutputPerTenThousand(70U))};
    std::atomic<TaskHandle_t> task{};
    SemaphoreHandle_t voices_mutex{};
    SynthVoice voices[kMaxVoices]{};
    PcmVoice pcm_voices[kPcmVoiceCount]{};
    device::PcmCompletionSink pcm_completion_sink{};
    void* pcm_completion_context{};
    bool delivering_completion{};
    void* delivery_context{};
    uint32_t completion_owner{};
    AudioOutputPeripheral* sink{};
    AudioPowerController* power_controller{};
    uint32_t sample_rate{};
    int16_t sine_table[kSynthSineTableSize]{};
};

AudioEngineState& State() {
    static AudioEngineState state;
    return state;
}

constexpr device::PcmStreamHandle PcmHandle(uint32_t index, uint32_t generation) {
    return (generation << 8U) | (index + 1U);
}

PcmVoice* FindPcmVoiceLocked(device::PcmStreamHandle handle) {
    const uint32_t encoded_index = handle & 0xffU;
    if (encoded_index == 0U || encoded_index > kPcmVoiceCount) {
        return nullptr;
    }
    PcmVoice& voice = State().pcm_voices[encoded_index - 1U];
    return voice.active && PcmHandle(encoded_index - 1U, voice.generation) == handle ? &voice : nullptr;
}

struct ChunkCompletion final {
    device::PcmStreamHandle handle{};
    int32_t status{};
};

struct AudioChunkState final {
    bool rendered_audio{};
    bool active_after{};
    uint32_t completion_count{};
    ChunkCompletion completions[kPcmVoiceCount]{};
};

struct AudioTaskBuffers final {
    int32_t output_frames[kFramesPerChunk * 2U]{};
    int16_t pcm_samples[kPcmVoiceCount][kFramesPerChunk]{};
};

bool HasPlayableVoiceLocked() {
    if (State().suspended.load(std::memory_order_acquire)) {
        return false;
    }
    for (const SynthVoice& voice : State().voices) {
        if (voice.active) {
            return true;
        }
    }
    for (const PcmVoice& voice : State().pcm_voices) {
        if (voice.active && !voice.paused) {
            return true;
        }
    }
    return false;
}

bool HasPlayableVoice() {
    if (xSemaphoreTake(State().voices_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    const bool playable = HasPlayableVoiceLocked();
    (void)xSemaphoreGive(State().voices_mutex);
    return playable;
}

bool AppKeepsOutputActive() {
    return State().app_foreground.load(std::memory_order_acquire) && !State().suspended.load(std::memory_order_acquire);
}

bool HasOutputDemand() { return ShouldRunAudioOutput(AppKeepsOutputActive(), HasPlayableVoice()); }

AudioChunkState FillAudioChunk(AudioTaskBuffers& buffers) {
    std::memset(buffers.output_frames, 0, sizeof(buffers.output_frames));
    if (xSemaphoreTake(State().voices_mutex, portMAX_DELAY) != pdTRUE) {
        return {};
    }
    AudioChunkState chunk{};
    if (!State().suspended.load(std::memory_order_acquire)) {
        std::memset(buffers.pcm_samples, 0, sizeof(buffers.pcm_samples));
        uint32_t pcm_frames[kPcmVoiceCount]{};
        uint16_t pcm_volumes[kPcmVoiceCount]{};
        for (uint32_t index = 0U; index < kPcmVoiceCount; ++index) {
            PcmVoice& voice = State().pcm_voices[index];
            if (!voice.active || voice.paused || voice.source.read == nullptr) {
                continue;
            }
            const device::PcmReadResult read =
                voice.source.read(voice.source.context, buffers.pcm_samples[index], kFramesPerChunk);
            if (read.frames > kFramesPerChunk) {
                chunk.completions[chunk.completion_count++] = {
                    .handle = PcmHandle(index, voice.generation),
                    .status = MICROPIXEL_STATUS_INTERNAL,
                };
                continue;
            }
            pcm_frames[index] = read.frames;
            pcm_volumes[index] = voice.volume_per_mille;
            if (read.finished) {
                chunk.completions[chunk.completion_count++] = {
                    .handle = PcmHandle(index, voice.generation),
                    .status = MICROPIXEL_STATUS_OK,
                };
            }
        }
        for (uint32_t frame = 0U; frame < kFramesPerChunk; ++frame) {
            int32_t mixed = 0;
            for (SynthVoice& voice : State().voices) {
                if (voice.active) {
                    chunk.rendered_audio = true;
                    mixed += AudioMixer::NextSample(voice, State().sine_table);
                }
            }
            for (uint32_t index = 0U; index < kPcmVoiceCount; ++index) {
                if (frame < pcm_frames[index]) {
                    chunk.rendered_audio = true;
                    mixed += static_cast<int32_t>(buffers.pcm_samples[index][frame]) * pcm_volumes[index] / 1000;
                }
            }
            mixed = ApplyHostOutputGain(mixed, State().master_volume_per_ten_thousand.load(std::memory_order_relaxed),
                                        hardware_muted.load(std::memory_order_relaxed));
            if (mixed > 32767) {
                mixed = 32767;
            } else if (mixed < -32768) {
                mixed = -32768;
            }
            const int32_t output = mixed * 65536;
            buffers.output_frames[frame * 2U] = output;
            buffers.output_frames[frame * 2U + 1U] = output;
        }
        chunk.active_after = HasPlayableVoiceLocked();
    }
    (void)xSemaphoreGive(State().voices_mutex);
    return chunk;
}

// Retire the handle before calling out. The source callback shares the read/StopPcm
// fence. The completion sink may call back into the engine and runs outside that lock.
void FinishVoiceLocked(PcmVoice& voice, int32_t status) {
    const device::PcmSource source = voice.source;
    const device::PcmCompletion event{.token = voice.token, .status = status};
    voice.active = false;
    voice.source = {};
    if (status != MICROPIXEL_STATUS_OK && source.output_failed != nullptr) {
        source.output_failed(source.context);
        return;
    }
    const auto sink = State().pcm_completion_sink;
    if (sink == nullptr || voice.completion_owner != State().completion_owner) {
        return;
    }
    void* context = State().pcm_completion_context;
    State().delivery_context = context;
    State().delivering_completion = true;
    (void)xSemaphoreGive(State().voices_mutex);
    sink(context, event);
    (void)xSemaphoreTake(State().voices_mutex, portMAX_DELAY);
    State().delivering_completion = false;
}

void DeliverCompletions(const AudioChunkState& chunk, esp_err_t write_status) {
    if (chunk.completion_count == 0U || xSemaphoreTake(State().voices_mutex, portMAX_DELAY) != pdTRUE) {
        return;
    }
    for (uint32_t index = 0U; index < chunk.completion_count; ++index) {
        const ChunkCompletion& completion = chunk.completions[index];
        // The Guest may have stopped this stream and reused its slot during Write().
        if (auto* voice = FindPcmVoiceLocked(completion.handle)) {
            FinishVoiceLocked(
                *voice, write_status == ESP_OK ? completion.status : static_cast<int32_t>(MICROPIXEL_STATUS_INTERNAL));
        }
    }
    (void)xSemaphoreGive(State().voices_mutex);
}

void FailOutputVoices() {
    (void)xSemaphoreTake(State().voices_mutex, portMAX_DELAY);
    State().engine_state.store(EngineState::kOutputUnavailable, std::memory_order_release);
    for (SynthVoice& voice : State().voices) {
        voice.active = false;
    }
    // A completion callback can release and reuse a slot. Only retire voices
    // present when this output failed.
    device::PcmStreamHandle handles[kPcmVoiceCount]{};
    for (uint32_t i = 0; i < kPcmVoiceCount; ++i) {
        handles[i] = PcmHandle(i, State().pcm_voices[i].generation);
    }
    for (const auto handle : handles) {
        if (auto* voice = FindPcmVoiceLocked(handle)) {
            FinishVoiceLocked(*voice, MICROPIXEL_STATUS_INTERNAL);
        }
    }
    (void)xSemaphoreGive(State().voices_mutex);
}

void NotifyAudioTask() {
    TaskHandle_t task = State().task.load(std::memory_order_acquire);
    if (task != nullptr) {
        xTaskNotifyGive(task);
    }
}

// Only the audio worker owns the sink and its rail, including partial initialization.
struct OutputSession final {
    AudioOutputPeripheral& sink;
    AudioPowerController* power;
    bool initialized{};
    bool power_off_pending{};

    esp_err_t PowerOff() {
        if (!power_off_pending) {
            return ESP_OK;
        }
        const esp_err_t status = power->PowerOffAudio();
        power_off_pending = status != ESP_OK;
        if (power_off_pending) {
            ESP_LOGE(kTag, "%s power-off failed: %s", sink.Name(), esp_err_to_name(status));
        }
        return status;
    }

    esp_err_t Open() {
        if (initialized) {
            return ESP_OK;
        }
        if (power != nullptr) {
            power_off_pending = true;
            const esp_err_t status = power->PowerOnAudio();
            if (status != ESP_OK) {
                ESP_LOGE(kTag, "%s power-on failed: %s", sink.Name(), esp_err_to_name(status));
                return status;
            }
        }
        const esp_err_t status = sink.Initialize();
        if (status != ESP_OK) {
            ESP_LOGE(kTag, "%s initialization failed: %s", sink.Name(), esp_err_to_name(status));
            sink.Shutdown();
            return status;
        }
        initialized = true;
        return ESP_OK;
    }

    esp_err_t Close() {
        if (initialized) {
            sink.Shutdown();
            initialized = false;
        }
        return PowerOff();
    }
};

esp_err_t StreamOutput(AudioOutputPeripheral& sink, AudioTaskBuffers& buffers, bool first_transition,
                       bool& wrote_frames, uint32_t& chunks_written) {
    esp_err_t status = sink.Start(buffers.output_frames, kFramesPerChunk);
    if (status != ESP_OK) {
        return status;
    }
    State().engine_state.store(EngineState::kReady, std::memory_order_release);
    if (first_transition) {
        ESP_LOGI(kTag, "audio output started for foreground App");
    }
    const uint32_t idle_grace_chunks =
        (kAudioIdleGraceMs * State().sample_rate + kFramesPerChunk * 1000U - 1U) / (kFramesPerChunk * 1000U);
    uint32_t idle_chunks = 0U;
    for (;;) {
        const AudioChunkState chunk = FillAudioChunk(buffers);
        status = sink.Write(buffers.output_frames, kFramesPerChunk);
        DeliverCompletions(chunk, status);
        if (status != ESP_OK) {
            return status;
        }
        wrote_frames = true;
        ++chunks_written;
        const bool app_foreground = AppKeepsOutputActive();
        const bool playable_voice = HasPlayableVoice();
        idle_chunks = NextAudioIdleChunkCount(idle_chunks, app_foreground, chunk.rendered_audio,
                                              chunk.active_after || playable_voice);
        if (ShouldStopAudioOutput(app_foreground, idle_chunks, idle_grace_chunks, playable_voice)) {
            return ESP_OK;
        }
    }
}

void AudioTask(void* argument) {
    auto& buffers = *static_cast<AudioTaskBuffers*>(argument);
    OutputSession output{*State().sink, State().power_controller};
    bool startup = true;
    bool retry = false;
    bool first_transition = true;
    uint32_t retries_left = kOutputRetryBudget;
    for (;;) {
        if (!startup) {
            (void)ulTaskNotifyTake(pdTRUE, retry || output.power_off_pending ? 0U : portMAX_DELAY);
        }
        // A failed rollback retains rail ownership. Finish it before any new
        // initialization, including when the App suspended during the delay.
        while (output.PowerOff() != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(kPowerOffRetryDelayMs));
        }
        // Woken for a new request, not for a retry of the last one.
        if (!retry) {
            retries_left = kOutputRetryBudget;
        }

        const bool demand = HasOutputDemand();
        esp_err_t status = ESP_OK;
        bool wrote_frames = false;
        uint32_t chunks_written = 0U;
        if (demand || (startup && output.power == nullptr)) {
            status = output.Open();
        }
        if (startup && status == ESP_OK) {
            State().engine_state.store(EngineState::kReady, std::memory_order_release);
            ESP_LOGI(kTag, "audio ready: sink=%s, %lu Hz, %u synth voices, core=%d", output.sink.Name(),
                     static_cast<unsigned long>(State().sample_rate), kMaxVoices, static_cast<int>(kAudioTaskCore));
        }
        startup = false;
        // Power-up and codec setup can block while the foreground App suspends.
        if (status == ESP_OK && demand && HasOutputDemand()) {
            status = StreamOutput(output.sink, buffers, first_transition, wrote_frames, chunks_written);
            if (status == ESP_OK && output.power == nullptr) {
                status = output.sink.Stop();
            }
        }
        if (status != ESP_OK || (demand && output.power != nullptr)) {
            const esp_err_t close_status = output.Close();
            if (status == ESP_OK) {
                status = close_status;
            }
        }
        if (status == ESP_OK) {
            if (wrote_frames && first_transition) {
                ESP_LOGI(kTag, "audio output returned to idle after %lu ms grace",
                         static_cast<unsigned long>(kAudioIdleGraceMs));
                first_transition = false;
            }
            retry = false;
        } else {
            ESP_LOGE(kTag, "%s output failed: %s", output.sink.Name(), esp_err_to_name(status));
            FailOutputVoices();
            vTaskDelay(pdMS_TO_TICKS(kOutputRetryDelayMs));
            // Output that ran for a while before it failed belongs to a request that was
            // being served: it gets the budget of a new one.
            if (chunks_written >= kOutputStableChunks) {
                retries_left = kOutputRetryBudget;
            }
            // Automatic retries while the budget and the demand last; then sleep until the
            // next foreground or playback request.
            retry = retries_left > 0U;
            if (retry) {
                --retries_left;
            } else {
                ESP_LOGE(kTag, "%s output kept failing; waiting for the next request", output.sink.Name());
            }
        }
    }
}

}  // namespace

esp_err_t AudioEngine::Initialize(AudioOutputPeripheral& sink, uint32_t sample_rate,
                                  AudioPowerController* power_controller) {
    if (sample_rate == 0U || State().engine_state.load(std::memory_order_acquire) != EngineState::kStopped) {
        return ESP_ERR_INVALID_STATE;
    }
    State().voices_mutex = xSemaphoreCreateMutex();
    if (State().voices_mutex == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    auto* buffers = static_cast<AudioTaskBuffers*>(
        heap_caps_calloc(1U, sizeof(AudioTaskBuffers), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buffers == nullptr) {
        ESP_LOGE(kTag, "unable to allocate audio task buffers in PSRAM");
        vSemaphoreDelete(State().voices_mutex);
        State().voices_mutex = nullptr;
        return ESP_ERR_NO_MEM;
    }
    State().sink = &sink;
    State().power_controller = power_controller;
    State().sample_rate = sample_rate;
    AudioMixer::InitializeSineTable(State().sine_table);
    State().engine_state.store(EngineState::kInitializing, std::memory_order_release);
    TaskHandle_t task = nullptr;
#ifdef CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    const BaseType_t task_created = xTaskCreatePinnedToCoreWithCaps(
        AudioTask, "micropixel_audio", kAudioTaskStackSize, buffers, task_policy::kAudioPriority, &task, kAudioTaskCore,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    const BaseType_t task_created = xTaskCreatePinnedToCore(AudioTask, "micropixel_audio", kAudioTaskStackSize, buffers,
                                                            task_policy::kAudioPriority, &task, kAudioTaskCore);
#endif
    if (task_created != pdPASS) {
        heap_caps_free(buffers);
        vSemaphoreDelete(State().voices_mutex);
        State().voices_mutex = nullptr;
        State().engine_state.store(EngineState::kStopped, std::memory_order_release);
        return ESP_ERR_NO_MEM;
    }
    State().task.store(task, std::memory_order_release);
    return ESP_OK;
}

void AudioEngine::SetMasterVolumePercent(uint8_t percent) {
    const uint16_t perceptual_output = VolumeOutputPerTenThousand(percent);
    State().master_volume_per_ten_thousand.store(perceptual_output, std::memory_order_relaxed);
}

void AudioEngine::SetHardwareMuted(bool muted) { hardware_muted.store(muted, std::memory_order_relaxed); }

int32_t AudioEngine::GetInfo(micropixel_audio_info_t& info) {
    EngineState state = State().engine_state.load(std::memory_order_acquire);
    if (state == EngineState::kStopped) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    // Guest services cache the mix rate at construction, including during output recovery.
    info = {};
    info.size = sizeof(info);
    info.max_voices = kMaxVoices;
    info.sample_rate = State().sample_rate;
    info.supported_waveforms = (1U << MICROPIXEL_AUDIO_WAVE_SINE) | (1U << MICROPIXEL_AUDIO_WAVE_SQUARE) |
                               (1U << MICROPIXEL_AUDIO_WAVE_TRIANGLE) | (1U << MICROPIXEL_AUDIO_WAVE_NOISE);
    info.max_tone_duration_ms = kMaxToneDurationMs;
    info.capabilities = MICROPIXEL_AUDIO_CAPABILITY_OGG_OPUS | MICROPIXEL_AUDIO_CAPABILITY_PCM_STREAM;
    info.max_clips = 16U;
    info.max_playbacks = kMaxCompressedPlaybacks;
    info.max_pcm_streams = kMaxGuestPcmStreams;
    return MICROPIXEL_STATUS_OK;
}

int32_t AudioEngine::PlayTone(const micropixel_audio_tone_t& tone) {
    if (!AudioMixer::ValidTone(tone)) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }
    EngineState state = State().engine_state.load(std::memory_order_acquire);
    if (state == EngineState::kStopped) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    if (State().voices_mutex == nullptr) {
        return MICROPIXEL_STATUS_INTERNAL;
    }
    if (xSemaphoreTake(State().voices_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return MICROPIXEL_STATUS_RATE_LIMITED;
    }
    if (State().engine_state.load(std::memory_order_acquire) == EngineState::kOutputUnavailable &&
        AppKeepsOutputActive()) {
        (void)xSemaphoreGive(State().voices_mutex);
        NotifyAudioTask();
        return MICROPIXEL_STATUS_INTERNAL;
    }
    SynthVoice* selected = nullptr;
    for (SynthVoice& voice : State().voices) {
        if (!voice.active) {
            selected = &voice;
            break;
        }
        if (selected == nullptr || voice.remaining_frames < selected->remaining_frames) {
            selected = &voice;
        }
    }
    AudioMixer::StartVoice(*selected, tone, State().sample_rate);
    (void)xSemaphoreGive(State().voices_mutex);
    NotifyAudioTask();
    return MICROPIXEL_STATUS_OK;
}

int32_t AudioEngine::StartPcm(const device::PcmSource& source, uint32_t token, uint16_t volume_per_mille,
                              device::PcmStreamHandle& handle_out) {
    handle_out = 0U;
    if (source.read == nullptr || source.context == nullptr || volume_per_mille > 1000U) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }
    const EngineState state = State().engine_state.load(std::memory_order_acquire);
    if (state == EngineState::kStopped) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    if (State().voices_mutex == nullptr) {
        return MICROPIXEL_STATUS_INTERNAL;
    }
    if (xSemaphoreTake(State().voices_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return MICROPIXEL_STATUS_RATE_LIMITED;
    }
    if (State().engine_state.load(std::memory_order_acquire) == EngineState::kOutputUnavailable &&
        AppKeepsOutputActive()) {
        (void)xSemaphoreGive(State().voices_mutex);
        NotifyAudioTask();
        return MICROPIXEL_STATUS_INTERNAL;
    }
    PcmVoice* selected = nullptr;
    uint32_t selected_index = 0U;
    for (uint32_t index = 0U; index < kPcmVoiceCount; ++index) {
        if (!State().pcm_voices[index].active) {
            selected = &State().pcm_voices[index];
            selected_index = index;
            break;
        }
    }
    if (selected == nullptr) {
        (void)xSemaphoreGive(State().voices_mutex);
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }
    uint32_t generation = (selected->generation + 1U) & 0x00ffffffU;
    if (generation == 0U) {
        generation = 1U;
    }
    *selected = PcmVoice{
        .source = source,
        .token = token,
        .generation = generation,
        .completion_owner = State().completion_owner,
        .volume_per_mille = volume_per_mille,
        .active = true,
        .paused = false,
    };
    handle_out = PcmHandle(selected_index, generation);
    (void)xSemaphoreGive(State().voices_mutex);
    NotifyAudioTask();
    return MICROPIXEL_STATUS_OK;
}

int32_t AudioEngine::PausePcm(device::PcmStreamHandle handle) {
    if (State().voices_mutex == nullptr || xSemaphoreTake(State().voices_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return MICROPIXEL_STATUS_RATE_LIMITED;
    }
    PcmVoice* voice = FindPcmVoiceLocked(handle);
    if (voice == nullptr) {
        (void)xSemaphoreGive(State().voices_mutex);
        return MICROPIXEL_STATUS_NOT_FOUND;
    }
    voice->paused = true;
    (void)xSemaphoreGive(State().voices_mutex);
    return MICROPIXEL_STATUS_OK;
}

int32_t AudioEngine::ResumePcm(device::PcmStreamHandle handle) {
    if (State().voices_mutex == nullptr || xSemaphoreTake(State().voices_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return MICROPIXEL_STATUS_RATE_LIMITED;
    }
    PcmVoice* voice = FindPcmVoiceLocked(handle);
    if (voice == nullptr) {
        (void)xSemaphoreGive(State().voices_mutex);
        return MICROPIXEL_STATUS_NOT_FOUND;
    }
    voice->paused = false;
    (void)xSemaphoreGive(State().voices_mutex);
    NotifyAudioTask();
    return MICROPIXEL_STATUS_OK;
}

int32_t AudioEngine::SetPcmVolume(device::PcmStreamHandle handle, uint16_t volume_per_mille) {
    if (volume_per_mille > 1000U) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }
    if (State().voices_mutex == nullptr || xSemaphoreTake(State().voices_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return MICROPIXEL_STATUS_RATE_LIMITED;
    }
    PcmVoice* voice = FindPcmVoiceLocked(handle);
    if (voice == nullptr) {
        (void)xSemaphoreGive(State().voices_mutex);
        return MICROPIXEL_STATUS_NOT_FOUND;
    }
    voice->volume_per_mille = volume_per_mille;
    (void)xSemaphoreGive(State().voices_mutex);
    return MICROPIXEL_STATUS_OK;
}

int32_t AudioEngine::StopPcm(device::PcmStreamHandle handle) {
    // A successful stop fences the last read or failure callback before its owner frees the source.
    if (State().voices_mutex == nullptr || xSemaphoreTake(State().voices_mutex, portMAX_DELAY) != pdTRUE) {
        return MICROPIXEL_STATUS_RATE_LIMITED;
    }
    PcmVoice* voice = FindPcmVoiceLocked(handle);
    if (voice == nullptr) {
        (void)xSemaphoreGive(State().voices_mutex);
        return MICROPIXEL_STATUS_NOT_FOUND;
    }
    voice->active = false;
    voice->source = {};
    (void)xSemaphoreGive(State().voices_mutex);
    return MICROPIXEL_STATUS_OK;
}

void AudioEngine::BindPcmCompletionSink(device::PcmCompletionSink sink, void* context) {
    if (State().voices_mutex == nullptr || xSemaphoreTake(State().voices_mutex, portMAX_DELAY) != pdTRUE) {
        return;
    }
    ++State().completion_owner;
    State().pcm_completion_sink = sink;
    State().pcm_completion_context = context;
    (void)xSemaphoreGive(State().voices_mutex);
}

void AudioEngine::UnbindPcmCompletionSink(void* context) {
    if (State().voices_mutex == nullptr || xSemaphoreTake(State().voices_mutex, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (State().pcm_completion_context == context) {
        ++State().completion_owner;
        State().pcm_completion_sink = nullptr;
        State().pcm_completion_context = nullptr;
    }
    // A returning Guest may destroy its queue immediately after unbinding.
    // Only the audio worker delivers completions and it can unbind itself.
    while (State().delivering_completion && State().delivery_context == context &&
           xTaskGetCurrentTaskHandle() != State().task.load(std::memory_order_acquire)) {
        (void)xSemaphoreGive(State().voices_mutex);
        vTaskDelay(1U);
        (void)xSemaphoreTake(State().voices_mutex, portMAX_DELAY);
    }
    (void)xSemaphoreGive(State().voices_mutex);
}

int32_t AudioEngine::StopAll() {
    EngineState state = State().engine_state.load(std::memory_order_acquire);
    if (state == EngineState::kStopped) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    if (State().voices_mutex == nullptr) {
        return MICROPIXEL_STATUS_INTERNAL;
    }
    if (xSemaphoreTake(State().voices_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return MICROPIXEL_STATUS_RATE_LIMITED;
    }
    for (SynthVoice& voice : State().voices) {
        voice.active = false;
    }
    for (PcmVoice& voice : State().pcm_voices) {
        voice.active = false;
        voice.source = {};
    }
    (void)xSemaphoreGive(State().voices_mutex);
    NotifyAudioTask();
    return MICROPIXEL_STATUS_OK;
}

int32_t AudioEngine::SuspendAll() {
    const EngineState state = State().engine_state.load(std::memory_order_acquire);
    if (state == EngineState::kStopped) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    State().suspended.store(true, std::memory_order_release);
    State().app_foreground.store(false, std::memory_order_release);
    NotifyAudioTask();
    return MICROPIXEL_STATUS_OK;
}

int32_t AudioEngine::ResumeAll() {
    const EngineState state = State().engine_state.load(std::memory_order_acquire);
    if (state == EngineState::kStopped) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    State().suspended.store(false, std::memory_order_release);
    State().app_foreground.store(true, std::memory_order_release);
    NotifyAudioTask();
    return MICROPIXEL_STATUS_OK;
}

}  // namespace micropixel::platform::audio
