// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"
#include "platform/boards/candis/board_config.hpp"
#include "work/task_policy.hpp"

namespace micropixel::platform::candis {

// When a window is synchronized to the panel frame.
enum class FrameSync : uint8_t {
    // The panel is not scanning out yet, or the window continues the frame that is open.
    kNone,
    kTearingEdge,
};

enum class WindowSource : uint8_t {
    kUiShadow,
    kUiStaged,
    kGuestFrame,
};

// QSPI transport to the ST7801N controller. One colour transfer is in flight at a time;
// pixels handed to SubmitWindow are big-endian RGB565. UI shadow
// pixels stay owned by the panel until completion. Runtime UI and Guest windows use
// internal DMA strips and return once the window finishes.
//
// Each presented window waits for a new tearing edge while the panel is visible.
class PanelTransport final {
   public:
    // Core of the task that streams strips. Its wake-ups chase the panel scan between
    // strips, so nothing may hold them up: core 0 runs the LVGL task, which lock
    // inheritance raises to the scanout priority whenever a touch sample waits for it,
    // below the I2C, audio and network tasks; an equal-priority task there only runs at
    // the next tick, once per strip. Core 1 serves the Guest, and no UI window is
    // submitted while the Guest presents. The bus is opened on this core too, so the
    // transfer-complete interrupt of every strip arrives here as well.
    static constexpr BaseType_t kScanoutCore = task_policy::kGuestCore;

    // Priority a task streams a Guest window at. The staging copy of each strip is too
    // much work to take from the Guest's core, so the presenter streams on core 0; raised
    // above LVGL, I2C and audio for the window, it queues each strip as soon as the
    // previous one has left the bus. Only ESP-IDF's own tasks stay above it.
    static constexpr UBaseType_t kGuestStreamPriority = task_policy::kI2cPriority + 1U;
    static_assert(kGuestStreamPriority < configMAX_PRIORITIES);

    PanelTransport() = default;
    PanelTransport(const PanelTransport&) = delete;
    PanelTransport& operator=(const PanelTransport&) = delete;
    ~PanelTransport();

    [[nodiscard]] esp_err_t Initialize();
    // Call after the LVGL adapter registered the display and before the first transfer:
    // it hooks the DMA completion the adapter installed and forwards it.
    [[nodiscard]] esp_err_t BindDisplay(lv_display_t* display);

    [[nodiscard]] esp_lcd_panel_io_handle_t io() const { return io_; }
    [[nodiscard]] bool visible() const { return visible_; }
    [[nodiscard]] esp_err_t SetVisible(bool visible);
    [[nodiscard]] esp_err_t SetSleeping(bool sleeping);
    // `level` is the value of the controller's 8-bit brightness register (0x51).
    [[nodiscard]] esp_err_t SetBrightnessLevel(uint8_t level);

    // x2 and y2 are exclusive and all four edges must be even. A zero stride
    // denotes packed rows. SRAM-staged windows also accept a wider source stride.
    // A window synchronised to the frame starts on its tearing edge, or at once
    // when an edge has just passed and the scan is still above the window.
    [[nodiscard]] esp_err_t SubmitWindow(int x1, int y1, int x2, int y2, const void* pixels, FrameSync sync,
                                         WindowSource source = WindowSource::kUiShadow, uint32_t source_stride = 0U);
    [[nodiscard]] esp_err_t WaitUntilIdle();

   private:
    static constexpr uint32_t kTearingTimeoutMs = 40U;

    static void IRAM_ATTR OnTearingEdge(void* argument);
    static bool IRAM_ATTR OnColorDone(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t* event,
                                      void* user_ctx);
    static void OpenBusEntry(void* argument);
    [[nodiscard]] esp_err_t Command(uint8_t command, const uint8_t* data = nullptr, size_t size = 0) const;
    // The module's operating-parameter block (row order, pixel format, brightness mode,
    // tearing). Re-applied after every SLPIN/SLPOUT because the controller drops it.
    [[nodiscard]] esp_err_t ApplyPanelParameters();
    // Opens the QSPI bus and the panel IO on the calling core.
    [[nodiscard]] esp_err_t OpenBus();
    // Sets the transfer window of the next colour transfer.
    [[nodiscard]] esp_err_t AddressWindow(int x1, int y1, int x2, int y2);
    // The caller holds lock_.
    void WaitTearingEdge();
    [[nodiscard]] bool StartOnRecentEdge(int y2);
    [[nodiscard]] esp_err_t WaitForTransfer();
    [[nodiscard]] esp_err_t QueueWindow(int x1, int y1, int x2, int y2, const void* pixels, bool last_window,
                                        bool address);
    [[nodiscard]] esp_err_t SendStagedWindow(int x1, int y1, int x2, int y2, const void* pixels,
                                             WindowSource source_kind, bool sync_to_frame, uint32_t source_stride);

    lv_display_t* display_{};
    esp_lcd_panel_io_handle_t io_{};
    SemaphoreHandle_t lock_{};
    SemaphoreHandle_t tearing_{};
    SemaphoreHandle_t transferred_{};
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    std::atomic<uint32_t> tearing_edge_us_{};
    std::atomic<bool> tearing_seen_{};
    std::array<uint8_t*, 2> dma_strips_{};
    int ui_strip_rows_{};
    // Only the last physical transfer completes a logical window for the adapter.
    static_assert(std::atomic<bool>::is_always_lock_free);
    std::atomic<bool> notify_adapter_{};
    // A successful submit owns one completion token, even if the ISR has already run.
    size_t pending_bytes_{};
    bool visible_{};
    bool sleeping_{};
    uint8_t brightness_{};
    bool bus_ready_{};
    bool tearing_handler_ready_{};
    bool transfer_hooked_{};
};

}  // namespace micropixel::platform::candis
