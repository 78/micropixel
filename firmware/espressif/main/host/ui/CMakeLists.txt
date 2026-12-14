# Host-owned system UI models, routing, locale, and persisted settings.
list(APPEND micropixel_sources
    "host/ui/lvgl/square_common/app_management_ui.cpp"
    "host/ui/lvgl/square_common/appearance_ui.cpp"
    "host/ui/lvgl/square_common/default_keyboard.cpp"
    "host/ui/lvgl/square_common/guest_gesture_hint_ui.cpp"
    "host/ui/lvgl/square_common/hall_card_ui.cpp"
    "host/ui/lvgl/square_common/launch_screen_ui.cpp"
    "host/ui/lvgl/square_common/hall_cover_cache.cpp"
    "host/ui/lvgl/square_common/hall_cover_codec.cpp"
    "host/ui/lvgl/square_common/hall_cover_mask.cpp"
    "host/ui/lvgl/square_common/hall_error_dialog.cpp"
    "host/ui/lvgl/square_common/hall_scene_ui.cpp"
    "host/ui/lvgl/square_common/hall_transition_ui.cpp"
    "host/ui/lvgl/square_common/host_ui_theme.cpp"
    "host/ui/lvgl/square_common/power_management_ui.cpp"
    "host/ui/lvgl/square_common/remote_control_ui.cpp"
    "host/ui/lvgl/square_common/square_ui_state.cpp"
    "host/ui/lvgl/square_common/square_system_ui.cpp"
    "host/ui/lvgl/square_common/status_layer_ui.cpp"
    "host/ui/lvgl/square_common/status_layer_transition.cpp"
    "host/ui/lvgl/square_common/action_sheet_presenter.cpp"
    "host/ui/lvgl/square_common/system_detail_ui.cpp"
    "host/ui/lvgl/square_common/system_information_ui.cpp"
    "host/ui/lvgl/square_common/system_menu_ui.cpp"
    "host/ui/lvgl/square_common/virtualized_hall_policy.cpp"
    "host/ui/lvgl/square_common/wifi_settings_ui.cpp"
    "host/ui/lvgl/square_common/icons/wifi_status_icons.c"
    "host/ui/lvgl/square_common/icons/cellular_status_icons.c"
    "host/ui/system_gesture_router.cpp"
    "host/ui/system_locale.cpp"
    "host/ui/system_settings_store.cpp"
    "host/ui/system_shell.cpp"
)

if(CONFIG_MICROPIXEL_POWER_KEY_MENU)
    list(APPEND micropixel_sources "host/ui/lvgl/square_common/power_menu_ui.cpp")
endif()
