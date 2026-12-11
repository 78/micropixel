// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>

#include "audio_codec_ctrl_if.h"
#include "audio_codec_gpio_if.h"
#include "audio_codec_if.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/audio/i2s_codec_audio_sink.hpp"

namespace micropixel::platform::buses {
class I2cExecutor;
}

namespace micropixel::platform::candis {

// ES8389 playback sink on the Candis wiring. The shared I2sCodecAudioSink owns bus
// serialization, I2S DMA, sample conversion and the codec lifetime; this class only
// creates the codec interface and supplies the pins.
class Es8389AudioSink final : public audio::I2sCodecAudioSink {
   public:
    Es8389AudioSink();

    // Attaches the codec's control bus. Its rail is raised later by the audio engine,
    // so the codec is not probed here.
    [[nodiscard]] esp_err_t Configure(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor);

    // Drops the amplifier enable for a sleep cycle. The shared engine keeps streaming
    // silence for a grace period after the App is suspended, and a looping voice keeps the
    // output up for good; either way the amplifiers stay biased through the standby. Only
    // a mute flag and the GPIO are touched: I2S and the codec object belong to the audio
    // task, which may be in the middle of a write.
    void SilenceForSleep();
    // Lifts the sleep mute again, for a normal wake and for a refused sleep alike. The
    // line goes to whatever the engine wants now; the engine believes the codec is still
    // initialized (it is: the rail was left on) and so never re-runs the Start() that
    // would drive the line, which is why this has to be done for it.
    void RestoreAfterSleep();
    void HoldAmplifiersOff();

   protected:
    [[nodiscard]] const audio_codec_if_t* CreateCodec(const audio_codec_ctrl_if_t* control,
                                                      const audio_codec_gpio_if_t* gpio) override;

   private:
    // Which side's wish an ApplyAmplifier() call is updating.
    enum class AmplifierWish : uint8_t { kEngine, kBoard };
    // The shared sink's amplifier setter: records the engine's wish, then applies it.
    static esp_err_t AmplifierRequest(void* context, bool enabled);
    // Records one side's wish and drives the line from both, under one lock.
    [[nodiscard]] esp_err_t ApplyAmplifier(AmplifierWish who, bool value);

    // The engine's current wish for the amplifier enable.
    bool engine_wants_amp_{false};
    // Set for a sleep cycle; the line stays low regardless of the wish while it is.
    bool sleep_muted_{false};
    // Serialises the two flags with the pin write.
    portMUX_TYPE amplifier_lock_ = portMUX_INITIALIZER_UNLOCKED;
};

}  // namespace micropixel::platform::candis
