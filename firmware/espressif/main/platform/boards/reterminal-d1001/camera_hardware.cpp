// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/reterminal-d1001/camera_hardware.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "driver/isp_ccm.h"
#include "driver/isp_demosaic.h"
#include "driver/isp_gamma.h"
#include "driver/jpeg_encode.h"
#include "esp_cache.h"
#include "esp_cam_ctlr_csi.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_private/esp_cache_private.h"
#include "freertos/task.h"

namespace micropixel::platform::reterminal_d1001 {
namespace {

constexpr char kTag[] = "d1001_cam";
constexpr uint16_t kSensorWidth = static_cast<uint16_t>(drivers::Sc2356::kDefaultWidth);
constexpr uint16_t kSensorHeight = static_cast<uint16_t>(drivers::Sc2356::kDefaultHeight);
constexpr uint32_t kIspClockHz = 120'000'000U;

// Base CCM from Seeed's reTerminal D1001 sc2356_custom.json tuning profile.
constexpr float kBaseCcm[3][3] = {
    {1.408F, -0.094F, -0.314F},
    {-0.130F, 1.280F, -0.150F},
    {-0.072F, -0.173F, 1.245F},
};

size_t AlignUp(size_t value, size_t alignment) {
    if (alignment <= 1U) {
        return value;
    }
    return (value + alignment - 1U) & ~(alignment - 1U);
}

uint32_t GammaOperator(uint32_t x) {
    if (x >= 256U) {
        return 256U;
    }
    // Gamma 0.518 from Seeed's sc2356_custom.json tuning profile.
    const float normalized = static_cast<float>(x) / 256.0F;
    const float corrected = std::pow(normalized, 0.518F) * 256.0F;
    return std::min<uint32_t>(255U, static_cast<uint32_t>(std::lround(corrected)));
}

void ReleasePsramBuffer(void* ptr) { heap_caps_free(ptr); }

struct SrmGeometry final {
    uint32_t in_block_w{};
    uint32_t in_block_h{};
    uint32_t in_offset_x{};
    uint32_t in_offset_y{};
    uint32_t out_offset_x{};
    uint32_t out_offset_y{};
    float scale{};
};

// Picks a 1/16-quantized PPA SRM scale and centered aspect-preserving crop so
// that the rotated/unrotated output fits cleanly within dst_w x dst_h.
SrmGeometry ComputeSrmGeometry(uint16_t dst_w, uint16_t dst_h, bool rotate_90) {
    const uint32_t eff_src_w = rotate_90 ? kSensorHeight : kSensorWidth;
    const uint32_t eff_src_h = rotate_90 ? kSensorWidth : kSensorHeight;

    // Select the largest 1/16 scale step (up to 1.0x) where a centered crop of
    // eff_src_w x eff_src_h can cover dst_w x dst_h without exceeding source
    // bounds; if dst exceeds eff_src in either axis, allow upscaling.
    uint32_t best_num = 16U;
    for (uint32_t num = 1U; num <= 32U; ++num) {
        const float s = static_cast<float>(num) / 16.0F;
        const uint32_t need_eff_w = static_cast<uint32_t>(std::ceil(static_cast<float>(dst_w) / s));
        const uint32_t need_eff_h = static_cast<uint32_t>(std::ceil(static_cast<float>(dst_h) / s));
        if (need_eff_w <= eff_src_w && need_eff_h <= eff_src_h) {
            best_num = num;
            break;
        }
    }

    const float scale = static_cast<float>(best_num) / 16.0F;
    // Compute centered crop in effective orientation so floor(crop * num / 16) <= dst.
    uint32_t crop_eff_w = std::min<uint32_t>(eff_src_w, (static_cast<uint32_t>(dst_w) * 16U) / best_num);
    uint32_t crop_eff_h = std::min<uint32_t>(eff_src_h, (static_cast<uint32_t>(dst_h) * 16U) / best_num);
    // Keep even crop sizes & offsets for clean DMA/Bayer alignment.
    crop_eff_w &= ~1U;
    crop_eff_h &= ~1U;
    if (crop_eff_w < 16U) crop_eff_w = 16U;
    if (crop_eff_h < 16U) crop_eff_h = 16U;
    while ((crop_eff_w * best_num) / 16U > dst_w && crop_eff_w > 16U) {
        crop_eff_w -= 2U;
    }
    while ((crop_eff_h * best_num) / 16U > dst_h && crop_eff_h > 16U) {
        crop_eff_h -= 2U;
    }

    const uint32_t out_w = (crop_eff_w * best_num) / 16U;
    const uint32_t out_h = (crop_eff_h * best_num) / 16U;

    SrmGeometry g{};
    g.scale = scale;
    if (rotate_90) {
        // After 90-degree rotation: new_w = scale * in_block_h, new_h = scale * in_block_w.
        g.in_block_w = crop_eff_h;
        g.in_block_h = crop_eff_w;
    } else {
        g.in_block_w = crop_eff_w;
        g.in_block_h = crop_eff_h;
    }
    g.in_offset_x = ((kSensorWidth - g.in_block_w) / 2U) & ~1U;
    g.in_offset_y = ((kSensorHeight - g.in_block_h) / 2U) & ~1U;
    g.out_offset_x = (dst_w > out_w) ? ((dst_w - out_w) / 2U) : 0U;
    g.out_offset_y = (dst_h > out_h) ? ((dst_h - out_h) / 2U) : 0U;
    return g;
}

}  // namespace

D1001CameraController::~D1001CameraController() {
    StopPreview();
    if (frame_ready_sem_ != nullptr) {
        vSemaphoreDelete(frame_ready_sem_);
        frame_ready_sem_ = nullptr;
    }
    if (lock_ != nullptr) {
        vSemaphoreDelete(lock_);
        lock_ = nullptr;
    }
}

bool IRAM_ATTR D1001CameraController::OnGetNewTrans(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* trans,
                                                    void* user_data) {
    auto* self = static_cast<D1001CameraController*>(user_data);
    if (self == nullptr || trans == nullptr) {
        return false;
    }
    portENTER_CRITICAL_ISR(&self->frame_mux_);
    int chosen = -1;
    // Note: ESP-IDF 6.1 invokes on_get_new_trans BEFORE on_trans_finished for
    // the completing buffer (`writing_idx_`), so avoid overwriting both
    // `writing_idx_` and `locked_idx_`. Prefer a slot that is also not
    // `latest_idx_`; if the reader still holds an older frame, recycle
    // `latest_idx_` rather than touching `locked_idx_` or `writing_idx_`.
    for (int i = 0; i < static_cast<int>(kCsiBufferCount); ++i) {
        if (i != self->writing_idx_ && i != self->latest_idx_ && i != self->locked_idx_ &&
            self->csi_buffers_[i] != nullptr) {
            chosen = i;
            break;
        }
    }
    if (chosen < 0) {
        for (int i = 0; i < static_cast<int>(kCsiBufferCount); ++i) {
            if (i != self->writing_idx_ && i != self->locked_idx_ && self->csi_buffers_[i] != nullptr) {
                chosen = i;
                break;
            }
        }
    }
    if (chosen < 0) {
        for (int i = 0; i < static_cast<int>(kCsiBufferCount); ++i) {
            if (i != self->locked_idx_ && self->csi_buffers_[i] != nullptr) {
                chosen = i;
                break;
            }
        }
    }
    if (chosen < 0) {
        chosen = 0;
    }
    if (chosen == self->latest_idx_) {
        self->latest_idx_ = -1;
    }
    self->writing_idx_ = chosen;
    trans->buffer = self->csi_buffers_[chosen];
    trans->buflen = self->csi_buffer_size_;
    portEXIT_CRITICAL_ISR(&self->frame_mux_);
    return false;
}

bool IRAM_ATTR D1001CameraController::OnTransFinished(esp_cam_ctlr_handle_t, esp_cam_ctlr_trans_t* trans,
                                                      void* user_data) {
    auto* self = static_cast<D1001CameraController*>(user_data);
    if (self == nullptr || trans == nullptr) {
        return false;
    }
    BaseType_t woken = pdFALSE;
    portENTER_CRITICAL_ISR(&self->frame_mux_);
    for (int i = 0; i < static_cast<int>(kCsiBufferCount); ++i) {
        if (self->csi_buffers_[i] == trans->buffer) {
            self->latest_idx_ = i;
            ++self->frame_seq_;
            break;
        }
    }
    portEXIT_CRITICAL_ISR(&self->frame_mux_);
    if (self->frame_ready_sem_ != nullptr) {
        xSemaphoreGiveFromISR(self->frame_ready_sem_, &woken);
    }
    return woken == pdTRUE;
}

esp_err_t D1001CameraController::Initialize(i2c_master_bus_handle_t i2c_bus, buses::I2cExecutor& i2c_executor) {
    if (i2c_bus == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (lock_ == nullptr) {
        lock_ = xSemaphoreCreateMutex();
        if (lock_ == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (frame_ready_sem_ == nullptr) {
        frame_ready_sem_ = xSemaphoreCreateBinary();
        if (frame_ready_sem_ == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }
    size_t align = 64U;
    if (esp_cache_get_alignment(MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA, &align) == ESP_OK && align > 0U) {
        cache_align_ = align;
    }

    const esp_err_t status = sensor_.Initialize(i2c_bus, i2c_executor);
    if (status != ESP_OK) {
        available_ = false;
        return status;
    }
    available_ = true;
    ESP_LOGI(kTag, "D1001 SC2356 camera ready (%ux%u RAW8 -> ISP RGB565, cache_align=%u)",
             static_cast<unsigned>(kSensorWidth), static_cast<unsigned>(kSensorHeight),
             static_cast<unsigned>(cache_align_));
    return ESP_OK;
}

int32_t D1001CameraController::GetInfo(device::CameraInfo& info_out) const {
    if (!available_) {
        info_out = {};
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    info_out = {
        .available = true,
        .sensor_width = kSensorWidth,
        .sensor_height = kSensorHeight,
        .default_preview_width = 480U,
        .default_preview_height = 480U,
    };
    return MICROPIXEL_STATUS_OK;
}

esp_err_t D1001CameraController::ApplyCcmWithAwbLocked() {
    if (isp_proc_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_isp_ccm_config_t ccm_cfg{};
    const float gains[3] = {awb_r_gain_, 1.0F, awb_b_gain_};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            ccm_cfg.matrix[r][c] = kBaseCcm[r][c] * gains[r];
        }
    }
    ccm_cfg.saturation = true;
    ccm_cfg.flags.update_once_configured = 1U;
    return esp_isp_ccm_configure(isp_proc_, &ccm_cfg);
}

esp_err_t D1001CameraController::ConfigureIspPipelineLocked() {
    esp_isp_processor_cfg_t isp_cfg{};
    isp_cfg.clk_src = ISP_CLK_SRC_DEFAULT;
    isp_cfg.clk_hz = kIspClockHz;
    isp_cfg.input_data_source = ISP_INPUT_DATA_SOURCE_CSI;
    isp_cfg.input_data_color_type = ISP_COLOR_RAW8;
    isp_cfg.output_data_color_type = ISP_COLOR_RGB565;
    isp_cfg.has_line_start_packet = false;
    isp_cfg.has_line_end_packet = false;
    isp_cfg.h_res = kSensorWidth;
    isp_cfg.v_res = kSensorHeight;
    isp_cfg.bayer_order = COLOR_RAW_ELEMENT_ORDER_BGGR;
    ESP_RETURN_ON_ERROR(esp_isp_new_processor(&isp_cfg, &isp_proc_), kTag, "create ISP processor failed");

    esp_isp_demosaic_config_t demosaic_cfg{};
    demosaic_cfg.grad_ratio.integer = 1U;
    demosaic_cfg.grad_ratio.decimal = 8U;  // 1.5 (8/16) from sc2356_custom.json
    demosaic_cfg.padding_mode = ISP_DEMOSAIC_EDGE_PADDING_MODE_SRND_DATA;
    if (const esp_err_t err = esp_isp_demosaic_configure(isp_proc_, &demosaic_cfg); err == ESP_OK) {
        (void)esp_isp_demosaic_enable(isp_proc_);
    } else {
        ESP_LOGW(kTag, "ISP demosaic configure failed: %s", esp_err_to_name(err));
    }

    if (const esp_err_t err = ApplyCcmWithAwbLocked(); err == ESP_OK) {
        (void)esp_isp_ccm_enable(isp_proc_);
    } else {
        ESP_LOGW(kTag, "ISP CCM configure failed: %s", esp_err_to_name(err));
    }

    isp_gamma_curve_points_t gamma_pts{};
    if (esp_isp_gamma_fill_curve_points(GammaOperator, &gamma_pts) == ESP_OK) {
        esp_err_t gerr = esp_isp_gamma_configure(isp_proc_, COLOR_COMPONENT_R, &gamma_pts);
        gerr = gerr == ESP_OK ? esp_isp_gamma_configure(isp_proc_, COLOR_COMPONENT_G, &gamma_pts) : gerr;
        gerr = gerr == ESP_OK ? esp_isp_gamma_configure(isp_proc_, COLOR_COMPONENT_B, &gamma_pts) : gerr;
        if (gerr == ESP_OK) {
            (void)esp_isp_gamma_enable(isp_proc_);
        }
    }

    ESP_RETURN_ON_ERROR(esp_isp_enable(isp_proc_), kTag, "enable ISP processor failed");
    isp_enabled_ = true;
    return ESP_OK;
}

esp_err_t D1001CameraController::EnsurePpaScratchLocked(size_t required_bytes) {
    const size_t aligned_bytes = AlignUp(required_bytes, cache_align_);
    if (ppa_scratch_ != nullptr && ppa_scratch_size_ >= aligned_bytes) {
        return ESP_OK;
    }
    if (ppa_scratch_ != nullptr) {
        heap_caps_free(ppa_scratch_);
        ppa_scratch_ = nullptr;
        ppa_scratch_size_ = 0U;
    }
    ppa_scratch_ =
        static_cast<uint8_t*>(heap_caps_aligned_alloc(cache_align_, aligned_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA));
    if (ppa_scratch_ == nullptr) {
        ESP_LOGE(kTag, "PPA scratch alloc %u bytes failed (spiram free=%u largest=%u)",
                 static_cast<unsigned>(aligned_bytes),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
        return ESP_ERR_NO_MEM;
    }
    std::memset(ppa_scratch_, 0, aligned_bytes);
    ppa_scratch_size_ = aligned_bytes;
    return ESP_OK;
}

esp_err_t D1001CameraController::StartPipelineLocked() {
    if (streaming_) {
        return ESP_OK;
    }
    if (!available_) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    // DW-GDMA channels share one private interrupt group ("dw_gdma0") bound on
    // Core 0 during MIPI-DSI display init. When a Guest task running on Core 1
    // starts the camera, dispatch pipeline creation synchronously onto Core 0 so
    // esp_intr_alloc_info joins the existing Core 0 group instead of returning
    // ESP_ERR_INVALID_STATE.
    if (xPortGetCoreID() != 0) {
        struct Core0StartArgs {
            D1001CameraController* self;
            esp_err_t err;
            SemaphoreHandle_t done;
        };
        SemaphoreHandle_t done = xSemaphoreCreateBinary();
        if (done == nullptr) {
            return ESP_ERR_NO_MEM;
        }
        Core0StartArgs args{this, ESP_FAIL, done};
        auto entry = [](void* param) {
            auto* a = static_cast<Core0StartArgs*>(param);
            a->err = a->self->StartPipelineLocked();
            xSemaphoreGive(a->done);
            vTaskDelete(nullptr);
        };
        const BaseType_t created = xTaskCreatePinnedToCore(entry, "d1001_cam_init", 6144, &args, 5, nullptr, 0);
        if (created != pdPASS) {
            vSemaphoreDelete(done);
            return ESP_ERR_NO_MEM;
        }
        xSemaphoreTake(done, portMAX_DELAY);
        vSemaphoreDelete(done);
        return args.err;
    }

    // Reset AE/AWB and triple-buffer state.
    ae_frame_counter_ = 0U;
    ae_exposure_lines_ = static_cast<float>(drivers::Sc2356::kDefaultExposureLines);
    ae_gain_ = 2.0F;
    awb_r_gain_ = 1.0F;
    awb_b_gain_ = 1.0F;

    portENTER_CRITICAL(&frame_mux_);
    writing_idx_ = -1;
    latest_idx_ = -1;
    locked_idx_ = -1;
    frame_seq_ = 0U;
    last_consumed_seq_ = 0U;
    portEXIT_CRITICAL(&frame_mux_);
    (void)xSemaphoreTake(frame_ready_sem_, 0);

    // 1. Create MIPI-CSI controller. Note: MIPI PHY LDO channel 3 (2.5 V) is
    // already active for the JD9365 MIPI-DSI panel on D1001.
    // On ESP-IDF 6.1, ISP converts sensor RAW8 -> RGB565 ahead of the CSI
    // bridge, and esp_cam_new_csi_ctlr rejects RAW8 -> RGB565 conversion on the
    // bridge itself; configure CSI bridge input/output both as RGB565 (bypass)
    // so DMA transfer length and buffer geometry match 16 bpp RGB565 on both
    // ESP32-P4 rev v1.x and v3.x.
    esp_cam_ctlr_csi_config_t csi_cfg{};
    csi_cfg.ctlr_id = 0;
    csi_cfg.clk_src = MIPI_CSI_PHY_CLK_SRC_DEFAULT;
    csi_cfg.h_res = kSensorWidth;
    csi_cfg.v_res = kSensorHeight;
    csi_cfg.data_lane_num = drivers::Sc2356::kMipiLaneCount;
    csi_cfg.lane_bit_rate_mbps = drivers::Sc2356::kMipiLaneBitRateMbps;
    csi_cfg.input_data_color_type = CAM_CTLR_COLOR_RGB565;
    csi_cfg.output_data_color_type = CAM_CTLR_COLOR_RGB565;
    csi_cfg.queue_items = 2;
    csi_cfg.byte_swap_en = false;
    csi_cfg.bk_buffer_dis = true;

    esp_err_t err = esp_cam_new_csi_ctlr(&csi_cfg, &csi_handle_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_cam_new_csi_ctlr failed: %s", esp_err_to_name(err));
        StopPipelineLocked();
        return err;
    }

    csi_buffer_size_ = AlignUp(static_cast<size_t>(kSensorWidth) * kSensorHeight * 2U, cache_align_);
    for (size_t i = 0U; i < kCsiBufferCount; ++i) {
        csi_buffers_[i] = static_cast<uint8_t*>(
            esp_cam_ctlr_alloc_buffer(csi_handle_, csi_buffer_size_, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA));
        if (csi_buffers_[i] == nullptr) {
            ESP_LOGE(kTag, "allocate CSI buffer %u (%u bytes) failed", static_cast<unsigned>(i),
                     static_cast<unsigned>(csi_buffer_size_));
            StopPipelineLocked();
            return ESP_ERR_NO_MEM;
        }
    }

    esp_cam_ctlr_evt_cbs_t cbs{};
    cbs.on_get_new_trans = OnGetNewTrans;
    cbs.on_trans_finished = OnTransFinished;
    err = esp_cam_ctlr_register_event_callbacks(csi_handle_, &cbs, this);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "register CSI callbacks failed: %s", esp_err_to_name(err));
        StopPipelineLocked();
        return err;
    }

    // 2. Register PPA SRM client for hardware rotation/scaling.
    ppa_client_config_t ppa_cfg{};
    ppa_cfg.oper_type = PPA_OPERATION_SRM;
    err = ppa_register_client(&ppa_cfg, &ppa_srm_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "register PPA SRM client failed: %s", esp_err_to_name(err));
        StopPipelineLocked();
        return err;
    }

    // 3. Enable CSI controller, bring up ISP (RAW8 -> RGB565), start CSI DMA,
    // then start SC2356 sensor streaming.
    err = esp_cam_ctlr_enable(csi_handle_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_cam_ctlr_enable failed: %s", esp_err_to_name(err));
        StopPipelineLocked();
        return err;
    }
    csi_enabled_ = true;

    err = ConfigureIspPipelineLocked();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "ConfigureIspPipelineLocked failed: %s", esp_err_to_name(err));
        StopPipelineLocked();
        return err;
    }

    err = esp_cam_ctlr_start(csi_handle_);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "esp_cam_ctlr_start failed: %s", esp_err_to_name(err));
        StopPipelineLocked();
        return err;
    }
    csi_started_ = true;

    err = sensor_.ConfigureRaw8_1280x720_30fps();
    if (err == ESP_OK) {
        err = sensor_.SetExposureAndGain(static_cast<uint32_t>(ae_exposure_lines_), ae_gain_);
    }
    if (err == ESP_OK) {
        err = sensor_.SetStreaming(true);
    }
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "SC2356 stream start failed: %s", esp_err_to_name(err));
        StopPipelineLocked();
        return err;
    }

    streaming_ = true;
    ESP_LOGI(kTag, "SC2356 CSI+ISP pipeline started (%ux%u @ 30fps)", static_cast<unsigned>(kSensorWidth),
             static_cast<unsigned>(kSensorHeight));
    return ESP_OK;
}

