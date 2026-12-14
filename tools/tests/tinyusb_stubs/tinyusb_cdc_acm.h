// SPDX-License-Identifier: Apache-2.0
#pragma once

// Host-test stand-in for the TinyUSB CDC ACM driver. The endpoint keeps the bytes that
// arrived before the transport looked at them, the way the driver's RX FIFO does, and
// records what the transport queued for the host.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>

#include "esp_err.h"

typedef enum { TINYUSB_CDC_ACM_0 = 0x0, TINYUSB_CDC_ACM_1, TINYUSB_CDC_ACM_MAX } tinyusb_cdcacm_itf_t;

typedef struct {
    uint32_t bit_rate;
    uint8_t stop_bits;
    uint8_t parity;
    uint8_t data_bits;
} cdc_line_coding_t;

typedef struct {
    char wanted_char;
} cdcacm_event_rx_wanted_char_data_t;

typedef struct {
    bool dtr;
    bool rts;
} cdcacm_event_line_state_changed_data_t;

typedef struct {
    cdc_line_coding_t const* p_line_coding;
} cdcacm_event_line_coding_changed_data_t;

typedef enum {
    CDC_EVENT_RX,
    CDC_EVENT_RX_WANTED_CHAR,
    CDC_EVENT_LINE_STATE_CHANGED,
    CDC_EVENT_LINE_CODING_CHANGED
} cdcacm_event_type_t;

typedef struct {
    cdcacm_event_type_t type;
    union {
        cdcacm_event_rx_wanted_char_data_t rx_wanted_char_data;
        cdcacm_event_line_state_changed_data_t line_state_changed_data;
        cdcacm_event_line_coding_changed_data_t line_coding_changed_data;
    };
} cdcacm_event_t;

typedef void (*tusb_cdcacm_callback_t)(int itf, cdcacm_event_t* event);

typedef struct {
    tinyusb_cdcacm_itf_t cdc_port;
    tusb_cdcacm_callback_t callback_rx;
    tusb_cdcacm_callback_t callback_rx_wanted_char;
    tusb_cdcacm_callback_t callback_line_state_changed;
    tusb_cdcacm_callback_t callback_line_coding_changed;
} tinyusb_config_cdcacm_t;

struct MicropixelTestCdcEndpoint final {
    std::mutex mutex;
    std::deque<uint8_t> rx;
    std::string tx;
    tusb_cdcacm_callback_t rx_callback{};
    bool initialized{true};
};

inline MicropixelTestCdcEndpoint& MicropixelTestCdc() {
    static MicropixelTestCdcEndpoint endpoint;
    return endpoint;
}

inline void MicropixelTestCdcReset() {
    auto& endpoint = MicropixelTestCdc();
    std::lock_guard lock(endpoint.mutex);
    endpoint.rx.clear();
    endpoint.tx.clear();
    endpoint.rx_callback = nullptr;
}

// Bytes the host sent before anything read them.
inline void MicropixelTestCdcSeedRx(std::string_view bytes) {
    auto& endpoint = MicropixelTestCdc();
    std::lock_guard lock(endpoint.mutex);
    endpoint.rx.insert(endpoint.rx.end(), bytes.begin(), bytes.end());
}

inline bool MicropixelTestCdcDeliverRx(std::string_view bytes) {
    auto& endpoint = MicropixelTestCdc();
    tusb_cdcacm_callback_t callback;
    {
        std::lock_guard lock(endpoint.mutex);
        endpoint.rx.insert(endpoint.rx.end(), bytes.begin(), bytes.end());
        callback = endpoint.rx_callback;
    }
    if (callback == nullptr) {
        return false;
    }
    cdcacm_event_t event{};
    event.type = CDC_EVENT_RX;
    callback(TINYUSB_CDC_ACM_0, &event);
    return true;
}

inline std::string MicropixelTestCdcTakeTx() {
    auto& endpoint = MicropixelTestCdc();
    std::lock_guard lock(endpoint.mutex);
    std::string queued;
    queued.swap(endpoint.tx);
    return queued;
}

inline bool tinyusb_cdcacm_initialized(tinyusb_cdcacm_itf_t) {
    auto& endpoint = MicropixelTestCdc();
    std::lock_guard lock(endpoint.mutex);
    return endpoint.initialized;
}

inline esp_err_t tinyusb_cdcacm_register_callback(tinyusb_cdcacm_itf_t, cdcacm_event_type_t event_type,
                                                  tusb_cdcacm_callback_t callback) {
    if (event_type != CDC_EVENT_RX) {
        return ESP_ERR_INVALID_ARG;
    }
    auto& endpoint = MicropixelTestCdc();
    std::lock_guard lock(endpoint.mutex);
    endpoint.rx_callback = callback;
    return ESP_OK;
}

inline esp_err_t tinyusb_cdcacm_read(tinyusb_cdcacm_itf_t, uint8_t* out_buf, size_t out_buf_sz, size_t* rx_data_size) {
    auto& endpoint = MicropixelTestCdc();
    std::lock_guard lock(endpoint.mutex);
    size_t copied = 0U;
    while (copied < out_buf_sz && !endpoint.rx.empty()) {
        out_buf[copied++] = endpoint.rx.front();
        endpoint.rx.pop_front();
    }
    *rx_data_size = copied;
    return ESP_OK;
}

inline size_t tinyusb_cdcacm_write_queue(tinyusb_cdcacm_itf_t, const uint8_t* in_buf, size_t in_size) {
    auto& endpoint = MicropixelTestCdc();
    std::lock_guard lock(endpoint.mutex);
    endpoint.tx.append(reinterpret_cast<const char*>(in_buf), in_size);
    return in_size;
}

inline esp_err_t tinyusb_cdcacm_write_flush(tinyusb_cdcacm_itf_t, uint32_t) { return ESP_OK; }
