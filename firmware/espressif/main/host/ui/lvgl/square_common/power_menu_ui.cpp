// SPDX-License-Identifier: Apache-2.0
#include "host/ui/lvgl/square_common/power_menu_ui.hpp"

#include <array>
#include <cstdint>

#include "host/ui/lvgl/square_common/action_sheet_presenter.hpp"
#include "host/ui/lvgl/square_common/host_ui_theme.hpp"
#include "host/ui/lvgl/square_common/system_detail_ui_internal.hpp"

namespace micropixel::host_ui::lvgl::square_common {
namespace {

// The choices in the order the sheet lists them.
struct Choice final {
    host_strings::Id text;
    uint32_t value;
};

constexpr std::array<Choice, 3U> kChoices{{
    {.text = host_strings::Id::kUiPowerOff, .value = static_cast<uint32_t>(host_ui::PowerMenuChoice::kPowerOff)},
    {.text = host_strings::Id::kUiRestart, .value = static_cast<uint32_t>(host_ui::PowerMenuChoice::kRestart)},
    {.text = host_strings::Id::kUiTransportMode,
     .value = static_cast<uint32_t>(host_ui::PowerMenuChoice::kTransportMode)},
}};

}  // namespace

bool PowerMenuUi::ShowLocked(ActionSheetPresenter& presenter, const SystemPageLayout& layout, lv_obj_t* layer,
                             host_ui::SystemUiActionSink action_sink, void* action_context) {
    DismissLocked();
    lv_obj_t* sheet = system_detail_internal::CreateActionSheet(presenter, nullptr, nullptr, layout, layer, CancelEvent,
                                                                this, theme::kStrongBorder, &overlay_, false);
    lv_obj_add_event_cb(overlay_, DeletedEvent, LV_EVENT_DELETE, this);
    for (const Choice& choice : kChoices) {
        lv_obj_t* button = system_detail_internal::Button(layout, sheet, UiText(choice.text));
        lv_obj_set_user_data(button, reinterpret_cast<void*>(static_cast<uintptr_t>(choice.value)));
        lv_obj_add_event_cb(button, SelectEvent, LV_EVENT_SHORT_CLICKED, this);
    }
    lv_obj_move_foreground(overlay_);
    lv_obj_update_layout(overlay_);
    (void)lv_obj_invalidate(overlay_);
    lv_display_t* display = lv_obj_get_display(layer);
    if (present_frame_ == nullptr) {
        lv_refr_now(display);
    } else if (!present_frame_(present_context_, display)) {
        DismissLocked();
        return false;
    }
    action_sink_ = action_sink;
    action_context_ = action_context;
    return true;
}

void PowerMenuUi::DismissLocked() {
    if (overlay_ == nullptr) {
        return;
    }
    lv_obj_t* const overlay = overlay_;
    action_sink_ = nullptr;
    action_context_ = nullptr;
    overlay_ = nullptr;
    lv_obj_delete(overlay);
}

void PowerMenuUi::Answer(host_ui::SystemUiActionType type, uint32_t value) {
    if (action_sink_ != nullptr) {
        action_sink_(action_context_, host_ui::SystemUiAction{.type = type, .value = value});
    }
}

void PowerMenuUi::SelectEvent(lv_event_t* event) {
    auto& menu = *static_cast<PowerMenuUi*>(lv_event_get_user_data(event));
    const auto value =
        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(event))));
    menu.Answer(host_ui::SystemUiActionType::kPowerMenuSelection, value);
}

void PowerMenuUi::CancelEvent(lv_event_t* event) {
    static_cast<PowerMenuUi*>(lv_event_get_user_data(event))->Answer(host_ui::SystemUiActionType::kDismissPowerMenu);
}

void PowerMenuUi::DeletedEvent(lv_event_t* event) {
    auto& menu = *static_cast<PowerMenuUi*>(lv_event_get_user_data(event));
    if (menu.overlay_ == lv_event_get_target_obj(event)) {
        menu.overlay_ = nullptr;
        menu.action_sink_ = nullptr;
        menu.action_context_ = nullptr;
    }
}

}  // namespace micropixel::host_ui::lvgl::square_common
