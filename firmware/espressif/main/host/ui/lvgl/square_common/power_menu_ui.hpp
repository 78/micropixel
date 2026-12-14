// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

#include "host/ui/lvgl/square_common/system_page_layout.hpp"
#include "host/ui/system_ui.hpp"
#include "lvgl.h"

namespace micropixel::host_ui::lvgl::square_common {

class ActionSheetPresenter;

// The sheet a long press of the power key opens: the power actions of the board, over
// whatever is on the screen. It is created on the display's top layer, so it shows over the Hall
// and over a suspended Guest App alike. A touch on the scrim around it dismisses it; each
// choice answers the Host once through the sink it was shown with.
class PowerMenuUi final {
   public:
    PowerMenuUi() = default;
    PowerMenuUi(const PowerMenuUi&) = delete;
    PowerMenuUi& operator=(const PowerMenuUi&) = delete;

    using FramePresenter = bool (*)(void* context, lv_display_t* display);
    void SetFramePresenter(FramePresenter presenter, void* context) {
        present_frame_ = presenter;
        present_context_ = context;
    }
    [[nodiscard]] bool ShowLocked(ActionSheetPresenter& presenter, const SystemPageLayout& layout, lv_obj_t* layer,
                                  host_ui::SystemUiActionSink action_sink, void* action_context);
    void DismissLocked();
    [[nodiscard]] bool Shown() const { return overlay_ != nullptr; }
    [[nodiscard]] void* ActionContext() const { return action_context_; }

   private:
    static void SelectEvent(lv_event_t* event);
    static void CancelEvent(lv_event_t* event);
    // The scene under the menu went away and took the scrim with it.
    static void DeletedEvent(lv_event_t* event);
    void Answer(host_ui::SystemUiActionType type, uint32_t value = 0U);

    FramePresenter present_frame_{};
    void* present_context_{};
    lv_obj_t* overlay_{};
    host_ui::SystemUiActionSink action_sink_{};
    void* action_context_{};
};

}  // namespace micropixel::host_ui::lvgl::square_common