void D1001CameraController::StopPipelineLocked() {
    // Strictly reverse startup: stop sensor stream, stop and disable CSI DMA/ISRs
    // while ISP is still alive, tear down ISP, then delete the CSI controller.
    if (available_) {
        (void)sensor_.SetStreaming(false);
    }
    if (csi_handle_ != nullptr) {
        if (csi_started_) {
            (void)esp_cam_ctlr_stop(csi_handle_);
            csi_started_ = false;
        }
        if (csi_enabled_) {
            (void)esp_cam_ctlr_disable(csi_handle_);
            csi_enabled_ = false;
        }
    }
    if (isp_proc_ != nullptr) {
        if (isp_enabled_) {
            (void)esp_isp_disable(isp_proc_);
            isp_enabled_ = false;
        }
        (void)esp_isp_del_processor(isp_proc_);
        isp_proc_ = nullptr;
    }
    if (csi_handle_ != nullptr) {
        (void)esp_cam_ctlr_del(csi_handle_);
        csi_handle_ = nullptr;
    }
    if (ppa_srm_ != nullptr) {
        (void)ppa_unregister_client(ppa_srm_);
        ppa_srm_ = nullptr;
    }
    for (size_t i = 0U; i < kCsiBufferCount; ++i) {
        if (csi_buffers_[i] != nullptr) {
            heap_caps_free(csi_buffers_[i]);
            csi_buffers_[i] = nullptr;
        }
    }
    csi_buffer_size_ = 0U;
    if (ppa_scratch_ != nullptr) {
        heap_caps_free(ppa_scratch_);
        ppa_scratch_ = nullptr;
        ppa_scratch_size_ = 0U;
    }
    portENTER_CRITICAL(&frame_mux_);
    writing_idx_ = -1;
    latest_idx_ = -1;
    locked_idx_ = -1;
    portEXIT_CRITICAL(&frame_mux_);
    streaming_ = false;
}

