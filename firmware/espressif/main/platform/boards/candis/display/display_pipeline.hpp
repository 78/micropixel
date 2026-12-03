#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "esp_lcd_panel_interface.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "platform/boards/candis/board_config.hpp"
#include "platform/boards/candis/display/panel_transport.hpp"
#include "platform/lvgl/display/display_pipeline.hpp"
#include "platform/lvgl/display/ppa_srm_blitter.hpp"
#include "platform/lvgl/display/screen_capture.hpp"

namespace micropixel::platform::candis {

struct PanelHandle final {
    esp_lcd_panel_t base{};
    class CandisDisplayPipeline* owner{};
};

// Render and present timing of the system UI path, accumulated between log lines.
struct RefreshStats final {
    uint32_t frames{};
    uint32_t intervals{};
    uint32_t flushes{};
    uint32_t compacted{};
    uint32_t slow_frames{};
    uint32_t failed_frames{};
    uint64_t interval_us{};
    uint64_t render_us{};
    uint64_t lvgl_us{};
    uint64_t stage_us{};
    uint32_t max_interval_us{};
    uint32_t max_render_us{};
    uint64_t pixels{};
};

// LVGL presentation boundary of the Candis panel.
//
// Byte order: LVGL renders RGB565. The flush callback has the PPA swap the bytes of each
// damaged area while it copies the area into a wire shadow, a full frame kept in the
// controller's wire order. Guest frames arrive already swapped from the presenter.
// The initial frame can be sent directly from the UI shadow. Runtime UI and Guest
// frames pass through the panel's internal DMA buffers.
//
// Refresh: the areas of one or more LVGL refreshes are accumulated into a damage
// rectangle. When the panel task is free, the live and scanout shadows swap and
// the task sends that rectangle on a tearing edge.
//
// Buffer lifetime: the panel task owns its snapshot until transmission completes.
// LVGL can complete each flush after staging its pixels in the live shadow and
// continue updating that shadow while the panel reads the snapshot.
class CandisDisplayPipeline final : public lvgl::DisplayPipeline {
   public:
    CandisDisplayPipeline(PanelTransport& transport, uint32_t width, uint32_t height);
    CandisDisplayPipeline(const CandisDisplayPipeline&) = delete;
    CandisDisplayPipeline& operator=(const CandisDisplayPipeline&) = delete;
    ~CandisDisplayPipeline() override;

    [[nodiscard]] esp_err_t InitializePanel();
    // Installs the flush callback and the panel window alignment after the LVGL adapter
    // registered `display`.
    [[nodiscard]] esp_err_t BindLvgl(lv_display_t* display);

    [[nodiscard]] lvgl::DisplayGeometry Geometry() const override { return geometry_; }
    [[nodiscard]] lvgl::DisplayCapabilities Capabilities() const override;
    [[nodiscard]] lvgl::DirectFramebufferAccess* DirectFramebuffers() override { return nullptr; }
    [[nodiscard]] lvgl::DirectScanoutProfile DirectScanout() const override;
    [[nodiscard]] esp_err_t Suspend() override;
    [[nodiscard]] esp_err_t Resume() override;
    [[nodiscard]] esp_err_t SetBrightness(uint32_t per_ten_thousand) override;

    [[nodiscard]] lv_display_t* display() const { return display_; }
    // draw_bitmap is the presenter's direct blit entry; pixels are already in wire order.
    [[nodiscard]] esp_lcd_panel_handle_t panel() { return &panel_.base; }
    [[nodiscard]] esp_lcd_panel_io_handle_t panel_io() const { return transport_.io(); }
    // Called once under the LVGL lock, before the worker starts.
    [[nodiscard]] esp_err_t ShowStartupFrameLocked();
    // Start asynchronous submission after the initial frame is on the panel.
    [[nodiscard]] esp_err_t StartUiSubmissionLocked();

    // Hands out the on-panel system UI frame in canonical RGB565. The buffer is borrowed
    // from the scanout stage pool and returned before this returns.
    // Returns false when no stage is free or the display has not shown a frame yet.
    [[nodiscard]] bool CaptureCanonical(bool (*capture)(void* context, const lvgl::DisplayCaptureSource& source),
                                        void* context);

    // BLIT pixels (wire order, packed) into the window, gated on the panel frame unless the
    // panel is dark. The presenter calls this through the LVGL adapter's dummy-draw blit.
    [[nodiscard]] esp_err_t Blit(int x1, int y1, int x2, int y2, const void* pixels);

