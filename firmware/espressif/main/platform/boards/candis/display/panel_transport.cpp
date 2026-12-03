#include "platform/boards/candis/display/panel_transport.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstring>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_commands.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/gpio/gpio_isr_service.hpp"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_panel";
constexpr int kLastColumn = static_cast<int>(board::kDisplayWidth) - 1;
constexpr int kLastRow = static_cast<int>(board::kDisplayHeight) - 1;
constexpr uint32_t kFrameBytes =
    static_cast<uint32_t>(board::kDisplayWidth) * static_cast<uint32_t>(board::kDisplayHeight) * 2U;
constexpr int kUiStripRows = 32;
static_assert(static_cast<size_t>(board::kDisplayWidth) * kUiStripRows * 2U < 32768U);
constexpr uint8_t kPixelFormatRgb565 = 0x55U;
constexpr uint8_t kBrightnessModeNormal = 0x20U;
constexpr uint8_t kTearingVBlankOnly = 0x00U;
constexpr uint8_t kRowOrder = 0x80U;
constexpr uint8_t kInitialBrightnessLevel = 128U;
constexpr uint8_t kPanelAddress = 0x02U;
constexpr uint8_t kPanelQuadData = 0x32U;
constexpr uint32_t kTransferTimeoutMs = 100U;
constexpr uint32_t kSleepSettleMs = 120U;
constexpr uint32_t kFrameUs = 1'000'000U / board::kDisplayRefreshRateHz;
constexpr uint16_t kBusOpenStackBytes = 6144U;
// The tearing edge is stamped after it happened and the first strip needs a moment to
// reach the bus. A window may start without a wait only while the scan is at least this
// far above its first row.
constexpr uint32_t kBeamMarginUs = 400U;

// Hands the result of the bus helper task back to the task that brought up the panel.
struct BusOpening final {
    PanelTransport* transport;
    SemaphoreHandle_t done;
    esp_err_t status;
};

// The controller addresses columns and rows inclusively.
constexpr uint8_t kFullScreenRange[] = {0x00U, 0x00U, 0x01U, 0xdfU};

void Delay(uint32_t milliseconds) { vTaskDelay(pdMS_TO_TICKS(milliseconds) + 1U); }

bool Take(SemaphoreHandle_t semaphore) {
    return semaphore != nullptr && xSemaphoreTake(semaphore, portMAX_DELAY) == pdTRUE;
}

// MADCTL mirrors the rows, so the scan meets GRAM row y as line (height - 1 - y).
// Tearing output starts with the vblank: the scan really arrives a little later.
constexpr uint32_t ScanArrivalUs(int row) {
    return static_cast<uint32_t>(board::kDisplayHeight - 1 - row) * kFrameUs /
           static_cast<uint32_t>(board::kDisplayHeight);
}

}  // namespace

PanelTransport::~PanelTransport() {
    if (tearing_handler_ready_) {
        (void)gpio_isr_handler_remove(board::kDisplayTearing);
    }
    if (io_ != nullptr) {
        (void)esp_lcd_panel_io_del(io_);
        io_ = nullptr;
    }
    if (bus_ready_) {
        (void)spi_bus_free(board::kDisplaySpiHost);
        bus_ready_ = false;
    }
    for (uint8_t* strip : dma_strips_) {
        heap_caps_free(strip);
    }
    for (const SemaphoreHandle_t semaphore : {lock_, tearing_, transferred_}) {
        if (semaphore != nullptr) {
            vSemaphoreDelete(semaphore);
        }
    }
}

esp_err_t PanelTransport::Command(uint8_t command, const uint8_t* data, size_t size) const {
    return esp_lcd_panel_io_tx_param(io_, (kPanelAddress << 24) | (command << 8), data, size);
}