esp_err_t D1001CameraController::WaitAndLockFrameLocked(uint32_t timeout_ms, int& locked_idx_out) {
    locked_idx_out = -1;
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(std::max<uint32_t>(1U, timeout_ms));
    for (;;) {
        int candidate = -1;
        portENTER_CRITICAL(&frame_mux_);
        if (latest_idx_ >= 0 && frame_seq_ != last_consumed_seq_) {
            candidate = latest_idx_;
            locked_idx_ = candidate;
            last_consumed_seq_ = frame_seq_;
        }
        portEXIT_CRITICAL(&frame_mux_);
        if (candidate >= 0) {
            locked_idx_out = candidate;
            return ESP_OK;
        }
        const TickType_t now = xTaskGetTickCount();
        if (static_cast<int32_t>(deadline - now) <= 0) {
            // Fall back to the latest frame even if already seen once, as long as
            // at least one frame has arrived since stream start.
            portENTER_CRITICAL(&frame_mux_);
            if (latest_idx_ >= 0) {
                candidate = latest_idx_;
                locked_idx_ = candidate;
            }
            portEXIT_CRITICAL(&frame_mux_);
            if (candidate >= 0) {
                locked_idx_out = candidate;
                return ESP_OK;
            }
            return ESP_ERR_TIMEOUT;
        }
        const TickType_t remain = deadline - now;
        (void)xSemaphoreTake(frame_ready_sem_, std::min<TickType_t>(remain, pdMS_TO_TICKS(50)));
    }
}

