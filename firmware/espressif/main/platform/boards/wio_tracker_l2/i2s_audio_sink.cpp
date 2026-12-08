// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#include "platform/boards/wio_tracker_l2/i2s_audio_sink.hpp"

#include "esp_codec_dev_defaults.h"
#include "platform/boards/wio_tracker_l2/board_config.hpp"
#include "platform/boards/wio_tracker_l2/board_hardware.hpp"
#include "platform/buses/i2c_executor.hpp"

namespace micropixel::platform::wio_tracker_l2 {

I2sAudioSink::I2sAudioSink(BoardHardware& hardware)
    : hardware_(hardware),
      sink_(
          {
              .name = "WIO L2 ES8311/I2S",
              .log_tag = "wio_l2_audio",
              .i2c_port = I2C_NUM_0,
              .i2s_port = I2S_NUM_0,
              .master_clock = board::kAudioMclk,
              .bit_clock = board::kAudioBclk,
              .word_select = board::kAudioWordSelect,
              .data_out = board::kAudioDataOut,
              .amplifier_enable = GPIO_NUM_NC,  // the PA hangs on the expander
              .amplifier_setter = SetAmplifier,
              .amplifier_context = this,
              .codec_i2c_address = board::kEs8311Address,
              .sample_rate = board::kAudioSampleRate,
              .i2c_clock_hz = board::kControlI2cClockHz,
              .amplifier_preroll_ms = 24U,
              .dma_descriptor_count = 6U,
              .dma_frame_count = 240U,
              .amplifier_active_low = false,
              .probe_before_attach = true,
          },
          {.amplifier_voltage = 3.3F, .codec_dac_voltage = 3.3F}) {}

esp_err_t I2sAudioSink::Configure(i2c_master_bus_handle_t bus, buses::I2cExecutor& executor) {
    executor_ = &executor;
    return sink_.Configure(bus, executor);
}

esp_err_t I2sAudioSink::SetAmplifier(void* context, bool enabled) {
    auto* sink = static_cast<I2sAudioSink*>(context);
    if (sink == nullptr || sink->executor_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    return sink->hardware_.SetAmplifier(enabled, *sink->executor_);
}

}  // namespace micropixel::platform::wio_tracker_l2