   private:
    static constexpr uint32_t kShadowAlignment = 128U;
    static constexpr uint32_t kStatsFrames = 120U;
    static constexpr uint32_t kBlitStatsWindows = 120U;
    static constexpr uint32_t kSlowFrameUs = 33333U;
    // A longer pause between frames starts a new measurement session.
    static constexpr int64_t kSessionGapUs = 500000;

    struct UiWindow final {
        lv_area_t area{};
        const uint8_t* pixels{};
        int64_t refresh_started_us{};
        uint64_t lvgl_us{};
        uint64_t stage_us{};
        uint32_t flushes{};
        uint32_t damaged_pixels{};
        bool compacted{};
    };

    static void Flush(lv_display_t* display, const lv_area_t* area, uint8_t* pixels);
    static void UiSubmitEntry(void* context);
    static void RetryUiSubmission(lv_timer_t* timer);
    static void RoundArea(lv_area_t* area, void* context);
    static void MeasureRefresh(lv_event_t* event);
    static esp_err_t DrawBitmap(esp_lcd_panel_t* panel, int x_start, int y_start, int x_end, int y_end,
                                const void* color_map);
    static esp_err_t DisplayOnOff(esp_lcd_panel_t* panel, bool on);

    [[nodiscard]] esp_err_t StageArea(const lv_area_t& area, const uint8_t* pixels, uint32_t stride);
    [[nodiscard]] esp_err_t PackDamage(const lv_area_t& area, uint8_t* pixels);
    [[nodiscard]] bool SyncUiRows(int32_t y1, int32_t y2);
    [[nodiscard]] esp_err_t PresentDamage();
    [[nodiscard]] esp_err_t SubmitUiWindow(const UiWindow& window, WindowSource source = WindowSource::kUiShadow);
    void RecordUiWindow(const UiWindow& window, esp_err_t status);
    void TrySubmitUiDamage();
    void UiSubmitLoop();
    void WaitForUiSubmission();
    void StopUiSubmission();
    void ReleaseCompactionStage();
    void LogRefreshStats(const PanelStats& panel);

    static CandisDisplayPipeline* flush_owner_;

    PanelTransport& transport_;
    lvgl::DisplayGeometry geometry_;
    PanelHandle panel_{};
    lvgl::PpaSrmBlitter blitter_{};
    lv_display_t* display_{};
    lv_display_flush_cb_t adapter_flush_cb_{};
    uint8_t* wire_shadow_{};
    uint8_t* compaction_stage_{};
    uint8_t* ui_snapshot_{};
    lv_area_t damage_{};
    lv_area_t ui_stale_damage_{};
    std::array<bool, board::kDisplayHeight> ui_stale_rows_{};
    // A single queued snapshot. The idle semaphore grants its ownership to the
    // producer again after transmission.
    UiWindow ui_window_{};
    StaticSemaphore_t ui_submit_idle_storage_{};
    SemaphoreHandle_t ui_submit_idle_{};
    TaskHandle_t ui_submit_task_{};
    lv_timer_t* ui_retry_timer_{};
    std::atomic<bool> ui_retry_full_{};
    bool ui_submit_stopping_{};
    bool ui_redraw_pending_{};
    bool frame_stage_failed_{};
    // Recorded by the submission task after startup. Guest blits drain pending
    // UI submissions before taking over the panel and its counters.
    RefreshStats refresh_stats_{};
    // Per-frame intervals and render times of the current reporting windows, kept so
    // the log line can give percentiles instead of averages only.
    std::array<uint32_t, kStatsFrames> ui_intervals_{};
    std::array<uint32_t, kStatsFrames> ui_render_times_{};
    uint32_t ui_interval_samples_{};
    uint32_t ui_render_samples_{};
    std::array<uint32_t, kBlitStatsWindows> blit_intervals_us_{};
    uint32_t blit_interval_samples_{};
    int64_t refresh_started_us_{};
    int64_t lvgl_resumed_us_{};
    uint64_t frame_lvgl_us_{};
    uint64_t frame_stage_us_{};
    uint32_t frame_flushes_{};
    int64_t frame_completed_us_{};
    uint32_t blit_windows_{};
    uint32_t blit_intervals_{};
    uint32_t blit_max_interval_us_{};
    uint64_t blit_interval_us_{};
    int64_t blit_completed_us_{};
    esp_err_t startup_flush_error_{ESP_OK};
    bool shadow_ready_{};
    bool damage_pending_{};
    bool bound_{};
};

}  // namespace micropixel::platform::candis
