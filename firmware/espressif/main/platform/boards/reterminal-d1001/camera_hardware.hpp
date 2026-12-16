// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

#include "device/contracts/camera.hpp"
#include "driver/i2c_master.h"
#include "driver/isp.h"
#include "driver/ppa.h"
#include "esp_cam_ctlr.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "platform/buses/i2c_executor.hpp"
#include "platform/drivers/camera/sc2356.hpp"

namespace micropixel::platform::reterminal_d1001 {

// Seeed reTerminal D1001 camera controller: SmartSens SC2356 over 1-lane
// MIPI-CSI + ESP32-P4 ISP (RAW8 -> RGB565) + PPA SRM + hardware JPEG encoder.
//
// CSI/ISP/PPA buffers are allocated lazily while streaming or capturing a still
// image, so idle PSRAM remains free for large WAMR/Lua apps.
class D1001CameraController final : public device::Camera {
   public:
    D1001CameraController() = default;
    D1001CameraController(const D1001CameraController&) = delete;
    D1001CameraController& operator=(const D1001CameraController&) = delete;
    ~D1001CameraController() override;

    // Probes the SC2356 sensor on shared I2C0 through `i2c_executor`. The
    // camera power/reset rails must already be enabled via BoardHardware.
    [[nodiscard]] esp_err_t Initialize(i2c_master_bus_handle_t i2c_bus, buses::I2cExecutor& i2c_executor);

    [[nodiscard]] bool Available() const override { return available_; }
    [[nodiscard]] int32_t GetInfo(device::CameraInfo& info_out) const override;
    [[nodiscard]] int32_t StartPreview(uint16_t target_width, uint16_t target_height) override;
    [[nodiscard]] int32_t CapturePreviewRgb565(uint8_t* dst_rgb565_le, size_t dst_capacity, uint16_t& out_width,
                                               uint16_t& out_height, uint32_t timeout_ms) override;
    void StopPreview() override;
    [[nodiscard]] int32_t CaptureJpeg(uint16_t target_width, uint16_t target_height, uint8_t quality,
                                      uint32_t timeout_ms, device::CameraJpegBuffer& jpeg_out) override;

   private:
    static constexpr size_t kCsiBufferCount = 3U;

    static bool IRAM_ATTR OnGetNewTrans(esp_cam_ctlr_handle_t handle, esp_cam_ctlr_trans_t* trans, void* user_data);
    static bool IRAM_ATTR OnTransFinished(esp_cam_ctlr_handle_t handle, esp_cam_ctlr_trans_t* trans, void* user_data);

    [[nodiscard]] esp_err_t StartPipelineLocked();
    void StopPipelineLocked();
    [[nodiscard]] esp_err_t ConfigureIspPipelineLocked();
    [[nodiscard]] esp_err_t ApplyCcmWithAwbLocked();
    [[nodiscard]] esp_err_t EnsurePpaScratchLocked(size_t required_bytes);
    [[nodiscard]] esp_err_t WaitAndLockFrameLocked(uint32_t timeout_ms, int& locked_idx_out);
    void UnlockFrameLocked();
    [[nodiscard]] esp_err_t TransformFrameLocked(const uint8_t* src_1280x720, uint16_t dst_w, uint16_t dst_h,
                                                 bool portrait_rotate);
    void UpdateAutoExposureAndWbLocked(const uint16_t* rgb565_le, uint16_t width, uint16_t height);

    drivers::Sc2356 sensor_{};
    SemaphoreHandle_t lock_{};
    SemaphoreHandle_t frame_ready_sem_{};
    portMUX_TYPE frame_mux_ = portMUX_INITIALIZER_UNLOCKED;

    esp_cam_ctlr_handle_t csi_handle_{};
    isp_proc_handle_t isp_proc_{};
    ppa_client_handle_t ppa_srm_{};

    uint8_t* csi_buffers_[kCsiBufferCount]{};
    size_t csi_buffer_size_{};
    uint8_t* ppa_scratch_{};
    size_t ppa_scratch_size_{};
    size_t cache_align_{64U};

    int writing_idx_{-1};
    int latest_idx_{-1};
    int locked_idx_{-1};
    uint32_t frame_seq_{};
    uint32_t last_consumed_seq_{};

    uint16_t preview_width_{480U};
    uint16_t preview_height_{480U};
    bool available_{};
    bool streaming_{};
    bool csi_enabled_{};
    bool csi_started_{};
    bool isp_enabled_{};

    // Lightweight AE/AWB state (updated every few frames while streaming).
    uint32_t ae_frame_counter_{};
    float ae_exposure_lines_{static_cast<float>(drivers::Sc2356::kDefaultExposureLines)};
    float ae_gain_{2.0F};
    float awb_r_gain_{1.0F};
    float awb_b_gain_{1.0F};
};

}  // namespace micropixel::platform::reterminal_d1001