void D1001CameraController::UnlockFrameLocked() {
    portENTER_CRITICAL(&frame_mux_);
    locked_idx_ = -1;
    portEXIT_CRITICAL(&frame_mux_);
}

esp_err_t D1001CameraController::TransformFrameLocked(const uint8_t* src_1280x720, uint16_t dst_w, uint16_t dst_h,
                                                      bool portrait_rotate) {
    const size_t dst_bytes = static_cast<size_t>(dst_w) * dst_h * 2U;
    ESP_RETURN_ON_ERROR(EnsurePpaScratchLocked(dst_bytes), kTag, "allocate PPA scratch failed");

    const SrmGeometry geom = ComputeSrmGeometry(dst_w, dst_h, portrait_rotate);
    if (geom.out_offset_x > 0U || geom.out_offset_y > 0U) {
        std::memset(ppa_scratch_, 0, dst_bytes);
        (void)esp_cache_msync(ppa_scratch_, AlignUp(dst_bytes, cache_align_), ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }

    ppa_srm_oper_config_t srm{};
    srm.in.buffer = src_1280x720;
    srm.in.pic_w = kSensorWidth;
    srm.in.pic_h = kSensorHeight;
    srm.in.block_w = geom.in_block_w;
    srm.in.block_h = geom.in_block_h;
    srm.in.block_offset_x = geom.in_offset_x;
    srm.in.block_offset_y = geom.in_offset_y;
    srm.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

    srm.out.buffer = ppa_scratch_;
    srm.out.buffer_size = AlignUp(dst_bytes, cache_align_);
    srm.out.pic_w = dst_w;
    srm.out.pic_h = dst_h;
    srm.out.block_offset_x = geom.out_offset_x;
    srm.out.block_offset_y = geom.out_offset_y;
    srm.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;

    if (portrait_rotate) {
        // Matches Seeed reTerminal D1001 Camera.cpp orientation for the 800x1280
        // portrait display: 90-degree rotation + vertical mirror.
        srm.rotation_angle = PPA_SRM_ROTATION_ANGLE_90;
        srm.mirror_x = false;
        srm.mirror_y = true;
    } else {
        srm.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
        srm.mirror_x = false;
        srm.mirror_y = false;
    }
    srm.scale_x = geom.scale;
    srm.scale_y = geom.scale;
    srm.rgb_swap = false;
    srm.byte_swap = false;
    srm.mode = PPA_TRANS_MODE_BLOCKING;

    ESP_RETURN_ON_ERROR(ppa_do_scale_rotate_mirror(ppa_srm_, &srm), kTag, "PPA SRM failed");
    (void)esp_cache_msync(ppa_scratch_, AlignUp(dst_bytes, cache_align_), ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    return ESP_OK;
}

void D1001CameraController::UpdateAutoExposureAndWbLocked(const uint16_t* rgb565_le, uint16_t width, uint16_t height) {
    if (rgb565_le == nullptr || width < 32U || height < 32U) {
        return;
    }
    // SC2356 exposure/gain takes ~3 frames to apply; throttle updates to avoid
    // oscillation.
    if ((++ae_frame_counter_ % 4U) != 1U) {
        return;
    }

    constexpr uint32_t kGrid = 16U;
    uint64_t luma_sum = 0U;
    uint64_t weight_sum = 0U;
    uint64_t wb_r = 0U;
    uint64_t wb_g = 0U;
    uint64_t wb_b = 0U;
    uint32_t wb_count = 0U;

    for (uint32_t gy = 0U; gy < kGrid; ++gy) {
        const uint32_t py = ((2U * gy + 1U) * height) / (2U * kGrid);
        const uint16_t* row = rgb565_le + static_cast<size_t>(py) * width;
        for (uint32_t gx = 0U; gx < kGrid; ++gx) {
            const uint32_t px = ((2U * gx + 1U) * width) / (2U * kGrid);
            const uint16_t pix = row[px];
            const uint32_t r = (((pix >> 11U) & 0x1fU) * 255U) / 31U;
            const uint32_t g = (((pix >> 5U) & 0x3fU) * 255U) / 63U;
            const uint32_t b = ((pix & 0x1fU) * 255U) / 31U;
            const uint32_t y = (r * 77U + g * 150U + b * 29U) >> 8U;
            const bool center = (gx >= 4U && gx < 12U && gy >= 4U && gy < 12U);
            const uint32_t w = center ? 3U : 1U;
            luma_sum += static_cast<uint64_t>(y) * w;
            weight_sum += w;
            if (y >= 32U && y <= 220U) {
                wb_r += r;
                wb_g += g;
                wb_b += b;
                ++wb_count;
            }
        }
    }

    if (weight_sum == 0U) {
        return;
    }
    const float avg_luma = static_cast<float>(luma_sum) / static_cast<float>(weight_sum);
    constexpr float kTargetLuma = 118.0F;
    constexpr float kDeadband = 10.0F;

    if (std::fabs(avg_luma - kTargetLuma) > kDeadband) {
        const float ratio = std::clamp(kTargetLuma / std::max(avg_luma, 8.0F), 0.65F, 1.50F);
        // Smooth damping so exposure settles cleanly without hunting.
        const float step = 1.0F + (ratio - 1.0F) * 0.45F;
        float ev = ae_exposure_lines_ * ae_gain_ * step;
        constexpr float kMinEv = static_cast<float>(drivers::Sc2356::kMinExposureLines) * 1.0F;
        constexpr float kMaxEv = static_cast<float>(drivers::Sc2356::kMaxExposureLines) * 16.0F;
        ev = std::clamp(ev, kMinEv, kMaxEv);

        if (ev <= static_cast<float>(drivers::Sc2356::kMaxExposureLines)) {
            ae_exposure_lines_ = std::clamp(ev, static_cast<float>(drivers::Sc2356::kMinExposureLines),
                                            static_cast<float>(drivers::Sc2356::kMaxExposureLines));
            ae_gain_ = 1.0F;
        } else {
            ae_exposure_lines_ = static_cast<float>(drivers::Sc2356::kMaxExposureLines);
            ae_gain_ = std::clamp(ev / ae_exposure_lines_, 1.0F, 16.0F);
        }
        (void)sensor_.SetExposureAndGain(static_cast<uint32_t>(std::lround(ae_exposure_lines_)), ae_gain_);
    }

    // Gentle gray-world white balance update folded into ISP CCM.
    if (wb_count >= 24U && wb_r > 0U && wb_g > 0U && wb_b > 0U) {
        const float target_r =
            std::clamp(awb_r_gain_ * (static_cast<float>(wb_g) / static_cast<float>(wb_r)), 0.70F, 1.85F);
        const float target_b =
            std::clamp(awb_b_gain_ * (static_cast<float>(wb_g) / static_cast<float>(wb_b)), 0.70F, 1.85F);
        const float next_r = awb_r_gain_ + (target_r - awb_r_gain_) * 0.20F;
        const float next_b = awb_b_gain_ + (target_b - awb_b_gain_) * 0.20F;
        if (std::fabs(next_r - awb_r_gain_) > 0.015F || std::fabs(next_b - awb_b_gain_) > 0.015F) {
            awb_r_gain_ = next_r;
            awb_b_gain_ = next_b;
            (void)ApplyCcmWithAwbLocked();
        }
    }
}

int32_t D1001CameraController::StartPreview(uint16_t target_width, uint16_t target_height) {
    if (!available_ || lock_ == nullptr) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    if (target_width == 0U || target_height == 0U || target_width > 1280U || target_height > 1280U) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }
    xSemaphoreTake(lock_, portMAX_DELAY);
    preview_width_ = target_width;
    preview_height_ = target_height;
    const esp_err_t err = StartPipelineLocked();
    xSemaphoreGive(lock_);
    if (err == ESP_ERR_NO_MEM) {
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }
    return err == ESP_OK ? MICROPIXEL_STATUS_OK : MICROPIXEL_STATUS_INTERNAL;
}

int32_t D1001CameraController::CapturePreviewRgb565(uint8_t* dst_rgb565_le, size_t dst_capacity, uint16_t& out_width,
                                                    uint16_t& out_height, uint32_t timeout_ms) {
    if (!available_ || lock_ == nullptr) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    if (dst_rgb565_le == nullptr) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }

    xSemaphoreTake(lock_, portMAX_DELAY);
    if (!streaming_) {
        xSemaphoreGive(lock_);
        return MICROPIXEL_STATUS_STALE_STATE;
    }
    const size_t needed = static_cast<size_t>(preview_width_) * preview_height_ * 2U;
    if (dst_capacity < needed) {
        xSemaphoreGive(lock_);
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }

    int locked_idx = -1;
    esp_err_t err = WaitAndLockFrameLocked(timeout_ms, locked_idx);
    if (err == ESP_OK) {
        const bool portrait = preview_height_ >= preview_width_;
        err = TransformFrameLocked(csi_buffers_[locked_idx], preview_width_, preview_height_, portrait);
        UnlockFrameLocked();
        if (err == ESP_OK) {
            UpdateAutoExposureAndWbLocked(reinterpret_cast<const uint16_t*>(ppa_scratch_), preview_width_,
                                          preview_height_);
            std::memcpy(dst_rgb565_le, ppa_scratch_, needed);
            out_width = preview_width_;
            out_height = preview_height_;
        }
    }
    xSemaphoreGive(lock_);

    if (err == ESP_ERR_TIMEOUT) {
        return MICROPIXEL_STATUS_TIMEOUT;
    }
    if (err == ESP_ERR_NO_MEM) {
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }
    return err == ESP_OK ? MICROPIXEL_STATUS_OK : MICROPIXEL_STATUS_INTERNAL;
}

