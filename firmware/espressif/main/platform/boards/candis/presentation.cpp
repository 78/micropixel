// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/presentation.hpp"

#include <cinttypes>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "platform/lvgl/display/screen_capture.hpp"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_capture";

// Adapts the pipeline's borrowed canonical frame to the JPEG encoder.
struct CanonicalCapture final {
    lv_display_t* display{};
    uint32_t width{};
    uint32_t height{};
    std::expected<host_ui::ScreenCapture, host_ui::SystemUiError> result{
        std::unexpected(host_ui::SystemUiError::kUnavailable)};
};

bool EncodeCanonical(void* context, const lvgl::DisplayCaptureSource& source) {
    auto& capture = *static_cast<CanonicalCapture*>(context);
    capture.result = lvgl::CaptureScreenJpeg(capture.display, capture.width, capture.height, source);
    return capture.result.has_value();
}

}  // namespace

std::expected<host_ui::ScreenCapture, host_ui::SystemUiError> CandisPresentation::CaptureScreenJpeg() {
    const auto width = static_cast<uint32_t>(pipeline_.Geometry().width);
    const auto height = static_cast<uint32_t>(pipeline_.Geometry().height);
    lv_display_t* display = pipeline_.display();
    ESP_RETURN_ON_FALSE(display != nullptr, std::unexpected(host_ui::SystemUiError::kUnavailable), kTag,
                        "display is not bound");

    static const bool kReady = true;
    graphics::ConstPixelSurface surface{};
    if (guest_graphics_.DirectlyScannedAppSurface(surface) && surface.format == graphics::SurfacePixelFormat::kRgb565) {
        return lvgl::CaptureScreenJpeg(display, width, height,
                                       {.pixels = surface.pixels,
                                        .stride = surface.stride,
                                        .format = lvgl::DisplayCapturePixelFormat::kRgb565,
                                        .ready = &kReady});
    }
    if (guest_graphics_.DirectSurfaceActive()) {
        // The presenter copies the front buffer into a temporary frame while it still
        // owns it; the copy is encoded and released here.
        const size_t stride = static_cast<size_t>(width) * 2U;
        auto* frame = static_cast<uint8_t*>(heap_caps_malloc(stride * height, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (frame != nullptr) {
            std::expected<host_ui::ScreenCapture, host_ui::SystemUiError> result =
                std::unexpected(host_ui::SystemUiError::kUnavailable);
            if (guest_graphics_.CaptureDirectSurfaceFront(frame, static_cast<uint32_t>(stride), width, height)) {
                result = lvgl::CaptureScreenJpeg(display, width, height,
                                                 {.pixels = frame,
                                                  .stride = static_cast<uint32_t>(stride),
                                                  .format = lvgl::DisplayCapturePixelFormat::kRgb565,
                                                  .ready = &kReady});
            }
            heap_caps_free(frame);
            if (result.has_value()) {
                return result;
            }
        }
        // LVGL owns the panel whenever a system layer is shown over the App: the power
        // menu, the status layer, an action sheet. The presenter has no front to copy then,
        // and what the panel shows, the App's last frame under that layer, is in its shadow.
    }
    CanonicalCapture capture{.display = display, .width = width, .height = height};
    if (!pipeline_.CaptureCanonical(EncodeCanonical, &capture)) {
        return std::unexpected(host_ui::SystemUiError::kUnavailable);
    }
    return std::move(capture.result);
}

void CandisPresentation::ApplyBrightness(uint8_t percent) {
    const esp_err_t status = pipeline_.SetBrightness(static_cast<uint32_t>(percent) * 100U);
    if (status != ESP_OK) {
        ESP_LOGW(kTag, "could not set display brightness: %s", esp_err_to_name(status));
    }
}

void CandisPresentation::ApplyVolume(uint8_t percent) {
    if (audio_ != nullptr) {
        audio_->SetMasterVolumePercent(percent);
    }
}

}  // namespace micropixel::platform::candis
