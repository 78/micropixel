// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/display/display_pipeline.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstring>

#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/controllers/brightness_curve.hpp"
#include "platform/lvgl/display/scanout_stage_pool.hpp"
#include "sdkconfig.h"
#include "work/task_policy.hpp"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_display";
constexpr uint32_t kBytesPerPixel = 2U;
constexpr uint32_t kStagesKeptFree = 2U;
constexpr uint32_t kUiSubmitStackBytes = 4096U;
// Frames LVGL finished while the panel was busy wait for this timer once the panel is
// free again; it only runs while such a frame is pending.
constexpr uint32_t kUiRetryPeriodMs = 1U;
// The user's lowest brightness step maps to this output percentage.
constexpr uint8_t kMinimumUserBrightnessPercent = 10U;
constexpr uint32_t kBrightnessOutputFloor =
    controllers::BrightnessOutputPerTenThousand(kMinimumUserBrightnessPercent, controllers::kBrightnessOutputFloor);

bool WriteBackForDma(const void* pixels, uint32_t length) {
    auto* base = const_cast<uint8_t*>(static_cast<const uint8_t*>(pixels));
    if (esp_cache_get_line_size_by_addr(base) == 0U) {
        return true;
    }
    return esp_cache_msync(base, length, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED) == ESP_OK;
}

