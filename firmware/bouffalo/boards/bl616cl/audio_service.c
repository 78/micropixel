// SPDX-License-Identifier: Apache-2.0
#include "audio_service.h"

#include <stdio.h>

#include "FreeRTOS.h"
#include "semphr.h"
#include "shared_i2c.h"
#include "wave_player.h"

static SemaphoreHandle_t audio_init_lock;
static bool audio_initialized;

bool audio_service_init(void) {
    const wave_player_hw_cfg_t hardware = {
        .i2s_dev_name = "i2s0",
        .i2c_dev_name = "i2c0",
        .dma_tx_dev_name = "dma0_ch0",
        .dma_rx_dev_name = "dma0_ch1",
        .playback_backend = WAVE_PLAYER_BACKEND_I2S_CODEC,
        .required_ext_codec_type = AUDIO_CODEC_TYPE_ES8388,
        .playback_task_priority = 5,
        .capture_backend = WAVE_PLAYER_BACKEND_I2S_CODEC,
    };
    bool ready;

    if (!mpx_shared_i2c_init()) {
        return false;
    }
    if (audio_initialized) {
        return true;
    }
    if (audio_init_lock == NULL) {
        audio_init_lock = xSemaphoreCreateMutex();
        if (audio_init_lock == NULL) {
            return false;
        }
    }

    if (xSemaphoreTake(audio_init_lock, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    if (!audio_initialized) {
        audio_initialized = wave_player_init(&hardware) == 0;
        if (!audio_initialized) {
            printf("[audio] shared codec initialization failed\r\n");
        }
    }
    ready = audio_initialized;
    xSemaphoreGive(audio_init_lock);
    return ready;
}

void audio_service_shutdown(void) {
    if (audio_init_lock == NULL) {
        return;
    }
    if (xSemaphoreTake(audio_init_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (audio_initialized) {
        /* The SDK retains its player instance; stop DMA and mute it. */
        (void)wave_player_stop();
        (void)wave_player_set_mute(true);
    }
    xSemaphoreGive(audio_init_lock);
}