void IRAM_ATTR PanelTransport::OnTearingEdge(void* argument) {
    auto& transport = *static_cast<PanelTransport*>(argument);
    const uint32_t now = static_cast<uint32_t>(esp_timer_get_time());
    const uint32_t previous = transport.tearing_edge_us_.load(std::memory_order_relaxed);
    transport.tearing_period_us_.store(now - previous, std::memory_order_relaxed);
    transport.tearing_edge_us_.store(now, std::memory_order_relaxed);
    transport.tearing_seen_.store(true, std::memory_order_relaxed);
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(transport.tearing_, &wake);
    if (wake == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

bool IRAM_ATTR PanelTransport::OnColorDone(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t*, void* user_ctx) {
    auto& transport = *static_cast<PanelTransport*>(user_ctx);
    // Finish notifying the adapter before releasing the transport to its caller.
    const bool adapter_wake = transport.notify_adapter_.load(std::memory_order_acquire) &&
                              transport.display_ != nullptr &&
                              esp_lv_adapter_display_notify_color_trans_done_from_isr(transport.display_);
    // The semaphore publishes the timestamp to the task that drains this transfer.
    transport.transfer_end_us_ = esp_timer_get_time();
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(transport.transferred_, &wake);
    const bool should_yield = wake == pdTRUE || adapter_wake;
    // The SPI panel callback discards the return value. Wake the strip sender
    // at ISR exit so it can queue the next strip without waiting for a tick.
    if (should_yield) {
        portYIELD_FROM_ISR();
    }
    return should_yield;
}

esp_err_t PanelTransport::OpenBus() {
    // The startup window can come directly from the PSRAM shadow. Runtime
    // scanout uses internal DMA strips while the next frame is being rendered.
    spi_bus_config_t bus{};
    bus.sclk_io_num = board::kDisplayClock;
    bus.data0_io_num = board::kDisplayData0;
    bus.data1_io_num = board::kDisplayData1;
    bus.data2_io_num = board::kDisplayData2;
    bus.data3_io_num = board::kDisplayData3;
    bus.data4_io_num = GPIO_NUM_NC;
    bus.data5_io_num = GPIO_NUM_NC;
    bus.data6_io_num = GPIO_NUM_NC;
    bus.data7_io_num = GPIO_NUM_NC;
    bus.max_transfer_sz = static_cast<int32_t>(kFrameBytes);
    const esp_err_t status = spi_bus_initialize(board::kDisplaySpiHost, &bus, SPI_DMA_CH_AUTO);
    if (status != ESP_OK) {
        return status;
    }
    bus_ready_ = true;

    esp_lcd_panel_io_spi_config_t io{};
    io.cs_gpio_num = board::kDisplayChipSelect;
    io.dc_gpio_num = GPIO_NUM_NC;
    io.pclk_hz = board::kDisplayClockHz;
    io.trans_queue_depth = 1U;
    io.lcd_cmd_bits = 32;
    io.lcd_param_bits = 8;
    io.flags.quad_mode = true;
    io.flags.psram_dma_direct = true;
    return esp_lcd_new_panel_io_spi(static_cast<esp_lcd_spi_bus_handle_t>(board::kDisplaySpiHost), &io, &io_);
}

void PanelTransport::OpenBusEntry(void* argument) {
    auto& opening = *static_cast<BusOpening*>(argument);
    opening.status = opening.transport->OpenBus();
    (void)xSemaphoreGive(opening.done);
    vTaskDelete(nullptr);
}

esp_err_t PanelTransport::Initialize() {
    if (io_ != nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    lock_ = xSemaphoreCreateMutex();
    tearing_ = xSemaphoreCreateBinary();
    transferred_ = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(lock_ != nullptr && tearing_ != nullptr && transferred_ != nullptr, ESP_ERR_NO_MEM, kTag,
                        "allocate panel synchronization objects");

    for (const int rows : {kUiStripRows, kUiStripRows / 2}) {
        const size_t bytes = static_cast<size_t>(board::kDisplayWidth) * static_cast<size_t>(rows) * 2U;
        for (uint8_t*& strip : dma_strips_) {
            strip = static_cast<uint8_t*>(heap_caps_aligned_alloc(64U, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
        }
        if (dma_strips_[0] != nullptr && dma_strips_[1] != nullptr) {
            ui_strip_rows_ = rows;
            break;
        }
        for (uint8_t*& strip : dma_strips_) {
            heap_caps_free(strip);
            strip = nullptr;
        }
    }
    ESP_RETURN_ON_FALSE(ui_strip_rows_ != 0, ESP_ERR_NO_MEM, kTag, "allocate panel DMA strips");

    // The SPI interrupt is bound to the core that opens the bus. Opening it on the
    // scanout core puts the completion of every strip next to the task that sends the
    // next one; a helper task does it because the caller brings up the rest of the
    // display on core 0.
    esp_err_t opened = ESP_FAIL;
    SemaphoreHandle_t opened_signal = xSemaphoreCreateBinary();
    BusOpening opening{.transport = this, .done = opened_signal, .status = ESP_FAIL};
    if (opened_signal != nullptr &&
        xTaskCreatePinnedToCore(OpenBusEntry, "candis_bus_open", kBusOpenStackBytes, &opening,
                                task_policy::kHostPriority, nullptr, kScanoutCore) == pdPASS) {
        (void)xSemaphoreTake(opened_signal, portMAX_DELAY);
        opened = opening.status;
    } else {
        opened = OpenBus();
    }
    if (opened_signal != nullptr) {
        vSemaphoreDelete(opened_signal);
    }
    ESP_RETURN_ON_ERROR(opened, kTag, "open QSPI bus");

    // RST has an external pull-down: drive the inactive level before enabling the output.
    ESP_RETURN_ON_ERROR(gpio_set_level(board::kDisplayReset, 0), kTag, "preset panel reset");
    gpio_config_t reset{};
    reset.pin_bit_mask = BIT64(board::kDisplayReset);
    reset.mode = GPIO_MODE_OUTPUT;
    ESP_RETURN_ON_ERROR(gpio_config(&reset), kTag, "configure panel reset");
    Delay(10U);
    ESP_RETURN_ON_ERROR(gpio_set_level(board::kDisplayReset, 1), kTag, "release panel reset");
    Delay(150U);

    // Power-up sequence of the AM214Q480480LK2 module. Display scanout stays off so the
    // first frame reaches the GRAM before anything is shown. The same parameter block is
    // re-applied on every wake: SLPIN/SLPOUT clears it.
    brightness_ = kInitialBrightnessLevel;
    ESP_RETURN_ON_ERROR(ApplyPanelParameters(), kTag, "apply panel parameters");

    gpio_config_t tearing{};
    tearing.pin_bit_mask = BIT64(board::kDisplayTearing);
    tearing.mode = GPIO_MODE_INPUT;
    tearing.intr_type = GPIO_INTR_POSEDGE;
    ESP_RETURN_ON_ERROR(gpio_config(&tearing), kTag, "configure tearing input");
    ESP_RETURN_ON_ERROR(gpio::EnsureIsrServiceInstalled(), kTag, "install GPIO interrupt service");
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(board::kDisplayTearing, OnTearingEdge, this), kTag, "hook tearing edge");
    tearing_handler_ready_ = true;

    ESP_LOGI(kTag, "ST7801N ready: %" PRIu32 "x%" PRIu32 " QSPI at %" PRIu32 " Hz, TE on GPIO%d, DMA strips of %d rows",
             static_cast<uint32_t>(board::kDisplayWidth), static_cast<uint32_t>(board::kDisplayHeight),
             board::kDisplayClockHz, static_cast<int>(board::kDisplayTearing), ui_strip_rows_);
    return ESP_OK;
}

esp_err_t PanelTransport::ApplyPanelParameters() {
    // The AM214Q480480LK2 power-up sequence. Called once at bring-up and again after every
    // SLPIN/SLPOUT, because this controller drops these operating parameters on sleep: the
    // row order and pixel format are what make the QSPI pixel stream readable, and without
    // them the panel shows the right layout smeared into colour fringes.
    const uint8_t default_row_order = 0x00U;
    ESP_RETURN_ON_ERROR(Command(LCD_CMD_MADCTL, &default_row_order, 1U), kTag, "set default row order");
    ESP_RETURN_ON_ERROR(Command(LCD_CMD_COLMOD, &kPixelFormatRgb565, 1U), kTag, "set RGB565");
    ESP_RETURN_ON_ERROR(Command(LCD_CMD_SLPOUT), kTag, "wake ST7801N");
    Delay(200U);
    ESP_RETURN_ON_ERROR(Command(LCD_CMD_CASET, kFullScreenRange, sizeof(kFullScreenRange)), kTag, "set columns");
    ESP_RETURN_ON_ERROR(Command(LCD_CMD_RASET, kFullScreenRange, sizeof(kFullScreenRange)), kTag, "set rows");
    ESP_RETURN_ON_ERROR(Command(0x51U, &brightness_, 1U), kTag, "set brightness");
    ESP_RETURN_ON_ERROR(Command(0x53U, &kBrightnessModeNormal, 1U), kTag, "select normal brightness mode");
    ESP_RETURN_ON_ERROR(Command(LCD_CMD_COLMOD, &kPixelFormatRgb565, 1U), kTag, "set RGB565");
    Delay(10U);
    ESP_RETURN_ON_ERROR(Command(LCD_CMD_TEON, &kTearingVBlankOnly, 1U), kTag, "enable tearing output");
    Delay(10U);
    return Command(LCD_CMD_MADCTL, &kRowOrder, 1U);
}

esp_err_t PanelTransport::BindDisplay(lv_display_t* display) {
    ESP_RETURN_ON_FALSE(io_ != nullptr && display != nullptr && !transfer_hooked_, ESP_ERR_INVALID_STATE, kTag,
                        "bind display");
    display_ = display;
    esp_lcd_panel_io_callbacks_t callbacks{};
    callbacks.on_color_trans_done = OnColorDone;
    const esp_err_t status = esp_lcd_panel_io_register_event_callbacks(io_, &callbacks, this);
    transfer_hooked_ = status == ESP_OK;
    return status;
}

void PanelTransport::TakeStats(PanelStats& stats) {
    if (!Take(lock_)) {
        stats = {};
        return;
    }
    stats = stats_;
    stats_ = {};
    (void)xSemaphoreGive(lock_);
}

bool PanelTransport::WaitTearingEdge() {
    const int64_t started_us = esp_timer_get_time();
    // An edge signalled before this frame was ready belongs to the previous frame.
    while (xSemaphoreTake(tearing_, 0) == pdTRUE) {
    }
    const bool edged = xSemaphoreTake(tearing_, pdMS_TO_TICKS(kTearingTimeoutMs) + 1U) == pdTRUE;
    const int64_t completed_us = esp_timer_get_time();
    if (edged) {
        ++stats_.tearing_edges;
        RecordTearingPeriod();
    }
    stats_.tearing_wait_us += static_cast<uint64_t>(completed_us - started_us);
    ++stats_.frame_syncs;
    if (!edged) {
        // The panel is not producing TE (asleep or misconfigured); never block on it.
        ++stats_.tearing_timeouts;
    }
    return edged;
}

void PanelTransport::RecordTearingPeriod() {
    const uint32_t period = tearing_period_us_.load(std::memory_order_relaxed);
    // Only two consecutive edges measure the panel; the first after a pause is skipped.
    if (period < kFrameUs / 2U || period > kFrameUs * 2U) {
        return;
    }
    const uint32_t deviation = period > kFrameUs ? period - kFrameUs : kFrameUs - period;
    stats_.max_te_period_deviation_us = std::max(stats_.max_te_period_deviation_us, deviation);
}

bool PanelTransport::StartOnRecentEdge(int y2) {
    if (!tearing_seen_.load(std::memory_order_relaxed)) {
        return false;
    }
    const uint32_t age = static_cast<uint32_t>(esp_timer_get_time()) - tearing_edge_us_.load(std::memory_order_relaxed);
    const uint32_t headroom = ScanArrivalUs(y2 - 1);
    if (age >= headroom || headroom - age < kBeamMarginUs) {
        return false;
    }
    // The edge just used must not pass for a fresh one in a later window.
    while (xSemaphoreTake(tearing_, 0) == pdTRUE) {
    }
    ++stats_.tearing_edges;
    ++stats_.frame_syncs;
    ++stats_.early_starts;
    RecordTearingPeriod();
    return true;
}

esp_err_t PanelTransport::AddressWindow(int x1, int y1, int x2, int y2) {
    const uint8_t columns[]{static_cast<uint8_t>(x1 >> 8), static_cast<uint8_t>(x1),
                            static_cast<uint8_t>((x2 - 1) >> 8), static_cast<uint8_t>(x2 - 1)};
    const uint8_t rows[]{static_cast<uint8_t>(y1 >> 8), static_cast<uint8_t>(y1), static_cast<uint8_t>((y2 - 1) >> 8),
                         static_cast<uint8_t>(y2 - 1)};
    ESP_RETURN_ON_ERROR(Command(LCD_CMD_CASET, columns, sizeof(columns)), kTag, "set transfer columns");
    return Command(LCD_CMD_RASET, rows, sizeof(rows));
}

esp_err_t PanelTransport::QueueWindow(int x1, int y1, int x2, int y2, const void* pixels, bool last_window,
                                      bool address) {
    if (address) {
        ESP_RETURN_ON_ERROR(AddressWindow(x1, y1, x2, y2), kTag, "set transfer rows");
    }
    const size_t bytes = static_cast<size_t>(x2 - x1) * static_cast<size_t>(y2 - y1) * 2U;
    notify_adapter_.store(last_window, std::memory_order_release);
    submit_started_us_ = esp_timer_get_time();
    const esp_err_t status =
        esp_lcd_panel_io_tx_color(io_, (kPanelQuadData << 24) | (LCD_CMD_RAMWR << 8), pixels, bytes);
    if (status == ESP_OK) {
        pending_bytes_ = bytes;
    }
    return status;
}

esp_err_t PanelTransport::SendStagedWindow(int x1, int y1, int x2, int y2, const void* pixels, WindowSource source_kind,
                                           bool sync_to_frame, uint32_t source_stride) {
    const bool ui_staged = source_kind == WindowSource::kUiStaged;
    const int strip_rows = ui_strip_rows_;
    const size_t row_bytes = static_cast<size_t>(x2 - x1) * 2U;
    const size_t stride = source_stride == 0U ? row_bytes : source_stride;
    const auto* source = static_cast<const uint8_t*>(pixels);
    window_synced_ = false;
    size_t slot = 0U;
    int bottom = y2;
    int top = std::max(y1, bottom - strip_rows);
    const auto stage = [&] {
        const auto* input = source + static_cast<size_t>(top - y1) * stride;
        auto* strip = dma_strips_[slot];
        if (stride == row_bytes) {
            std::memcpy(strip, input, static_cast<size_t>(bottom - top) * row_bytes);
        } else {
            for (int row = top; row < bottom; ++row) {
                std::memcpy(strip, input, row_bytes);
                input += stride;
                strip += row_bytes;
            }
        }
    };
    // MADCTL reverses the panel row order, so the scan meets the lowest rows first.
    // Send the bottom strip first and stage the next strip while the panel still owns
    // the other buffer.
    stage();
    // The address does not depend on the tearing edge. Sending it before the wait
    // leaves only the colour data to start once the edge is there.
    esp_err_t status = AddressWindow(x1, top, x2, bottom);
    bool early_start = false;
    if (status == ESP_OK && sync_to_frame) {
        early_start = StartOnRecentEdge(y2);
        window_synced_ = early_start || WaitTearingEdge();
        if (window_synced_) {
            window_edge_us_ = tearing_edge_us_.load(std::memory_order_relaxed);
        }
    }
    int64_t first_submit_us = 0;
    uint64_t gap_total_us = 0U;
    uint32_t gap_count = 0U;
    uint32_t max_gap_us = 0U;
    for (bool first = true; status == ESP_OK;) {
        ESP_RETURN_ON_ERROR(WaitForTransfer(), kTag, "finish previous panel strip");
        // A short strip can complete before this task runs again, so keep the end of
        // the previous one before the next queue lets the ISR overwrite it.
        const int64_t previous_end_us = transfer_end_us_;
        // LVGL already released its draw buffer after writing the live UI shadow.
        // The first strip was addressed above; a later one only after the bus is free.
        status = QueueWindow(x1, top, x2, bottom, dma_strips_[slot], !ui_staged && top == y1, !first);
        if (status != ESP_OK) {
            break;
        }
        if (first) {
            first = false;
            first_submit_us = submit_started_us_;
        } else {
            const uint32_t gap_us = static_cast<uint32_t>(submit_started_us_ - previous_end_us);
            gap_total_us += gap_us;
            ++gap_count;
            max_gap_us = std::max(max_gap_us, gap_us);
        }
        if (top == y1) {
            break;
        }
        bottom = top;
        top = std::max(y1, bottom - strip_rows);
        slot ^= 1U;
        stage();
    }
    if (status == ESP_OK) {
        status = WaitForTransfer();
    }
    if (status == ESP_OK && window_synced_) {
        const uint32_t begin_age = static_cast<uint32_t>(first_submit_us) - window_edge_us_;
        const uint32_t done_age = static_cast<uint32_t>(transfer_end_us_) - window_edge_us_;
        if (ui_staged) {
            ++stats_.ui_te_samples;
            // An early start counts its edge age; only a wait measures the wake-up.
            if (!early_start) {
                stats_.max_ui_te_to_begin_us = std::max(stats_.max_ui_te_to_begin_us, begin_age);
            }
            stats_.max_ui_te_to_done_us = std::max(stats_.max_ui_te_to_done_us, done_age);
        }
        const uint32_t head_arrival = ScanArrivalUs(y2 - 1);
        const uint32_t tail_arrival = ScanArrivalUs(y1);
        stats_.max_head_deficit_us =
            std::max(stats_.max_head_deficit_us, begin_age > head_arrival ? begin_age - head_arrival : 0U);
        stats_.max_tail_deficit_us =
            std::max(stats_.max_tail_deficit_us, done_age > tail_arrival ? done_age - tail_arrival : 0U);
        stats_.max_strip_gap_us = std::max(stats_.max_strip_gap_us, max_gap_us);
        stats_.strip_gap_us += gap_total_us;
        stats_.strip_gaps += gap_count;
    }
    return status;
}

esp_err_t PanelTransport::SubmitWindow(int x1, int y1, int x2, int y2, const void* pixels, FrameSync sync,
                                       WindowSource source, uint32_t source_stride) {
    ESP_RETURN_ON_FALSE(io_ != nullptr && pixels != nullptr && x1 >= 0 && y1 >= 0 && x2 > x1 && y2 > y1 &&
                            x2 <= kLastColumn + 1 && y2 <= kLastRow + 1 && ((x1 | y1 | x2 | y2) & 1) == 0,
                        ESP_ERR_INVALID_ARG, kTag, "window %d,%d-%d,%d", x1, y1, x2, y2);
    const uint32_t row_bytes = static_cast<uint32_t>(x2 - x1) * 2U;
    ESP_RETURN_ON_FALSE(source_stride == 0U || (source != WindowSource::kUiShadow && source_stride >= row_bytes),
                        ESP_ERR_INVALID_ARG, kTag, "invalid panel source stride");
    if (!Take(lock_)) {
        return ESP_FAIL;
    }
    esp_err_t status = sleeping_ ? ESP_ERR_INVALID_STATE : WaitForTransfer();
    if (status == ESP_OK) {
        if (source != WindowSource::kUiShadow) {
            const bool guest_window = source == WindowSource::kGuestFrame;
            const int64_t started_us = esp_timer_get_time();
            status = SendStagedWindow(x1, y1, x2, y2, pixels, source, sync == FrameSync::kTearingEdge && visible_,
                                      source_stride);
            if (guest_window) {
                const uint32_t elapsed_us = static_cast<uint32_t>(esp_timer_get_time() - started_us);
                stats_.max_guest_window_us = std::max(stats_.max_guest_window_us, elapsed_us);
                if (status == ESP_OK && window_synced_) {
                    ++stats_.guest_te_samples;
                    stats_.max_guest_te_to_done_us = std::max(
                        stats_.max_guest_te_to_done_us, static_cast<uint32_t>(transfer_end_us_) - window_edge_us_);
                }
            }
        } else {
            status = QueueWindow(x1, y1, x2, y2, pixels, true, true);
        }
        if (status != ESP_OK) {
            ++stats_.errors;
        }
    }
    (void)xSemaphoreGive(lock_);
    return status;
}

esp_err_t PanelTransport::WaitUntilIdle() {
    if (!Take(lock_)) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t status = WaitForTransfer();
    (void)xSemaphoreGive(lock_);
    return status;
}

esp_err_t PanelTransport::WaitForTransfer() {
    if (pending_bytes_ == 0U) {
        return ESP_OK;
    }
    if (xSemaphoreTake(transferred_, pdMS_TO_TICKS(kTransferTimeoutMs) + 1U) != pdTRUE) {
        ++stats_.errors;
        ESP_LOGW(kTag, "previous window did not complete within %" PRIu32 " ms", kTransferTimeoutMs);
        return ESP_ERR_TIMEOUT;
    }
    const uint32_t elapsed_us = static_cast<uint32_t>(transfer_end_us_ - submit_started_us_);
    ++stats_.transfers;
    stats_.transferred_bytes += pending_bytes_;
    stats_.transfer_us += elapsed_us;
    stats_.max_transfer_us = std::max(stats_.max_transfer_us, elapsed_us);
    pending_bytes_ = 0U;
    return ESP_OK;
}

esp_err_t PanelTransport::SetVisible(bool visible) {
    if (!Take(lock_)) {
        return ESP_FAIL;
    }
    esp_err_t status = ESP_OK;
    if (sleeping_ && visible) {
        status = ESP_ERR_INVALID_STATE;
    } else if (visible_ != visible) {
        status = WaitForTransfer();
        if (status == ESP_OK) {
            status = Command(visible ? LCD_CMD_DISPON : LCD_CMD_DISPOFF);
        }
        if (status == ESP_OK) {
            visible_ = visible;
        }
    }
    (void)xSemaphoreGive(lock_);
    return status;
}

esp_err_t PanelTransport::SetSleeping(bool sleeping) {
    if (!Take(lock_)) {
        return ESP_FAIL;
    }
    esp_err_t status = ESP_OK;
    if (sleeping && !sleeping_) {
        status = WaitForTransfer();
        if (status == ESP_OK) {
            visible_ = false;
            status = Command(LCD_CMD_DISPOFF);
        }
        if (status == ESP_OK) {
            // Recover with SLPOUT even if completion of SLPIN is uncertain.
            sleeping_ = true;
            status = Command(LCD_CMD_SLPIN);
            Delay(kSleepSettleMs);
        }
    } else if (!sleeping && !visible_) {
        if (sleeping_) {
            // SLPIN/SLPOUT resets the panel's operating parameters on this controller. The
            // power-up sequence is what makes the pixel stream readable for the panel, so
            // it is re-applied after every wake; skipping it left MADCTL and COLMOD at
            // their power-on defaults and the whole image arrived smeared and colour-fringed
            // while the framebuffer itself was correct.
            status = ApplyPanelParameters();
            tearing_seen_.store(false, std::memory_order_relaxed);
            window_synced_ = false;
        } else {
            status = WaitForTransfer();
        }
        if (status == ESP_OK) {
            status = Command(LCD_CMD_DISPON);
        }
        if (status == ESP_OK) {
            sleeping_ = false;
            visible_ = true;
        }
    }
    (void)xSemaphoreGive(lock_);
    return status;
}

esp_err_t PanelTransport::SetBrightnessLevel(uint8_t level) {
    if (!Take(lock_)) {
        return ESP_FAIL;
    }
    // tx_param serializes behind colour data that is still in flight.
    const esp_err_t status = sleeping_ ? ESP_OK : Command(0x51U, &level, 1U);
    if (status == ESP_OK) {
        brightness_ = level;
    }
    (void)xSemaphoreGive(lock_);
    return status;
}

}  // namespace micropixel::platform::candis
