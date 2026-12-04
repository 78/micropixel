// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "device/contracts/graphics.hpp"
#include "host/ui/lvgl/square_common/square_presentation.hpp"
#include "platform/audio/audio_engine.hpp"
#include "platform/boards/candis/display/display_pipeline.hpp"
#include "platform/lvgl/display/display_pipeline.hpp"
#include "platform/lvgl/guest_graphics_engine.hpp"

namespace micropixel::platform::candis {

// Hardware presentation roles of the Candis panel for the square system UI: screenshot,
// brightness and master volume. Transitions are left to the Host's LVGL path; the panel
// keeps its image in controller memory and has no framebuffers to flip.
class CandisPresentation final : public host_ui::lvgl::square_common::SquarePresentation,
                                 public host_ui::lvgl::square_common::ScreenCapture,
                                 public host_ui::lvgl::square_common::BrightnessControl,
                                 public host_ui::lvgl::square_common::VolumeControl {
   public:
    CandisPresentation(CandisDisplayPipeline& pipeline, lvgl::GuestGraphicsEngine& guest_graphics)
        : pipeline_(pipeline), guest_graphics_(guest_graphics) {}
    void BindAudioEngine(audio::AudioEngine& audio) { audio_ = &audio; }

    [[nodiscard]] host_ui::lvgl::square_common::ScreenCapture* Capture() override { return this; }
    [[nodiscard]] host_ui::lvgl::square_common::BrightnessControl* Brightness() override { return this; }
    [[nodiscard]] host_ui::lvgl::square_common::VolumeControl* Volume() override { return this; }

    // Screenshot for Remote Control and USB development control. While the presenter
    // scans a Guest frame out directly the shadow does not follow the panel, so the
    // frame on the panel is read instead.
    [[nodiscard]] std::expected<host_ui::ScreenCapture, host_ui::SystemUiError> CaptureScreenJpeg() override;
    void ApplyBrightness(uint8_t percent) override;
    void ApplyVolume(uint8_t percent) override;

   private:
    CandisDisplayPipeline& pipeline_;
    lvgl::GuestGraphicsEngine& guest_graphics_;
    audio::AudioEngine* audio_{};
};

}  // namespace micropixel::platform::candis