void D1001CameraController::StopPreview() {
    if (lock_ == nullptr) {
        return;
    }
    xSemaphoreTake(lock_, portMAX_DELAY);
    if (streaming_) {
        StopPipelineLocked();
        ESP_LOGI(kTag, "SC2356 CSI+ISP pipeline stopped");
    }
    xSemaphoreGive(lock_);
}

int32_t D1001CameraController::CaptureJpeg(uint16_t target_width, uint16_t target_height, uint8_t quality,
                                           uint32_t timeout_ms, device::CameraJpegBuffer& jpeg_out) {
    jpeg_out.Reset();
    if (!available_ || lock_ == nullptr) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    if (target_width == 0U || target_height == 0U || target_width > 1280U || target_height > 1280U) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }

    xSemaphoreTake(lock_, portMAX_DELAY);
    const bool was_streaming = streaming_;
    esp_err_t err = ESP_OK;
    if (!was_streaming) {
        err = StartPipelineLocked();
    }

    const bool portrait = target_height >= target_width;
    if (err == ESP_OK && !was_streaming) {
        // Warm up 6 frames (~200 ms) so SC2356 AE/AWB settles before taking a
        // cold-start still photo.
        for (int warm = 0; warm < 6; ++warm) {
            int idx = -1;
            err = WaitAndLockFrameLocked(std::max<uint32_t>(300U, timeout_ms / 4U), idx);
            if (err != ESP_OK) {
                break;
            }
            err = TransformFrameLocked(csi_buffers_[idx], target_width, target_height, portrait);
            UnlockFrameLocked();
            if (err != ESP_OK) {
                break;
            }
            UpdateAutoExposureAndWbLocked(reinterpret_cast<const uint16_t*>(ppa_scratch_), target_width, target_height);
        }
    }

    if (err == ESP_OK) {
        int idx = -1;
        err = WaitAndLockFrameLocked(timeout_ms, idx);
        if (err == ESP_OK) {
            err = TransformFrameLocked(csi_buffers_[idx], target_width, target_height, portrait);
            UnlockFrameLocked();
        }
    }

    if (err == ESP_OK) {
        jpeg_encoder_handle_t jpeg_enc = nullptr;
        jpeg_encode_engine_cfg_t eng_cfg{};
        eng_cfg.timeout_ms = static_cast<int>(std::clamp<uint32_t>(timeout_ms, 200U, 2000U));
        err = jpeg_new_encoder_engine(&eng_cfg, &jpeg_enc);
        if (err == ESP_OK) {
            const uint32_t raw_bytes = static_cast<uint32_t>(target_width) * target_height * 2U;
            jpeg_encode_memory_alloc_cfg_t tx_cfg{};
            tx_cfg.buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER;
            jpeg_encode_memory_alloc_cfg_t rx_cfg{};
            rx_cfg.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER;

            size_t tx_alloc = 0U;
            size_t rx_alloc = 0U;
            auto* tx_buf = static_cast<uint8_t*>(jpeg_alloc_encoder_mem(raw_bytes, &tx_cfg, &tx_alloc));
            auto* rx_buf = static_cast<uint8_t*>(
                jpeg_alloc_encoder_mem(std::max<size_t>(65536U, raw_bytes / 2U), &rx_cfg, &rx_alloc));
            if (tx_buf != nullptr && rx_buf != nullptr) {
                std::memcpy(tx_buf, ppa_scratch_, raw_bytes);
                jpeg_encode_cfg_t enc_cfg{};
                enc_cfg.width = target_width;
                enc_cfg.height = target_height;
                enc_cfg.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
                enc_cfg.sub_sample = JPEG_DOWN_SAMPLING_YUV422;
                enc_cfg.image_quality = std::clamp<uint32_t>(quality, 20U, 95U);

                uint32_t encoded_size = 0U;
                err = jpeg_encoder_process(jpeg_enc, &enc_cfg, tx_buf, raw_bytes, rx_buf,
                                           static_cast<uint32_t>(rx_alloc), &encoded_size);
                if (err == ESP_OK && encoded_size > 0U) {
                    auto* compact =
                        static_cast<uint8_t*>(heap_caps_malloc(encoded_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                    if (compact != nullptr) {
                        std::memcpy(compact, rx_buf, encoded_size);
                        jpeg_out = device::CameraJpegBuffer(compact, encoded_size, target_width, target_height,
                                                            ReleasePsramBuffer);
                    } else {
                        err = ESP_ERR_NO_MEM;
                    }
                }
            } else {
                err = ESP_ERR_NO_MEM;
            }
            heap_caps_free(tx_buf);
            heap_caps_free(rx_buf);
            (void)jpeg_del_encoder_engine(jpeg_enc);
        }
    }

    if (!was_streaming) {
        StopPipelineLocked();
    }
    xSemaphoreGive(lock_);

    if (err == ESP_ERR_TIMEOUT) {
        return MICROPIXEL_STATUS_TIMEOUT;
    }
    if (err == ESP_ERR_NO_MEM) {
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }
    return err == ESP_OK ? MICROPIXEL_STATUS_OK : MICROPIXEL_STATUS_INTERNAL;
}

}  // namespace micropixel::platform::reterminal_d1001