// Makes memory the owner of `length` bytes: whatever a previous user left in the cache
// for this buffer is dropped instead of being written over fresh DMA output.
void DropCache(const void* buffer, uint32_t length) {
    auto* base = const_cast<uint8_t*>(static_cast<const uint8_t*>(buffer));
    if (esp_cache_get_line_size_by_addr(base) == 0U) {
        return;
    }
    (void)esp_cache_msync(base, length, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
}

// Makes a buffer the CPU just wrote safe to hand to DMA writers: write the cache
// back, then drop the lines, so no stale cached copy can be written over data that
// the PPA or the panel DMA put in memory later.
void PublishToMemory(void* buffer, uint32_t length) {
    auto* base = static_cast<uint8_t*>(buffer);
    if (esp_cache_get_line_size_by_addr(base) == 0U) {
        return;
    }
    (void)esp_cache_msync(base, length, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
}

}  // namespace

CandisDisplayPipeline* CandisDisplayPipeline::flush_owner_ = nullptr;

CandisDisplayPipeline::CandisDisplayPipeline(PanelTransport& transport, uint32_t width, uint32_t height)
    : transport_(transport), geometry_{width, height, kBytesPerPixel} {
    panel_.owner = this;
    panel_.base.draw_bitmap = DrawBitmap;
    panel_.base.disp_on_off = DisplayOnOff;
}

CandisDisplayPipeline::~CandisDisplayPipeline() {
    StopUiSubmission();
    ReleaseCompactionStage();
    if (wire_shadow_ != nullptr) {
        heap_caps_free(wire_shadow_);
        wire_shadow_ = nullptr;
    }
    if (flush_owner_ == this) {
        flush_owner_ = nullptr;
    }
    blitter_.Release();
}

esp_err_t CandisDisplayPipeline::InitializePanel() {
    ESP_RETURN_ON_ERROR(transport_.Initialize(), kTag, "initialize panel transport");
    // calloc clears to black in either byte order, so the shadow starts as a valid dark
    // frame and the first capture never encodes uninitialized PSRAM.
    wire_shadow_ = static_cast<uint8_t*>(heap_caps_aligned_calloc(kShadowAlignment, 1U,
                                                                  geometry_.width * geometry_.height * kBytesPerPixel,
                                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    ESP_RETURN_ON_FALSE(wire_shadow_ != nullptr, ESP_ERR_NO_MEM, kTag, "allocate wire shadow");
    // From here on only the PPA writes the shadow.
    PublishToMemory(wire_shadow_, geometry_.width * geometry_.height * kBytesPerPixel);
    ESP_RETURN_ON_ERROR(blitter_.Initialize(), kTag, "register panel byte-order PPA client");
    return ESP_OK;
}

esp_err_t CandisDisplayPipeline::BindLvgl(lv_display_t* display) {
    ESP_RETURN_ON_FALSE(display != nullptr && wire_shadow_ != nullptr && !bound_, ESP_ERR_INVALID_STATE, kTag,
                        "bind display");
    display_ = display;
    lv_display_set_flush_cb(display, Flush);
    lv_display_add_event_cb(display, StartRefresh, LV_EVENT_REFR_START, this);
    ESP_RETURN_ON_ERROR(esp_lv_adapter_set_area_rounder_cb(display, RoundArea, this), kTag,
                        "set panel window alignment");
    flush_owner_ = this;
    bound_ = true;
    ESP_RETURN_ON_ERROR(transport_.BindDisplay(display), kTag, "hook panel completion");
    ESP_LOGI(kTag, "pipeline ready: RGB565 byte order set by PPA into the wire shadow, QSPI DMA reads PSRAM");
    return ESP_OK;
}

lvgl::DisplayCapabilities CandisDisplayPipeline::Capabilities() const {
    return {.partial_flush = true,
            .tearing_effect_sync = true,
            .direct_framebuffers = false,
            .ppa = true,
            .dma2d = true,
            .hardware_jpeg = true};
}

lvgl::DirectScanoutProfile CandisDisplayPipeline::DirectScanout() const {
    // The controller addresses windows on even columns and rows.
    return {.mode = lvgl::DirectScanoutProfile::Mode::kBlitRgb565,
            .rgb565_byte_swapped = true,
            .max_full_frame_fps = 60U,
            .blit_x_alignment = 2U,
            .blit_y_alignment = 2U};
}

esp_err_t CandisDisplayPipeline::Suspend() {
    return WaitForUiSubmission(portMAX_DELAY) ? transport_.SetSleeping(true) : ESP_ERR_TIMEOUT;
}

esp_err_t CandisDisplayPipeline::Resume() { return transport_.SetSleeping(false); }

esp_err_t CandisDisplayPipeline::ShowStartupFrameLocked() {
    lv_obj_t* screen = lv_display_get_screen_active(display_);
    ESP_RETURN_ON_FALSE(screen != nullptr, ESP_ERR_INVALID_STATE, kTag, "startup screen missing");
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        startup_flush_error_ = ESP_OK;
        lv_obj_invalidate(screen);
        ESP_RETURN_ON_ERROR(esp_lv_adapter_refresh_now(display_), kTag, "refresh startup screen");
        if (startup_flush_error_ == ESP_OK) {
            ESP_RETURN_ON_FALSE(shadow_ready_, ESP_ERR_INVALID_STATE, kTag, "startup frame was not submitted");
            return Resume();
        }
        if (attempt == 0) {
            ESP_LOGW(kTag, "retrying startup frame after flush error: %s", esp_err_to_name(startup_flush_error_));
        }
    }
    return startup_flush_error_;
}

esp_err_t CandisDisplayPipeline::StartUiSubmissionLocked() {
    std::lock_guard lock(ui_submit_lifetime_mutex_);
    ESP_RETURN_ON_FALSE(display_ != nullptr && shadow_ready_ && ui_submit_task_ == nullptr, ESP_ERR_INVALID_STATE, kTag,
                        "start UI submission after startup frame");
    const uint32_t bytes = geometry_.width * geometry_.height * kBytesPerPixel;
    ui_snapshot_ =
        static_cast<uint8_t*>(heap_caps_aligned_alloc(kShadowAlignment, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    ESP_RETURN_ON_FALSE(ui_snapshot_ != nullptr, ESP_ERR_NO_MEM, kTag, "allocate UI scanout snapshot");
    DropCache(wire_shadow_, bytes);
    std::memcpy(ui_snapshot_, wire_shadow_, bytes);
    if (!WriteBackForDma(ui_snapshot_, bytes)) {
        heap_caps_free(ui_snapshot_);
        ui_snapshot_ = nullptr;
        return ESP_FAIL;
    }
    ui_submit_idle_ = xSemaphoreCreateBinaryStatic(&ui_submit_idle_storage_);
    ui_retry_timer_ = lv_timer_create(RetryUiSubmission, kUiRetryPeriodMs, this);
    if (ui_submit_idle_ == nullptr || ui_retry_timer_ == nullptr ||
        xTaskCreatePinnedToCore(UiSubmitEntry, "candis_scanout", kUiSubmitStackBytes, this, task_policy::kHostPriority,
                                &ui_submit_task_, PanelTransport::kScanoutCore) != pdPASS) {
        if (ui_retry_timer_ != nullptr) {
            lv_timer_delete(ui_retry_timer_);
            ui_retry_timer_ = nullptr;
        }
        if (ui_submit_idle_ != nullptr) {
            vSemaphoreDelete(ui_submit_idle_);
        }
        ui_submit_idle_ = nullptr;
        heap_caps_free(ui_snapshot_);
        ui_snapshot_ = nullptr;
        return ESP_ERR_NO_MEM;
    }
    (void)xSemaphoreGive(ui_submit_idle_);
    lv_timer_pause(ui_retry_timer_);
    ESP_LOGI(kTag, "UI scanout task ready on core %d: independent snapshot and internal DMA strips",
             static_cast<int>(PanelTransport::kScanoutCore));
    return ESP_OK;
}

void CandisDisplayPipeline::UiSubmitEntry(void* context) {
    static_cast<CandisDisplayPipeline*>(context)->UiSubmitLoop();
    vTaskDelete(nullptr);
}

void CandisDisplayPipeline::UiSubmitLoop() {
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (ui_submit_stopping_) {
            (void)xSemaphoreGive(ui_submit_idle_);
            return;
        }
        const uint32_t rows = static_cast<uint32_t>(lv_area_get_height(&ui_window_.area));
        DropCache(ui_window_.pixels, rows * geometry_.width * kBytesPerPixel);
        const esp_err_t status = SubmitUiWindow(ui_window_, WindowSource::kUiStaged);
        if (status != ESP_OK) {
            ui_retry_full_.store(true, std::memory_order_release);
        }
        (void)xSemaphoreGive(ui_submit_idle_);
        // LVGL may have finished the next frame while the panel was busy; the retry
        // timer hands it over at its next tick, and the wake makes that tick come now.
        (void)esp_lv_adapter_request_wake();
    }
}

bool CandisDisplayPipeline::WaitForUiSubmission(TickType_t timeout) {
    std::lock_guard lock(ui_submit_lifetime_mutex_);
    if (ui_submit_idle_ == nullptr) {
        return true;
    }
    if (xSemaphoreTake(ui_submit_idle_, timeout) != pdTRUE) {
        return false;
    }
    (void)xSemaphoreGive(ui_submit_idle_);
    return true;
}

bool CandisDisplayPipeline::PresentMenuFrameLocked() {
    if (esp_lv_adapter_get_dummy_draw_enabled(display_)) {
        return false;
    }
    // The Guest may have used direct scanout. Redraw the entire scene before accepting input.
    ui_redraw_pending_ = false;
    last_area_flushed_ = false;
    lv_obj_invalidate(lv_display_get_screen_active(display_));
    lv_refr_now(display_);
    if (!last_area_flushed_ || frame_stage_failed_) {
        return false;
    }
    if (ui_submit_task_ == nullptr) {
        return !damage_pending_ && transport_.WaitUntilIdle() == ESP_OK;
    }
    // The scanout task transmits independently of LVGL and releases the semaphore
    // after the final LCD transfer. A busy previous frame may have deferred this one.
    constexpr TickType_t timeout = pdMS_TO_TICKS(250);
    if (!WaitForUiSubmission(timeout)) {
        return false;
    }
    if (damage_pending_ || ui_retry_full_.load()) {
        TrySubmitUiDamage();
        if (damage_pending_ || !WaitForUiSubmission(timeout)) {
            return false;
        }
    }
    return !ui_retry_full_.load();
}

void CandisDisplayPipeline::RetryUiSubmission(lv_timer_t* timer) {
    auto& pipeline = *static_cast<CandisDisplayPipeline*>(lv_timer_get_user_data(timer));
    if (pipeline.ui_redraw_pending_ && !esp_lv_adapter_get_dummy_draw_enabled(pipeline.display_)) {
        // Recover the shadow from LVGL after the failed refresh has returned.
        pipeline.ui_redraw_pending_ = false;
        lv_timer_pause(timer);
        lv_obj_invalidate(lv_display_get_screen_active(pipeline.display_));
        return;
    }
    pipeline.TrySubmitUiDamage();
}

void CandisDisplayPipeline::StopUiSubmission() {
    if (ui_submit_task_ == nullptr) {
        return;
    }
    // The LVGL callbacks can submit work too. Use the same lock order as startup.
    ESP_ERROR_CHECK(esp_lv_adapter_lock(-1));
    std::lock_guard lock(ui_submit_lifetime_mutex_);
    lv_timer_delete(ui_retry_timer_);
    ui_retry_timer_ = nullptr;
    (void)xSemaphoreTake(ui_submit_idle_, portMAX_DELAY);
    ui_submit_stopping_ = true;
    xTaskNotifyGive(ui_submit_task_);
    (void)xSemaphoreTake(ui_submit_idle_, portMAX_DELAY);
    vSemaphoreDelete(ui_submit_idle_);
    ui_submit_idle_ = nullptr;
    ui_submit_task_ = nullptr;
    flush_owner_ = nullptr;
    esp_lv_adapter_unlock();
    while (transport_.WaitUntilIdle() == ESP_ERR_TIMEOUT) {
    }
    heap_caps_free(ui_snapshot_);
    ui_snapshot_ = nullptr;
}

esp_err_t CandisDisplayPipeline::SetBrightness(uint32_t per_ten_thousand) {
    const uint32_t percent = std::min<uint32_t>(100U, (per_ten_thousand + 50U) / 100U);
    const uint32_t output =
        controllers::BrightnessOutputPerTenThousand(static_cast<uint8_t>(percent), kBrightnessOutputFloor);
    return transport_.SetBrightnessLevel(static_cast<uint8_t>((output * 255U + 5000U) / 10000U));
}

void CandisDisplayPipeline::RoundArea(lv_area_t* area, void* context) {
    const auto& pipeline = *static_cast<CandisDisplayPipeline*>(context);
    area->x1 = std::max<int32_t>(0, area->x1 & ~1);
    area->x2 = std::min<int32_t>(static_cast<int32_t>(pipeline.geometry_.width) - 1, area->x2 | 1);
    area->y1 = std::max<int32_t>(0, area->y1 & ~1);
    area->y2 = std::min<int32_t>(static_cast<int32_t>(pipeline.geometry_.height) - 1, area->y2 | 1);
}

void CandisDisplayPipeline::StartRefresh(lv_event_t* event) {
    static_cast<CandisDisplayPipeline*>(lv_event_get_user_data(event))->frame_stage_failed_ = false;
}

esp_err_t CandisDisplayPipeline::StageArea(const lv_area_t& area, const uint8_t* pixels, uint32_t stride) {
    const uint32_t width = static_cast<uint32_t>(lv_area_get_width(&area));
    const uint32_t height = static_cast<uint32_t>(lv_area_get_height(&area));
    if (wire_shadow_ == nullptr || pixels == nullptr || width == 0U || height == 0U || (stride & 1U) != 0U ||
        stride < width * kBytesPerPixel) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!WriteBackForDma(pixels, static_cast<size_t>(height) * stride)) {
        return ESP_FAIL;
    }
    // One hardware pass crops the area out of the draw buffer and writes it to the shadow
    // with the bytes of every pixel swapped.
    const lvgl::PpaSrmBlit request{
        .source = pixels,
        .source_width = stride / kBytesPerPixel,
        .source_height = height,
        .source_region = {.x = 0U, .y = 0U, .width = width, .height = height},
        .source_mode = PPA_SRM_COLOR_MODE_RGB565,
        .destination = wire_shadow_,
        .destination_width = geometry_.width,
        .destination_height = geometry_.height,
        .destination_allocation_bytes = geometry_.width * geometry_.height * kBytesPerPixel,
        .destination_x = static_cast<uint32_t>(area.x1),
        .destination_y = static_cast<uint32_t>(area.y1),
        .destination_mode = PPA_SRM_COLOR_MODE_RGB565,
        .scale_x = 1.0F,
        .scale_y = 1.0F,
        .input_byte_swap = true,
    };
    esp_err_t status = blitter_.Blit(request);
    if (status == ESP_OK) {
        return ESP_OK;
    }
    // Correctness fallback for an unexpected PPA refusal; the hardware pass is the norm.
    ESP_LOGW(kTag, "PPA byte-order pass failed (%s); staging on the CPU", esp_err_to_name(status));
    for (uint32_t row = 0U; row < height; ++row) {
        const auto* source = reinterpret_cast<const uint16_t*>(pixels + static_cast<size_t>(row) * stride);
        auto* destination = reinterpret_cast<uint16_t*>(
            wire_shadow_ +
            (static_cast<size_t>(area.y1 + row) * geometry_.width + static_cast<size_t>(area.x1)) * kBytesPerPixel);
        for (uint32_t column = 0U; column < width; ++column) {
            destination[column] = __builtin_bswap16(source[column]);
        }
    }
    // The next PPA output invalidates entire shadow rows, including adjacent areas.
    // Publish these CPU writes before another area can hand those rows back to DMA.
    const uint32_t row_bytes = geometry_.width * kBytesPerPixel;
    return WriteBackForDma(wire_shadow_ + static_cast<size_t>(area.y1) * row_bytes, height * row_bytes) ? ESP_OK
                                                                                                        : ESP_FAIL;
}

void CandisDisplayPipeline::ReleaseCompactionStage() {
    if (compaction_stage_ != nullptr) {
        lvgl::ScanoutStagePool::Instance().Release(compaction_stage_);
        compaction_stage_ = nullptr;
    }
}

esp_err_t CandisDisplayPipeline::PackDamage(const lv_area_t& area, uint8_t* pixels) {
    const uint32_t frame_bytes = geometry_.width * geometry_.height * kBytesPerPixel;
    const uint32_t width = static_cast<uint32_t>(lv_area_get_width(&area));
    const uint32_t height = static_cast<uint32_t>(lv_area_get_height(&area));
    DropCache(pixels, frame_bytes);
    const lvgl::PpaSrmBlit request{
        .source = wire_shadow_,
        .source_width = geometry_.width,
        .source_height = geometry_.height,
        .source_region = {.x = static_cast<uint32_t>(area.x1),
                          .y = static_cast<uint32_t>(area.y1),
                          .width = width,
                          .height = height},
        .source_mode = PPA_SRM_COLOR_MODE_RGB565,
        .destination = pixels,
        .destination_width = width,
        .destination_height = height,
        .destination_allocation_bytes = frame_bytes,
        .destination_x = 0U,
        .destination_y = 0U,
        .destination_mode = PPA_SRM_COLOR_MODE_RGB565,
        .scale_x = 1.0F,
        .scale_y = 1.0F,
        .input_byte_swap = false,
    };
    return blitter_.Blit(request);
}

bool CandisDisplayPipeline::SyncUiRows(int32_t y1, int32_t y2) {
    const int32_t top = std::max(y1, ui_stale_damage_.y1);
    const int32_t bottom = std::min(y2, ui_stale_damage_.y2);
    if (top > bottom) {
        return true;
    }
    const auto first = ui_stale_rows_.begin() + top;
    const auto last = ui_stale_rows_.begin() + bottom + 1;
    if (std::none_of(first, last, [](bool stale) { return stale; })) {
        return true;
    }
    const uint32_t row_bytes = static_cast<uint32_t>(lv_area_get_width(&ui_stale_damage_)) * kBytesPerPixel;
    const uint32_t stride = geometry_.width * kBytesPerPixel;
    // Even row pairs cover whole cache lines. Both shadows have published all
    // earlier CPU writes, so invalidating clean lines here is safe.
    const int32_t aligned_top = top & ~1;
    const uint32_t bytes = static_cast<uint32_t>((bottom | 1) - aligned_top + 1) * stride;
    const size_t offset = static_cast<size_t>(aligned_top) * stride;
    DropCache(ui_snapshot_ + offset, bytes);
    DropCache(wire_shadow_ + offset, bytes);
    const size_t column = static_cast<size_t>(ui_stale_damage_.x1) * kBytesPerPixel;
    for (int32_t y = top; y <= bottom; ++y) {
        if (ui_stale_rows_[static_cast<size_t>(y)]) {
            const size_t row_offset = static_cast<size_t>(y) * stride + column;
            std::memcpy(wire_shadow_ + row_offset, ui_snapshot_ + row_offset, row_bytes);
        }
    }
    if (!WriteBackForDma(wire_shadow_ + offset, bytes)) {
        return false;
    }
    std::fill(first, last, false);
    return true;
}

void CandisDisplayPipeline::TrySubmitUiDamage() {
    if (esp_lv_adapter_get_dummy_draw_enabled(display_)) {
        lv_timer_pause(ui_retry_timer_);
        return;
    }
    if (ui_redraw_pending_) {
        lv_timer_resume(ui_retry_timer_);
        return;
    }
    if (xSemaphoreTake(ui_submit_idle_, 0) != pdTRUE) {
        // Keep accumulating damage and retry when the panel finishes.
        lv_timer_resume(ui_retry_timer_);
        return;
    }
    if (ui_retry_full_.exchange(false, std::memory_order_acq_rel)) {
        damage_ = {.x1 = 0,
                   .y1 = 0,
                   .x2 = static_cast<int32_t>(geometry_.width) - 1,
                   .y2 = static_cast<int32_t>(geometry_.height) - 1};
        damage_pending_ = true;
    }
    if (!damage_pending_) {
        lv_timer_pause(ui_retry_timer_);
        (void)xSemaphoreGive(ui_submit_idle_);
        return;
    }
    if (!SyncUiRows(ui_stale_damage_.y1, ui_stale_damage_.y2)) {
        lv_timer_resume(ui_retry_timer_);
        (void)xSemaphoreGive(ui_submit_idle_);
        return;
    }
    std::swap(wire_shadow_, ui_snapshot_);
    ui_stale_damage_ = damage_;
    // The old front becomes the next live shadow. Only the submitted damage
    // can differ, and a subsequent full overwrite of a row needs no copy.
    std::fill(ui_stale_rows_.begin() + damage_.y1, ui_stale_rows_.begin() + damage_.y2 + 1, true);
    ui_window_ = {
        .area = damage_,
        .pixels = ui_snapshot_ + static_cast<size_t>(damage_.y1) * geometry_.width * kBytesPerPixel,
    };
    damage_pending_ = false;
    lv_timer_resume(ui_retry_timer_);
    xTaskNotifyGive(ui_submit_task_);
}

esp_err_t CandisDisplayPipeline::PresentDamage() {
    if (!damage_pending_) {
        lv_display_flush_ready(display_);
        return ESP_OK;
    }
    const lv_area_t damage = damage_;
    damage_pending_ = false;
    const uint32_t row_bytes = geometry_.width * kBytesPerPixel;
    const uint32_t width = static_cast<uint32_t>(lv_area_get_width(&damage));
    // The wire shadow preserves the undamaged columns alongside the updated ones.
    // Full rows are contiguous, so DMA can read them in place.
    UiWindow window{
        .area = {.x1 = 0, .y1 = damage.y1, .x2 = static_cast<int32_t>(geometry_.width) - 1, .y2 = damage.y2},
        .pixels = wire_shadow_ + static_cast<size_t>(damage.y1) * row_bytes,
    };
    // App Hall and Settings usually damage most of a row. Sending up to one
    // eighth of a row extra saves a separate PPA copy of the whole window.
    if (width * 8U <= geometry_.width * 7U) {
        // Pack narrow windows into a pooled stage. The next flush releases it
        // after the DMA completes.
        const uint32_t frame_bytes = geometry_.width * geometry_.height * kBytesPerPixel;
        lvgl::ScanoutStagePool& pool = lvgl::ScanoutStagePool::Instance();
        uint8_t* stage = pool.Ready() ? pool.Acquire(frame_bytes, kStagesKeptFree) : nullptr;
        if (stage != nullptr) {
            if (PackDamage(damage, stage) == ESP_OK) {
                compaction_stage_ = stage;
                window.area = damage;
                window.pixels = stage;
            } else {
                pool.Release(stage);
            }
        }
    }
    const esp_err_t status = SubmitUiWindow(window);
    if (status != ESP_OK) {
        // Keep the damage so the next refresh repaints it together with its own.
        damage_pending_ = true;
        damage_ = damage;
    } else if (damage.x1 == 0 && damage.y1 == 0 && damage.x2 == static_cast<int32_t>(geometry_.width) - 1 &&
               damage.y2 == static_cast<int32_t>(geometry_.height) - 1) {
        shadow_ready_ = true;
    }
    return status;
}

esp_err_t CandisDisplayPipeline::SubmitUiWindow(const UiWindow& window, WindowSource source) {
    const lv_area_t& area = window.area;
    if (source == WindowSource::kUiStaged) {
        const auto* pixels = window.pixels + static_cast<size_t>(area.x1) * kBytesPerPixel;
        return transport_.SubmitWindow(area.x1, area.y1, area.x2 + 1, area.y2 + 1, pixels, FrameSync::kTearingEdge,
                                       source, geometry_.width * kBytesPerPixel);
    }
    return transport_.SubmitWindow(area.x1, area.y1, area.x2 + 1, area.y2 + 1, window.pixels, FrameSync::kTearingEdge,
                                   source);
}

void CandisDisplayPipeline::Flush(lv_display_t* display, const lv_area_t* area, uint8_t* pixels) {
    CandisDisplayPipeline* pipeline = flush_owner_;
    if (pipeline == nullptr || pipeline->display_ != display || area == nullptr || pixels == nullptr) {
        lv_display_flush_ready(display);
        return;
    }
    // LVGL calls flush again only after the previous window completed, so a stage that
    // carried it is idle now.
    pipeline->ReleaseCompactionStage();
    if (esp_lv_adapter_get_dummy_draw_enabled(display)) {
        // The presenter owns the panel and bypasses the shadow. LVGL repaints everything
        // once the panel is handed back.
        lv_display_flush_ready(display);
        return;
    }
    const lv_draw_buf_t* active = lv_display_get_buf_active(display);
    const bool async = pipeline->ui_submit_task_ != nullptr;
    const bool covers_stale = area->x1 <= pipeline->ui_stale_damage_.x1 && area->x2 >= pipeline->ui_stale_damage_.x2;
    const bool rows_ready = !async || covers_stale || pipeline->SyncUiRows(area->y1, area->y2);
    esp_err_t status = active != nullptr && rows_ready ? pipeline->StageArea(*area, pixels, active->header.stride)
                                                       : ESP_ERR_INVALID_STATE;
    pipeline->frame_stage_failed_ |= status != ESP_OK;
    pipeline->last_area_flushed_ = lv_display_flush_is_last(display);
    if (status == ESP_OK) {
        if (async) {
            std::fill(pipeline->ui_stale_rows_.begin() + area->y1, pipeline->ui_stale_rows_.begin() + area->y2 + 1,
                      false);
        }
        if (pipeline->damage_pending_) {
            pipeline->damage_.x1 = std::min(pipeline->damage_.x1, area->x1);
            pipeline->damage_.y1 = std::min(pipeline->damage_.y1, area->y1);
            pipeline->damage_.x2 = std::max(pipeline->damage_.x2, area->x2);
            pipeline->damage_.y2 = std::max(pipeline->damage_.y2, area->y2);
        } else {
            pipeline->damage_ = *area;
            pipeline->damage_pending_ = true;
        }
    }
    if (async) {
        if (lv_display_flush_is_last(display)) {
            pipeline->ui_redraw_pending_ |= pipeline->frame_stage_failed_;
            pipeline->TrySubmitUiDamage();
        }
        // Only the live shadow holds these pixels. The LCD reads the separate
        // snapshot, so LVGL can reuse its draw buffer immediately.
        lv_display_flush_ready(display);
        return;
    }
    if (!pipeline->shadow_ready_ && status != ESP_OK) {
        pipeline->startup_flush_error_ = status;
    }
    if (!lv_display_flush_is_last(display)) {
        // The shadow, not this draw buffer, feeds the panel: LVGL may reuse it now.
        lv_display_flush_ready(display);
        return;
    }
    if (!pipeline->shadow_ready_ && pipeline->startup_flush_error_ != ESP_OK) {
        // Nothing was submitted. Let startup retry every area while the panel is dark.
        status = pipeline->startup_flush_error_;
    } else if (status == ESP_OK) {
        status = pipeline->PresentDamage();
        if (!pipeline->shadow_ready_) {
            pipeline->startup_flush_error_ = status;
        }
    }
    // After a successful submit the DMA completion completes this flush through the LVGL
    // adapter; until then the shadow rows of the window must stay untouched.
    if (status != ESP_OK) {
        lv_display_flush_ready(display);
    }
}

esp_err_t CandisDisplayPipeline::DrawBitmap(esp_lcd_panel_t* panel, int x_start, int y_start, int x_end, int y_end,
                                            const void* color_map) {
    auto* owner = reinterpret_cast<PanelHandle*>(panel)->owner;
    return owner == nullptr ? ESP_ERR_INVALID_ARG : owner->Blit(x_start, y_start, x_end, y_end, color_map);
}

esp_err_t CandisDisplayPipeline::DisplayOnOff(esp_lcd_panel_t* panel, bool on) {
    auto* owner = reinterpret_cast<PanelHandle*>(panel)->owner;
    return owner == nullptr ? ESP_ERR_INVALID_ARG : owner->transport_.SetVisible(on);
}

esp_err_t CandisDisplayPipeline::Blit(int x1, int y1, int x2, int y2, const void* pixels) {
    std::lock_guard lock(ui_submit_lifetime_mutex_);
    if (ui_submit_stopping_) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t status = ESP_OK;
    if (ui_submit_task_ == nullptr) {
        status = transport_.SubmitWindow(x1, y1, x2, y2, pixels, FrameSync::kTearingEdge, WindowSource::kGuestFrame);
    } else if (xSemaphoreTake(ui_submit_idle_, portMAX_DELAY) != pdTRUE) {
        status = ESP_ERR_INVALID_STATE;
    } else {
        // Streamed from this task, with the staging copy kept off the Guest's core.
        // Each strip has to be queued as soon as the previous one has left the bus,
        // so for the window the task runs above LVGL, I2C and audio; at its own
        // priority every strip waited behind LVGL whenever a touch sample raised it.
        TaskStatus_t current{};
        vTaskGetInfo(nullptr, &current, pdFALSE, eRunning);
        vTaskPrioritySet(nullptr, PanelTransport::kGuestStreamPriority);
        status = transport_.SubmitWindow(x1, y1, x2, y2, pixels, FrameSync::kTearingEdge, WindowSource::kGuestFrame);
        vTaskPrioritySet(nullptr, current.uxBasePriority);
        (void)xSemaphoreGive(ui_submit_idle_);
    }
    return status;
}

bool CandisDisplayPipeline::CaptureCanonical(bool (*capture)(void* context, const lvgl::DisplayCaptureSource& source),
                                             void* context) {
    const uint32_t frame_bytes = geometry_.width * geometry_.height * kBytesPerPixel;
    lvgl::ScanoutStagePool& pool = lvgl::ScanoutStagePool::Instance();
    uint8_t* stage = pool.Ready() ? pool.Acquire(frame_bytes) : nullptr;
    if (stage == nullptr) {
        return false;
    }
    // Freeze LVGL's shadow and serialize its single PPA client until the snapshot is private.
    bool copied = false;
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        if (shadow_ready_ && !esp_lv_adapter_get_dummy_draw_enabled(display_) &&
            (ui_submit_task_ == nullptr || SyncUiRows(ui_stale_damage_.y1, ui_stale_damage_.y2))) {
            DropCache(stage, frame_bytes);
            copied =
                blitter_.SwapRgb565Bytes(wire_shadow_, stage, geometry_.width, geometry_.height, frame_bytes) == ESP_OK;
        }
        esp_lv_adapter_unlock();
    }
    bool captured = false;
    if (copied) {
        DropCache(stage, frame_bytes);
        static const bool kReady = true;
        captured = capture(context, {.pixels = stage,
                                     .stride = geometry_.width * kBytesPerPixel,
                                     .format = lvgl::DisplayCapturePixelFormat::kRgb565,
                                     .ready = &kReady});
    }
    pool.Release(stage);
    return captured;
}

}  // namespace micropixel::platform::candis
