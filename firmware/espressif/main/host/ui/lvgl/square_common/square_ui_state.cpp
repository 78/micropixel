#include "host/ui/lvgl/square_common/square_ui_state.hpp"

#include <algorithm>
#include <cinttypes>

#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "host/ui/gesture_thresholds.hpp"
#include "host/ui/lvgl/square_common/hall_card_ui.hpp"
#include "host/ui/lvgl/square_common/host_ui_theme.hpp"
#include "host/ui/lvgl/square_common/launch_screen_ui.hpp"
#include "platform/lvgl/display/scanout_arbiter.hpp"
#include "platform/lvgl/fonts/font_registry.hpp"
#include "platform/lvgl/fonts/system_fonts.hpp"
#include "platform/lvgl/lvgl_wakeup.hpp"
#include "platform/memory/ext_ram_bss.hpp"
#include "sdkconfig.h"
#include "src/core/lv_refr_private.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "src/misc/cache/instance/lv_image_header_cache.h"

namespace micropixel::host_ui::lvgl::square_common {
namespace {

#if CONFIG_MICROPIXEL_APP_SURFACE_TELEMETRY_LOG
// Shared with the Guest task's telemetry lines so log readers can grep one tag.
constexpr const char* kPerfTag = "perf";
#endif

MICROPIXEL_EXT_RAM_BSS SquareSystemUiHallStorage g_hall_storage;

void StyleFullscreen(lv_obj_t* object, uint32_t background, int32_t width, int32_t height) {
    lv_obj_set_pos(object, 0, 0);
    lv_obj_set_size(object, width, height);
    lv_obj_set_style_pad_all(object, 0, 0);
    lv_obj_set_style_border_width(object, 0, 0);
    lv_obj_set_style_radius(object, 0, 0);
    lv_obj_set_style_bg_color(object, lv_color_hex(background), 0);
    lv_obj_set_style_bg_opa(object, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(object, false);
    lv_obj_set_clickable(object, false);
}

uint32_t BitmapPixelRgb888(const device::BitmapView& bitmap, uint32_t x, uint32_t y) {
    const uint8_t* pixel = bitmap.data + static_cast<size_t>(y) * bitmap.stride + static_cast<size_t>(x) * 3U;
    return (static_cast<uint32_t>(pixel[2]) << 16U) | (static_cast<uint32_t>(pixel[1]) << 8U) |
           static_cast<uint32_t>(pixel[0]);
}

uint32_t LaunchBackgroundRgb888(const device::BitmapView& bitmap) {
    const uint32_t top_left = BitmapPixelRgb888(bitmap, 0U, 0U);
    const uint32_t top_right = BitmapPixelRgb888(bitmap, bitmap.width - 1U, 0U);
    const uint32_t bottom_left = BitmapPixelRgb888(bitmap, 0U, bitmap.height - 1U);
    const uint32_t bottom_right = BitmapPixelRgb888(bitmap, bitmap.width - 1U, bitmap.height - 1U);
    if (top_left == top_right || top_left == bottom_left || top_left == bottom_right) {
        return top_left;
    }
    if (top_right == bottom_left || top_right == bottom_right) {
        return top_right;
    }
    return bottom_left == bottom_right ? bottom_left : top_left;
}

void DropLaunchImageCacheLocked(lv_image_dsc_t& descriptor) {
    if (descriptor.data != nullptr) {
        // Variable images are cached by the descriptor address. The launch
        // descriptor is a long-lived member while its PSRAM pixel allocation
        // belongs to one AppSession, so clearing/reusing the descriptor without
        // dropping both caches can resurrect pixels freed by the prior App.
        lv_image_cache_drop(&descriptor);
        lv_image_header_cache_drop(&descriptor);
        descriptor = {};
    }
}

}  // namespace

SquareSystemUiState::SquareSystemUiState(device::Input& physical_input,
                                         platform::lvgl::GuestGraphicsEngine& guest_graphics,
                                         StatusLayerTransition& transition,
                                         const SquareSystemUiProfile& selected_profile)
    : profile(selected_profile),
      status_layer_ui(profile.system_page, profile.status_layer_layout),
      action_sheets(transition),
      system_menu_ui(profile.system_page, action_sheets),
      system_detail_ui(profile.system_page, action_sheets),
      wifi_settings_ui(action_sheets),
      input_router(physical_input, static_cast<uint16_t>(profile.square.width),
                   static_cast<uint16_t>(profile.square.height)),
      hall_cover_cache({.target_size = static_cast<uint32_t>(HallCardCoverSize(profile.hall_card)),
                        .corner_radius = static_cast<uint32_t>(profile.hall_card.radius),
                        .top_background_rgb = theme::kHallBackground}),
      hall_cover_descriptors(g_hall_storage.cover_descriptors),
      hall_cover_sources(g_hall_storage.cover_sources),
      hall_idle_cover_sources(g_hall_storage.idle_cover_sources),
      hall_app_presentations(g_hall_storage.app_presentations),
      hall_cards(g_hall_storage.cards),
      hall_cover_images(g_hall_storage.cover_images),
      hall_cover_placeholders(g_hall_storage.cover_placeholders),
      hall_install_progress_arcs(g_hall_storage.install_progress_arcs),
      hall_install_progress_labels(g_hall_storage.install_progress_labels),
      hall_card_press_overlays(g_hall_storage.card_press_overlays),
      hall_app_running(g_hall_storage.app_running),
      guest_graphics_(guest_graphics),
      transition_(transition) {
    guest_gesture_hint_ui.Bind(&guest_graphics_);
}

void SquareSystemUiState::BindHallReset(ResetHallCallback reset, void* context) {
    reset_hall_locked_ = reset;
    reset_hall_context_ = context;
}

void SquareSystemUiState::BindThemeChanged(ThemeChangedCallback changed, void* context) {
    theme_changed_locked_ = changed;
    theme_changed_context_ = context;
}

void SquareSystemUiState::BindBeforeLaunchPresentation(PrepareHardwareCallback prepare_locked, void* context) {
    before_launch_presentation_locked_ = prepare_locked;
    before_launch_presentation_context_ = context;
}

void SquareSystemUiState::BindBeforeRootRelease(PrepareHardwareCallback prepare_locked, void* context) {
    before_root_release_locked_ = prepare_locked;
    before_root_release_context_ = context;
}

void SquareSystemUiState::BindBackgroundExecutor(work::BackgroundExecutor& executor) {
    hall_cover_cache.BindBackgroundExecutor(executor);
}

esp_err_t SquareSystemUiState::InitializeLocked(lv_display_t* initialized_display) {
    if (initialized_display == nullptr || display != nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    display = initialized_display;
    const esp_err_t font_status = platform::lvgl::InitializeSystemFonts();
    if (font_status != ESP_OK) {
        display = nullptr;
        return font_status;
    }
    if (!theme::Install(display)) {
        display = nullptr;
        return ESP_ERR_NO_MEM;
    }
    const esp_err_t status = host_pointer.InitializeLocked(
        display, [](void* context) { static_cast<WifiSettingsUi*>(context)->PointerReleased(); }, &wifi_settings_ui);
    if (status != ESP_OK) {
        display = nullptr;
        return status;
    }
    const uint8_t layer_gesture_distance =
        gesture_thresholds::ScaleExtentToUint8(profile.square.height, gesture_thresholds::kLayerGestureDistance);
    const uint8_t layer_gesture_min_velocity =
        gesture_thresholds::ScaleExtentToUint8(profile.square.height, gesture_thresholds::kLayerGestureMinVelocity);
    lv_indev_set_gesture_min_distance(host_pointer.indev(), layer_gesture_distance);
    lv_indev_set_gesture_min_velocity(host_pointer.indev(), layer_gesture_min_velocity);
    ShowStartingScreenLocked();
    return ESP_OK;
}

platform::lvgl::GuestGraphicsHooks SquareSystemUiState::GraphicsHooks() {
    return {
        .context = this,
        .show_launch_bitmap =
            [](void* context, const device::BitmapView& bitmap) {
                return static_cast<SquareSystemUiState*>(context)->ShowLaunchBitmap(bitmap);
            },
        .dismiss_launch_bitmap =
            [](void* context) { (void)static_cast<SquareSystemUiState*>(context)->DismissLaunchBitmap(); },
    };
}

platform::lvgl::GuestPresentationHooks SquareSystemUiState::GuestFrameHooks() {
    return {
        .context = this,
        .prepare_frame_locked =
            [](void* context, lv_obj_t* guest_frame, bool created_guest_frame, bool& needs_present) {
                static_cast<SquareSystemUiState*>(context)->PrepareGuestFrameLocked(guest_frame, created_guest_frame,
                                                                                    needs_present);
            },
    };
}

lv_obj_t* SquareSystemUiState::EnsureRootLocked(uint32_t background) {
    if (root == nullptr) {
        root = lv_obj_create(lv_screen_active());
        if (root != nullptr) {
            StyleFullscreen(root, background, static_cast<int32_t>(profile.square.width),
                            static_cast<int32_t>(profile.square.height));
        }
    }
    return root;
}

lv_obj_t* SquareSystemUiState::PrepareSystemPageRootLocked() {
    lv_obj_t* page_root = EnsureRootLocked(theme::kMenuBackground);
    if (page_root == nullptr) {
        return nullptr;
    }
    ResetHallLocked();
    lv_obj_clean(page_root);
    lv_obj_set_style_bg_color(page_root, lv_color_hex(theme::kMenuBackground), 0);
    DropLaunchBitmapLocked();
    return page_root;
}

void SquareSystemUiState::DeleteRootLocked() {
    DropLaunchBitmapLocked();
    if (root != nullptr) {
        ResetHallLocked();
        lv_obj_delete(root);
        root = nullptr;
    }
    hall_scene_ui.ResetLocked();
}

void SquareSystemUiState::DropLaunchBitmapLocked() {
    launch_screen_visible_ = false;
    DropLaunchImageCacheLocked(launch_image_descriptor);
}

void SquareSystemUiState::ResetHallPresentationLocked() { ResetHallLocked(); }

std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowShutdown(PrepareHardwareCallback prepare_locked,
                                                                              void* prepare_context) {
    hall_cover_cache.Pause();
    if (display == nullptr || esp_lv_adapter_lock(-1) != ESP_OK) {
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    SetHostPointerEnabledLocked(false);
    if (prepare_locked != nullptr) {
        prepare_locked(prepare_context);
    }
    UnbindHostPointerTouchSink();
    hall_action_sink = nullptr;
    hall_action_context = nullptr;
    if (EnsureRootLocked(theme::kLoadingBackground) == nullptr) {
        esp_lv_adapter_unlock();
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    ResetHallLocked();
    lv_obj_clean(root);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_set_style_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(root, lv_color_hex(theme::kLoadingBackground), 0);
    lv_obj_t* label = lv_label_create(root);
    lv_label_set_text(label, "Shutting down...");
    lv_obj_set_style_text_color(label, lv_color_hex(theme::kLoadingText), 0);
    lv_obj_set_style_text_font(label, platform::lvgl::BuiltinLatinFont(platform::lvgl::SystemFontRole::kTitle), 0);
    lv_obj_center(label);
    lv_obj_move_foreground(root);
    platform::lvgl::RequestDisplayRefresh(display);
    esp_lv_adapter_unlock();
    return {};
}

#if CONFIG_MICROPIXEL_POWER_KEY_MENU
std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowPowerMenu(host_ui::SystemUiActionSink action_sink,
                                                                               void* action_context) {
    if (display == nullptr) {
        return std::unexpected(host_ui::SystemUiError::kUnavailable);
    }
    // Acquire before locking LVGL: yielding exclusive scanout may need the
    // presenter to composite its last Guest frame under the same LVGL lock.
    const platform::lvgl::SystemScanoutScope scanout_scope;
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    // Leaving a settings page can keep its rendered root as a backdrop after unbinding input.
    power_menu_borrowed_pointer_ = !input_router.HasTouchSink(this);
    SetHostPointerEnabledLocked(false);
    if (!power_menu_ui.ShowLocked(action_sheets, profile.system_page, lv_display_get_layer_top(display), action_sink,
                                  action_context)) {
        SetHostPointerEnabledLocked(!power_menu_borrowed_pointer_);
        power_menu_borrowed_pointer_ = false;
        platform::lvgl::RequestDisplayRefresh(display);
        esp_lv_adapter_unlock();
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    SetHostPointerEnabledLocked(true);
    esp_lv_adapter_unlock();
    if (power_menu_borrowed_pointer_) {
        BindPageInput(action_sink, action_context);
    }
    return {};
}

void SquareSystemUiState::DismissPowerMenu() {
    if (display == nullptr || (!power_menu_borrowed_pointer_ && !power_menu_ui.Shown())) {
        return;
    }
    const platform::lvgl::SystemScanoutScope scanout_scope;
    if (power_menu_borrowed_pointer_) {
        power_menu_borrowed_pointer_ = false;
        UnbindPageInput(power_menu_ui.ActionContext());
    }
    if (display == nullptr || !power_menu_ui.Shown() || esp_lv_adapter_lock(-1) != ESP_OK) {
        return;
    }
    power_menu_ui.DismissLocked();
    platform::lvgl::RequestDisplayRefresh(display);
    esp_lv_adapter_unlock();
}
#endif

void SquareSystemUiState::ShowStartingScreenLocked() {
    lv_obj_t* starting_root = EnsureRootLocked(theme::kLoadingBackground);
    if (starting_root != nullptr) {
        ResetHallLocked();
        lv_obj_clean(starting_root);
        lv_obj_set_style_bg_color(starting_root, lv_color_hex(theme::kLoadingBackground), 0);
        lv_obj_t* label = lv_label_create(starting_root);
        lv_label_set_text(label, "Starting MicroPixel...");
        lv_obj_set_style_text_color(label, lv_color_hex(theme::kLoadingText), 0);
        lv_obj_set_style_text_font(label, platform::lvgl::BuiltinLatinFont(platform::lvgl::SystemFontRole::kTitle), 0);
        lv_obj_center(label);
        platform::lvgl::RequestDisplayRefresh(display);
    }
}

int32_t SquareSystemUiState::ShowLaunchBitmap(const device::BitmapView& bitmap) {
    const uint32_t bytes_per_pixel = bitmap.pixel_format == MICROPIXEL_PIXEL_FORMAT_BGRA8888 ? 4U : 3U;
    const uint64_t minimum_stride = static_cast<uint64_t>(bitmap.width) * bytes_per_pixel;
    const uint64_t required_size = static_cast<uint64_t>(bitmap.stride) * bitmap.height;
    if (display == nullptr || root == nullptr || bitmap.data == nullptr ||
        (!esp_ptr_in_drom(bitmap.data) && !esp_ptr_external_ram(bitmap.data)) ||
        (bitmap.pixel_format != MICROPIXEL_PIXEL_FORMAT_BGR888 &&
         bitmap.pixel_format != MICROPIXEL_PIXEL_FORMAT_BGRA8888) ||
        bitmap.width == 0U || bitmap.height == 0U ||
        (!profile.scale_oversized_launch_bitmap &&
         (bitmap.width > profile.square.width || bitmap.height > profile.square.height)) ||
        bitmap.stride < minimum_stride || bitmap.size != required_size) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }
    if (esp_ptr_external_ram(bitmap.data)) {
        lv_draw_buf_t draw_buffer{};
        if (lv_draw_buf_init(&draw_buffer, bitmap.width, bitmap.height,
                             bitmap.pixel_format == MICROPIXEL_PIXEL_FORMAT_BGRA8888 ? LV_COLOR_FORMAT_ARGB8888
                                                                                     : LV_COLOR_FORMAT_RGB888,
                             bitmap.stride, const_cast<uint8_t*>(bitmap.data), bitmap.size) != LV_RESULT_OK) {
            return MICROPIXEL_STATUS_INVALID_ARGUMENT;
        }
        lv_draw_buf_flush_cache(&draw_buffer, nullptr);
    }
    return ShowLaunchScreen(&bitmap, host_ui::kMaxHallApps);
}

int32_t SquareSystemUiState::ShowLaunchPlaceholder(uint32_t app_index) {
    if (display == nullptr || root == nullptr || app_index >= host_ui::kMaxHallApps) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }
    return ShowLaunchScreen(nullptr, app_index);
}

int32_t SquareSystemUiState::ShowLaunchScreen(const device::BitmapView* bitmap, uint32_t app_index) {
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return MICROPIXEL_STATUS_INTERNAL;
    }
    if (before_launch_presentation_locked_ != nullptr) {
        before_launch_presentation_locked_(before_launch_presentation_context_);
    }
    DropLaunchBitmapLocked();
    ResetHallLocked();
    lv_obj_clean(root);
    const uint32_t background =
        bitmap != nullptr && profile.derive_launch_background && bitmap->pixel_format == MICROPIXEL_PIXEL_FORMAT_BGR888
            ? LaunchBackgroundRgb888(*bitmap)
            : theme::kLoadingBackground;
    lv_obj_set_style_bg_color(root, lv_color_hex(background), 0);
    if (bitmap != nullptr) {
        launch_image_descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
        launch_image_descriptor.header.cf = bitmap->pixel_format == MICROPIXEL_PIXEL_FORMAT_BGRA8888
                                                ? LV_COLOR_FORMAT_ARGB8888
                                                : LV_COLOR_FORMAT_RGB888;
        launch_image_descriptor.header.w = bitmap->width;
        launch_image_descriptor.header.h = bitmap->height;
        launch_image_descriptor.header.stride = bitmap->stride;
        launch_image_descriptor.data_size = bitmap->size;
        launch_image_descriptor.data = bitmap->data;
    }
    const HallCardPresentation app =
        app_index < host_ui::kMaxHallApps
            ? HallCardPresentation{.app_id = hall_app_presentations[app_index].app_id.data(),
                                   .display_name = hall_app_presentations[app_index].display_name.data()}
            : HallCardPresentation{};
    DrawLaunchScreen(root,
                     {.width = profile.square.width,
                      .height = profile.square.height,
                      .label_bottom_offset = profile.launch_label_bottom_offset,
                      .scale_oversized_bitmap = profile.scale_oversized_launch_bitmap},
                     bitmap != nullptr ? &launch_image_descriptor : nullptr, profile.hall_card, app, app_index);
    launch_screen_visible_ = true;
    platform::lvgl::RequestDisplayRefresh(display);
    esp_lv_adapter_unlock();
    return MICROPIXEL_STATUS_OK;
}

bool SquareSystemUiState::DismissLaunchBitmap() {
    if (display == nullptr || esp_lv_adapter_lock(-1) != ESP_OK) {
        return false;
    }
    if (!launch_screen_visible_) {
        esp_lv_adapter_unlock();
        return false;
    }
    DeleteRootLocked();
    platform::lvgl::RequestDisplayRefresh(display);
    esp_lv_adapter_unlock();
    return true;
}

void SquareSystemUiState::PrepareGuestFrameLocked(lv_obj_t* guest_frame, bool created_guest_frame,
                                                  bool& needs_present) {
    if (hall_action_context != nullptr) {
        // Hall already owns the screen. A frame from a suspended Guest must
        // not tear down the Hall root or move the Guest tree in front of it.
        return;
    }
    const bool releasing_root = root != nullptr;
    if (releasing_root) {
        if (before_root_release_locked_ != nullptr) {
            before_root_release_locked_(before_root_release_context_);
        }
        DeleteRootLocked();
        needs_present = true;
    }
    RefreshPerformanceOverlayLocked(false);
    const bool performance_visible = status_layer_ui.PerformanceOverlayVisibleLocked();
    const bool gesture_hint_visible = guest_gesture_hint_ui.VisibleLocked();
    if (performance_visible || gesture_hint_visible) {
        if (created_guest_frame) {
            if (performance_visible) {
                status_layer_ui.RaisePerformanceOverlayLocked();
            }
            if (gesture_hint_visible) {
                guest_gesture_hint_ui.RaiseLocked();
            }
        }
    } else if (guest_frame != nullptr) {
        lv_obj_move_foreground(guest_frame);
    }
}

void SquareSystemUiState::SetHostPointerEnabledLocked(bool enabled) { host_pointer.SetEnabledLocked(enabled); }

bool SquareSystemUiState::HostPointerBusy() { return host_pointer.Busy(); }

void SquareSystemUiState::BindHostPointerTouchSink() { input_router.BindTouchSink(HostPointerTouchSink, this); }

void SquareSystemUiState::UnbindHostPointerTouchSink() { input_router.UnbindTouchSink(this); }

bool SquareSystemUiState::HostPointerTouchSink(void* context, const device::TouchSample& sample) {
    auto* state = static_cast<SquareSystemUiState*>(context);
    return state == nullptr ? false : state->host_pointer.Inject(sample);
}

theme::Mode SquareSystemUiState::ThemeMode(host_ui::SystemThemeMode mode) {
    switch (mode) {
        case host_ui::SystemThemeMode::kPureBlack:
            return theme::Mode::kPureBlack;
        case host_ui::SystemThemeMode::kDeepBlue:
            return theme::Mode::kDeepBlue;
        case host_ui::SystemThemeMode::kSoftIvory:
            return theme::Mode::kSoftIvory;
    }
    return theme::Mode::kPureBlack;
}

void SquareSystemUiState::ResetHallLocked() {
    if (reset_hall_locked_ != nullptr) {
        reset_hall_locked_(reset_hall_context_);
    } else {
        hall_scene_ui.ResetLocked();
    }
}

void SquareSystemUiState::BindPageInput(host_ui::SystemUiActionSink action_sink, void* action_context) {
    BindHostPointerTouchSink();
    input_router.BindSystemActionSink(action_sink, action_context);
}

void SquareSystemUiState::UnbindPageInput(void* action_context) {
    UnbindHostPointerTouchSink();
    input_router.ClearSystemActionSink(action_context);
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        action_sheets.CancelLocked();
        SetHostPointerEnabledLocked(false);
        esp_lv_adapter_unlock();
    }
}

std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowSystemMenu(const host_ui::SystemMenuModel& model,
                                                                                host_ui::SystemUiActionSink action_sink,
                                                                                void* action_context) {
    if (display == nullptr) {
        return std::unexpected(host_ui::SystemUiError::kUnavailable);
    }
    UnbindHostPointerTouchSink();
    input_router.ClearSystemActionSink(hall_action_context);
    hall_action_sink = nullptr;
    hall_action_context = nullptr;
    hall_app_count = 0U;
    hall_launch_enabled = false;
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    SetHostPointerEnabledLocked(false);
    lv_obj_t* page_root = PrepareSystemPageRootLocked();
    auto result =
        page_root == nullptr
            ? std::expected<void, host_ui::SystemUiError>(std::unexpected(host_ui::SystemUiError::kRenderFailed))
            : system_menu_ui.ShowLocked(page_root, display, profile.system_menu, model, action_sink, action_context);
    if (result.has_value() && status_layer_ui.PerformanceOverlayVisibleLocked()) {
        status_layer_ui.RaisePerformanceOverlayLocked();
    }
    SetHostPointerEnabledLocked(result.has_value());
    esp_lv_adapter_unlock();
    if (!result.has_value()) {
        system_menu_ui.Deactivate();
        return result;
    }
    BindPageInput(action_sink, action_context);
    return {};
}

void SquareSystemUiState::UpdateSystemMenu(const host_ui::SystemMenuModel& model) { system_menu_ui.Update(model); }

void SquareSystemUiState::LeaveSystemMenu() {
    if (!system_menu_ui.Active()) {
        return;
    }
    UnbindPageInput(system_menu_ui.ActionContext());
    system_menu_ui.Deactivate();
}

std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowSystemInformation(
    const host_ui::SystemInformationModel& model, host_ui::SystemUiActionSink action_sink, void* action_context) {
    if (display == nullptr) {
        return std::unexpected(host_ui::SystemUiError::kUnavailable);
    }
    UnbindHostPointerTouchSink();
    input_router.ClearSystemActionSink(system_menu_ui.ActionContext());
    system_menu_ui.Deactivate();
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    SetHostPointerEnabledLocked(false);
    lv_obj_t* page_root = PrepareSystemPageRootLocked();
    auto result =
        page_root == nullptr
            ? std::expected<void, host_ui::SystemUiError>(std::unexpected(host_ui::SystemUiError::kRenderFailed))
            : system_detail_ui.ShowSystemInformationLocked(page_root, model, action_sink, action_context);
    SetHostPointerEnabledLocked(result.has_value());
    esp_lv_adapter_unlock();
    if (!result.has_value()) {
        system_detail_ui.LeaveSystemInformation();
        return result;
    }
    BindPageInput(action_sink, action_context);
    return {};
}

void SquareSystemUiState::UpdateSystemInformation(const host_ui::SystemInformationModel& model) {
    if (!system_detail_ui.SystemInformationVisible() || esp_lv_adapter_lock(-1) != ESP_OK) {
        return;
    }
    system_detail_ui.UpdateSystemInformationLocked(model);
    esp_lv_adapter_unlock();
}

void SquareSystemUiState::LeaveSystemInformation() {
    if (!system_detail_ui.SystemInformationVisible()) {
        return;
    }
    UnbindPageInput(system_detail_ui.SystemInformationActionContext());
    system_detail_ui.LeaveSystemInformation();
}

std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowPowerManagement(
    const host_ui::PowerManagementModel& model, host_ui::SystemUiActionSink action_sink, void* action_context) {
    if (display == nullptr) {
        return std::unexpected(host_ui::SystemUiError::kUnavailable);
    }
    UnbindHostPointerTouchSink();
    input_router.ClearSystemActionSink(system_menu_ui.ActionContext());
    system_menu_ui.Deactivate();
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    SetHostPointerEnabledLocked(false);
    lv_obj_t* page_root = PrepareSystemPageRootLocked();
    auto result =
        page_root == nullptr
            ? std::expected<void, host_ui::SystemUiError>(std::unexpected(host_ui::SystemUiError::kRenderFailed))
            : system_detail_ui.ShowPowerManagementLocked(page_root, model, action_sink, action_context);
    SetHostPointerEnabledLocked(result.has_value());
    esp_lv_adapter_unlock();
    if (!result.has_value()) {
        system_detail_ui.LeavePowerManagement();
        return result;
    }
    BindPageInput(action_sink, action_context);
    return {};
}

void SquareSystemUiState::UpdatePowerManagement(const host_ui::PowerManagementModel& model) {
    if (!system_detail_ui.PowerManagementVisible() || esp_lv_adapter_lock(-1) != ESP_OK) {
        return;
    }
    system_detail_ui.UpdatePowerManagementLocked(model);
    esp_lv_adapter_unlock();
}

void SquareSystemUiState::LeavePowerManagement() {
    if (!system_detail_ui.PowerManagementVisible()) {
        return;
    }
    UnbindPageInput(system_detail_ui.PowerManagementActionContext());
    system_detail_ui.LeavePowerManagement();
}

std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowAppearance(const host_ui::AppearanceModel& model,
                                                                                host_ui::SystemUiActionSink action_sink,
                                                                                void* action_context) {
    if (display == nullptr) {
        return std::unexpected(host_ui::SystemUiError::kUnavailable);
    }
    UnbindHostPointerTouchSink();
    input_router.ClearSystemActionSink(system_menu_ui.ActionContext());
    system_menu_ui.Deactivate();
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    SetHostPointerEnabledLocked(false);
    lv_obj_t* page_root = PrepareSystemPageRootLocked();
    auto result =
        page_root == nullptr
            ? std::expected<void, host_ui::SystemUiError>(std::unexpected(host_ui::SystemUiError::kRenderFailed))
            : system_detail_ui.ShowAppearanceLocked(page_root, model, action_sink, action_context);
    SetHostPointerEnabledLocked(result.has_value());
    esp_lv_adapter_unlock();
    if (!result.has_value()) {
        system_detail_ui.LeaveAppearance();
        return result;
    }
    BindPageInput(action_sink, action_context);
    return {};
}

void SquareSystemUiState::UpdateAppearance(const host_ui::AppearanceModel& model) {
    if (!system_detail_ui.AppearanceVisible() || esp_lv_adapter_lock(-1) != ESP_OK) {
        return;
    }
    system_detail_ui.UpdateAppearanceLocked(model);
    esp_lv_adapter_unlock();
}

void SquareSystemUiState::LeaveAppearance() {
    if (!system_detail_ui.AppearanceVisible()) {
        return;
    }
    UnbindPageInput(system_detail_ui.AppearanceActionContext());
    system_detail_ui.LeaveAppearance();
}

std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowRemoteControl(
    const host_ui::RemoteControlModel& model, host_ui::SystemUiActionSink action_sink, void* action_context) {
    if (display == nullptr) {
        return std::unexpected(host_ui::SystemUiError::kUnavailable);
    }
    UnbindHostPointerTouchSink();
    input_router.ClearSystemActionSink(system_menu_ui.ActionContext());
    system_menu_ui.Deactivate();
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    SetHostPointerEnabledLocked(false);
    lv_obj_t* page_root = PrepareSystemPageRootLocked();
    auto result =
        page_root == nullptr
            ? std::expected<void, host_ui::SystemUiError>(std::unexpected(host_ui::SystemUiError::kRenderFailed))
            : system_detail_ui.ShowRemoteControlLocked(page_root, model, action_sink, action_context);
    SetHostPointerEnabledLocked(result.has_value());
    esp_lv_adapter_unlock();
    if (!result.has_value()) {
        system_detail_ui.LeaveRemoteControl();
        return result;
    }
    BindPageInput(action_sink, action_context);
    return {};
}

void SquareSystemUiState::UpdateRemoteControl(const host_ui::RemoteControlModel& model) {
    if (!system_detail_ui.RemoteControlVisible() || esp_lv_adapter_lock(-1) != ESP_OK) {
        return;
    }
    system_detail_ui.UpdateRemoteControlLocked(model);
    esp_lv_adapter_unlock();
}

void SquareSystemUiState::LeaveRemoteControl() {
    if (!system_detail_ui.RemoteControlVisible()) {
        return;
    }
    UnbindPageInput(system_detail_ui.RemoteControlActionContext());
    system_detail_ui.LeaveRemoteControl();
}

std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowAppManagement(
    const host_ui::AppManagementModel& model, host_ui::SystemUiActionSink action_sink, void* action_context) {
    if (display == nullptr) {
        return std::unexpected(host_ui::SystemUiError::kUnavailable);
    }
    UnbindHostPointerTouchSink();
    input_router.ClearSystemActionSink(system_menu_ui.ActionContext());
    system_menu_ui.Deactivate();
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    SetHostPointerEnabledLocked(false);
    hall_retained_for_status = false;
    lv_obj_t* page_root = (model.action_app_index < model.app_count || system_detail_ui.AppManagementVisible())
                              ? root
                              : PrepareSystemPageRootLocked();
    auto result =
        page_root == nullptr
            ? std::expected<void, host_ui::SystemUiError>(std::unexpected(host_ui::SystemUiError::kRenderFailed))
            : system_detail_ui.ShowAppManagementLocked(page_root, model, action_sink, action_context);
    const bool uninstalling = model.uninstall_state == host_ui::AppUninstallState::kPending;
    SetHostPointerEnabledLocked(result.has_value() && !uninstalling);
    if (result.has_value() && uninstalling) {
        // Storage mutation starts only after the busy frame has been submitted.
        lv_refr_now(display);
        ESP_LOGI("system_details", "uninstall pending frame presented");
    }
    esp_lv_adapter_unlock();
    if (!result.has_value()) {
        system_detail_ui.LeaveAppManagement();
        return result;
    }
    BindPageInput(action_sink, action_context);
    return {};
}

void SquareSystemUiState::LeaveAppManagement() {
    if (!system_detail_ui.AppManagementVisible()) {
        return;
    }
    UnbindPageInput(system_detail_ui.AppManagementActionContext());
    system_detail_ui.LeaveAppManagement();
}

std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowWifiSettings(
    const host_ui::WifiSettingsModel& model, host_ui::SystemUiActionSink action_sink, void* action_context) {
    if (display == nullptr) {
        return std::unexpected(host_ui::SystemUiError::kUnavailable);
    }
    UnbindHostPointerTouchSink();
    input_router.ClearSystemActionSink(system_menu_ui.ActionContext());
    system_menu_ui.Deactivate();
    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return std::unexpected(host_ui::SystemUiError::kRenderFailed);
    }
    SetHostPointerEnabledLocked(false);
    lv_obj_t* page_root = PrepareSystemPageRootLocked();
    auto result =
        page_root == nullptr
            ? std::expected<void, host_ui::SystemUiError>(std::unexpected(host_ui::SystemUiError::kRenderFailed))
            : wifi_settings_ui.ShowLocked(
                  page_root, display, profile.system_page, model, action_sink, action_context,
                  [](void* context) { static_cast<StatusLayerUi*>(context)->RaisePerformanceOverlayLocked(); },
                  &status_layer_ui);
    SetHostPointerEnabledLocked(result.has_value());
    esp_lv_adapter_unlock();
    if (!result.has_value()) {
        wifi_settings_ui.Leave();
        return result;
    }
    BindPageInput(action_sink, action_context);
    return {};
}

void SquareSystemUiState::UpdateWifiSettings(const host_ui::WifiSettingsModel& model) {
    wifi_settings_ui.Update(model, HostPointerBusy());
}

void SquareSystemUiState::LeaveWifiSettings() {
    if (!wifi_settings_ui.Visible()) {
        return;
    }
    UnbindPageInput(wifi_settings_ui.ActionContext());
    wifi_settings_ui.Leave();
    if (display != nullptr && esp_lv_adapter_lock(-1) == ESP_OK) {
        // A resumed Guest can keep its retained frame without submitting a new
        // scene. Remove the settings page now instead of waiting for that frame.
        if (before_root_release_locked_ != nullptr) {
            before_root_release_locked_(before_root_release_context_);
        }
        DeleteRootLocked();
        platform::lvgl::RequestDisplayRefresh(display);
        esp_lv_adapter_unlock();
    }
}

void SquareSystemUiState::WatchGuestActions(host_ui::SystemUiActionSink action_sink, void* action_context) {
    input_router.BindSystemActionSink(action_sink, action_context);
    if (display != nullptr && esp_lv_adapter_lock(-1) == ESP_OK) {
        guest_actions_watched_ = true;
        guest_gesture_hint_ui.ShowLocked(display);
        RefreshPerformanceOverlayLocked(false);
        esp_lv_adapter_unlock();
    }
}

void SquareSystemUiState::StopWatchingGuestActions(void* action_context) {
    input_router.ClearSystemActionSink(action_context);
    if (display != nullptr && esp_lv_adapter_lock(-1) == ESP_OK) {
        guest_actions_watched_ = false;
        guest_gesture_hint_ui.HideLocked();
        RefreshPerformanceOverlayLocked(false);
        esp_lv_adapter_unlock();
    }
}

std::expected<void, host_ui::SystemUiError> SquareSystemUiState::ShowStatusLayer(
    const host_ui::StatusLayerModel& model, uint64_t trigger_timestamp_us, host_ui::SystemUiActionSink action_sink,
    void* action_context) {
    hall_retained_for_status = false;
    if (display != nullptr && esp_lv_adapter_lock(-1) == ESP_OK) {
        const auto& objects = hall_scene_ui.objects();
        hall_retained_for_status = root != nullptr && lv_obj_is_valid(root) && objects.carousel_content != nullptr &&
                                   lv_obj_is_valid(objects.carousel_content) && hall_action_context != nullptr;
        esp_lv_adapter_unlock();
    }
    auto result = PresentStatusLayer(display, status_layer_ui, transition_, model, trigger_timestamp_us, action_sink,
                                     action_context, profile.allow_software_status_animation);
    if (!result.has_value()) {
        hall_retained_for_status = false;
        return std::unexpected(result.error());
    }
    if (esp_lv_adapter_lock(-1) == ESP_OK) {
        SetHostPointerEnabledLocked(true);
        esp_lv_adapter_unlock();
    }
    BindPageInput(action_sink, action_context);
    return {};
}

void SquareSystemUiState::UpdateStatusLayer(const host_ui::StatusLayerModel& model) {
    if (display == nullptr || esp_lv_adapter_lock(-1) != ESP_OK) {
        return;
    }
    status_layer_ui.UpdateLocked(model);
    esp_lv_adapter_unlock();
}

void SquareSystemUiState::LeaveStatusLayer(uint64_t trigger_timestamp_us) {
    void* action_context = status_layer_ui.ActionContext();
    UnbindPageInput(action_context);
    (void)DismissStatusLayer(display, status_layer_ui, transition_, trigger_timestamp_us,
                             profile.allow_software_status_animation);
}

void SquareSystemUiState::UpdatePerformanceOverlay(bool enabled, const CpuUsageSample& cpu) {
    if (display == nullptr || esp_lv_adapter_lock(-1) != ESP_OK) {
        return;
    }
    performance_overlay_requested_ = enabled;
    performance_cpu_ = cpu;
    RefreshPerformanceOverlayLocked(true);
    esp_lv_adapter_unlock();
}

void SquareSystemUiState::RefreshPerformanceOverlayLocked(bool refresh_sample) {
    const bool guest_app_visible = guest_actions_watched_ && guest_graphics_.FrameLocked() != nullptr &&
                                   root == nullptr && status_layer_ui.ActionContext() == nullptr;
    // An LVGL overlay above a Direct Surface would force every Guest frame
    // through the full-frame composited path (~2x slower on 720x720), and on
    // panels whose App Surface can be scanned out directly it would keep every
    // Scene App on the LVGL path. While the Guest owns the panel the HUD is
    // rendered off-screen and blended by the presenter into each scanned-out
    // frame instead.
    const bool direct_surface = guest_app_visible && guest_graphics_.PresenterOverlayWanted();
    const bool should_show = performance_overlay_requested_ && guest_app_visible && !direct_surface;
    if (performance_overlay_requested_ && direct_surface) {
        if (refresh_sample) {
            PublishDirectSurfacePerformanceSample();
        }
    } else {
        if (performance_direct_overlay_published_) {
            guest_graphics_.ClearDirectSurfaceOverlay(platform::lvgl::ScanoutOverlayLayer::kPerformanceHud);
            performance_direct_overlay_published_ = false;
        }
        if (!direct_surface) {
            performance_direct_sample_us_ = 0;
        }
    }
    const bool visible = status_layer_ui.PerformanceOverlayVisibleLocked();
    if ((should_show && (refresh_sample || !visible)) || (!should_show && visible)) {
        status_layer_ui.UpdatePerformanceOverlayLocked(should_show, performance_cpu_,
                                                       guest_graphics_.GuestPresentedFrameSequence());
    }
}

void SquareSystemUiState::PublishDirectSurfacePerformanceSample() {
    const int64_t now_us = esp_timer_get_time();
    // Frames shown by the presenter plus frames LVGL flushed while it held the
    // panel; the two paths never present the same frame.
    const uint32_t frames =
        guest_graphics_.DirectSurfaceFramesPresented() + guest_graphics_.GuestPresentedFrameSequence();
    uint32_t fps = 0U;
    // Counters restart with every Guest; a smaller value is a new App, not a wrap.
    if (performance_direct_sample_us_ != 0 && now_us > performance_direct_sample_us_ &&
        frames >= performance_direct_frames_) {
        const uint64_t elapsed_us = static_cast<uint64_t>(now_us - performance_direct_sample_us_);
        fps = static_cast<uint32_t>(
            (static_cast<uint64_t>(frames - performance_direct_frames_) * 1000000U + elapsed_us / 2U) / elapsed_us);
#if CONFIG_MICROPIXEL_APP_SURFACE_TELEMETRY_LOG
        // Mirrors the on-panel HUD for USB log readers (`micropixel logs`);
        // one short line per second, off with the rest of the telemetry.
        if (performance_cpu_.core_count >= 2U) {
            ESP_LOGI(kPerfTag, "CPU %u%% [0:%u 1:%u] direct-surface FPS %" PRIu32,
                     static_cast<unsigned>(performance_cpu_.total_percent),
                     static_cast<unsigned>(performance_cpu_.per_core_percent[0]),
                     static_cast<unsigned>(performance_cpu_.per_core_percent[1]), fps);
        } else {
            ESP_LOGI(kPerfTag, "CPU %u%% direct-surface FPS %" PRIu32,
                     static_cast<unsigned>(performance_cpu_.total_percent), fps);
        }
#endif
    }
    performance_direct_frames_ = frames;
    performance_direct_sample_us_ = now_us;

    StatusLayerUi::PerformanceOverlaySnapshot snapshot{};
    if (!status_layer_ui.RenderPerformanceOverlaySnapshotLocked(performance_cpu_, fps, snapshot)) {
        return;
    }
    const platform::lvgl::ScanoutOverlayImage image{
        .pixels = snapshot.pixels,
        .width = snapshot.width,
        .height = snapshot.height,
        .stride = snapshot.stride,
        .x = snapshot.x,
        .y = snapshot.y,
    };
    if (guest_graphics_.SetDirectSurfaceOverlay(platform::lvgl::ScanoutOverlayLayer::kPerformanceHud, image)) {
        performance_direct_overlay_published_ = true;
    }
}

void SquareSystemUiState::ApplyTheme(host_ui::SystemThemeMode mode) {
    hall_cover_cache.Pause();
    if (display == nullptr || esp_lv_adapter_lock(-1) != ESP_OK) {
        return;
    }
    hall_cover_cache.Resume();
    if (theme::SetModeLocked(ThemeMode(mode))) {
        hall_cover_cache.SetBackgroundColorLocked(theme::kHallBackground);
        if (theme_changed_locked_ != nullptr) {
            theme_changed_locked_(theme_changed_context_);
        }
        platform::lvgl::RequestDisplayRefresh(display);
    }
    esp_lv_adapter_unlock();
}

}  // namespace micropixel::host_ui::lvgl::square_common
