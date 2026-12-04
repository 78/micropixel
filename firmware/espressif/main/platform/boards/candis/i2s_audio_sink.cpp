// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/i2s_audio_sink.hpp"

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "es8389_codec.h"
#include "esp_check.h"
#include "esp_system.h"
#include "platform/boards/candis/board_config.hpp"
#include "platform/buses/i2c_executor.hpp"

namespace micropixel::platform::candis {
namespace {

// The one Candis sink. The shared sink takes its amplifier setter as a plain function
// pointer with a context fixed at construction, before the derived object exists, so the
// context is bound here on Configure(), which the board calls once before any output.
Es8389AudioSink* g_sink = nullptr;

}  // namespace

Es8389AudioSink::Es8389AudioSink()
    : audio::I2sCodecAudioSink({
          .name = "Candis ES8389/I2S",
          .log_tag = "candis_audio",
          .i2c_port = board::kMainI2c,
          .i2s_port = board::kAudioI2s,
          .master_clock = board::kAudioMasterClock,
          .bit_clock = board::kAudioBitClock,
          .word_select = board::kAudioWordSelect,
          // The ESP drives the codec's data input (DSDIN).
          .data_out = board::kAudioDataOut,
          // Both amplifiers share one active-high enable, driven through the setter below
          // so the board can layer its sleep mute under the engine's requests.
          .amplifier_enable = board::kAudioAmplifierEnable,
          .amplifier_setter = Es8389AudioSink::AmplifierRequest,
          .amplifier_context = nullptr,
          .codec_i2c_address = board::kCodecAddress,
          .sample_rate = board::kAudioSampleRate,
          .i2c_clock_hz = 100000U,
          // Feed silence for the board amplifier's turn-on interval.
          .amplifier_preroll_ms = 120U,
          .dma_descriptor_count = 6U,
          .dma_frame_count = 240U,
          // Dock revisions route different speaker outputs to the connector.
          .output_channels = 2U,
          .amplifier_active_low = false,
          .probe_before_attach = false,
          .reserve_tx_dma = true,
      }) {}

esp_err_t Es8389AudioSink::Configure(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor) {
    // The ES8389 driver has no PA pin on this board; the Host controls both amplifiers.
    gpio_config_t amplifier{};
    amplifier.pin_bit_mask = BIT64(board::kAudioAmplifierEnable);
    // Input-output, not output only: SilenceForSleep() reads the line back to learn whether
    // the engine had it high, and gpio_get_level() on a pin without its input buffer enabled
    // reads 0 — which for an active-high enable would make every wake skip the re-raise.
    amplifier.mode = GPIO_MODE_INPUT_OUTPUT;
    amplifier.pull_up_en = GPIO_PULLUP_DISABLE;
    amplifier.pull_down_en = GPIO_PULLDOWN_DISABLE;
    ESP_RETURN_ON_ERROR(gpio_set_level(board::kAudioAmplifierEnable, 0), "candis_audio", "preset amplifier enable");
    ESP_RETURN_ON_ERROR(gpio_config(&amplifier), "candis_audio", "configure amplifier enable");
    // Set the output latch and direction first, then release any hold left by
    // a software restart. The enable line remains low throughout boot.
    ESP_RETURN_ON_ERROR(gpio_hold_dis(board::kAudioAmplifierEnable), "candis_audio", "release amplifier pad hold");
    if (g_sink == nullptr) {
        // Local control and OTA can request a software restart outside the power menu.
        // The menu also mutes at selection time, before Guest teardown has begun.
        const esp_err_t hook = esp_register_shutdown_handler([] {
            if (g_sink != nullptr) {
                g_sink->HoldAmplifiersOff();
            }
        });
        if (hook != ESP_OK) {
            ESP_LOGW("candis_audio", "cannot register restart mute: %s", esp_err_to_name(hook));
        }
    }
    g_sink = this;
    return audio::I2sCodecAudioSink::Configure(bus, executor);
}

esp_err_t Es8389AudioSink::AmplifierRequest(void*, bool enabled) {
    // The engine's wish, from its Start/Shutdown/Initialize paths. The GPIO follows it
    // only while the board is not muting for a sleep cycle.
    if (g_sink == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return g_sink->ApplyAmplifier(AmplifierWish::kEngine, enabled);
}

esp_err_t Es8389AudioSink::ApplyAmplifier(AmplifierWish who, bool value) {
    // One lock covers "record the wish, compute the level, write the pin". Two separate
    // atomics left a window: the board could compute on=true, the audio task could run
    // Shutdown() and report false, and the board's stale computation would then raise the
    // amplifier over an output the engine had just closed.
    portMUX_TYPE* lock = &amplifier_lock_;
    if (xTaskGetCurrentTaskHandle() == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    taskENTER_CRITICAL(lock);
    if (who == AmplifierWish::kEngine) {
        engine_wants_amp_ = value;
    } else {
        sleep_muted_ = value;
    }
    const bool on = engine_wants_amp_ && !sleep_muted_;
    const int level = on != Config().amplifier_active_low ? 1 : 0;
    const esp_err_t status = gpio_set_level(board::kAudioAmplifierEnable, level);
    taskEXIT_CRITICAL(lock);
    return status;
}

void Es8389AudioSink::SilenceForSleep() {
    // The shared engine keeps streaming silence for a grace period after the App is
    // suspended, and a looping voice keeps the output up for good; either way the
    // amplifiers stay biased through the standby. Only the mute flag and the GPIO are
    // touched: I2S and the codec belong to the audio task, which may be in a write. The
    // engine's own Shutdown still reports its (now false) wish through the setter, so a
    // long standby that ends with the codec shut down leaves nothing to re-raise.
    (void)ApplyAmplifier(AmplifierWish::kBoard, true);
}

void Es8389AudioSink::RestoreAfterSleep() {
    // Same path for a normal wake and for a refused sleep: the mute goes, and the line
    // returns to exactly what the engine wants now — not what it wanted before.
    (void)ApplyAmplifier(AmplifierWish::kBoard, false);
}

void Es8389AudioSink::HoldAmplifiersOff() {
    const esp_err_t mute = ApplyAmplifier(AmplifierWish::kBoard, true);
    const esp_err_t hold = mute == ESP_OK ? gpio_hold_en(board::kAudioAmplifierEnable) : mute;
    const int level = gpio_get_level(board::kAudioAmplifierEnable);
    if (hold != ESP_OK || level != 0) {
        ESP_LOGE("candis_audio", "shutdown amplifier mute failed: %s, enable=%d", esp_err_to_name(hold), level);
    } else {
        ESP_LOGI("candis_audio", "shutdown: amplifier enable held low");
    }
}

const audio_codec_if_t* Es8389AudioSink::CreateCodec(const audio_codec_ctrl_if_t* control,
                                                     const audio_codec_gpio_if_t* gpio) {
    es8389_codec_cfg_t config{};
    config.ctrl_if = control;
    config.gpio_if = gpio;
    config.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    // The amplifier is switched by the sink through its own GPIO.
    config.pa_pin = -1;
    config.pa_reverted = false;
    // The ESP is the I2S master and supplies a 256 x fs master clock.
    config.master_mode = false;
    config.use_mclk = true;
    config.digital_mic = false;
    config.invert_mclk = false;
    config.invert_sclk = false;
    // The amplifier has fixed hardware gain.
    config.hw_gain = {.pa_voltage = 3.3F, .codec_dac_voltage = 3.3F, .pa_gain = 0.0F};
    config.no_dac_ref = true;
    config.mclk_div = 256U;
    return es8389_codec_new(&config);
}

}  // namespace micropixel::platform::candis
