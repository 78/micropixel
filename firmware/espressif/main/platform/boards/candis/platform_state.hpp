// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "host/ui/lvgl/square_common/profiles/square_480.hpp"
#include "lvgl.h"
#include "platform/boards/candis/board_config.hpp"
#include "platform/boards/candis/display/display_pipeline.hpp"
#include "platform/boards/candis/display/panel_transport.hpp"
#include "platform/boards/candis/sd_card.hpp"
#include "platform/boards/candis/touch_input.hpp"
#include "platform/lvgl/display/screen_capture.hpp"
#include "platform/lvgl/fonts/font_registry.hpp"
#include "platform/lvgl/guest_graphics_engine.hpp"
#include "platform/transports/development_display_control.hpp"
#include "platform/transports/tinyusb_cdc_local_control.hpp"
#include "platform/wifi/native_wifi_radio.hpp"
#include "platform/wifi/wifi_manager.hpp"
#include "soc/soc_caps.h"
#include "work/task_policy.hpp"

namespace micropixel::platform::candis::detail {

namespace ui_profile = host_ui::lvgl::square_common::profiles::square_480;

inline constexpr char kTag[] = "candis_board";
inline constexpr int32_t kWidth = board::kDisplayWidth;
inline constexpr int32_t kHeight = board::kDisplayHeight;
static_assert(kWidth == ui_profile::Layout::kWidth);
static_assert(kHeight == ui_profile::Layout::kHeight);
// Full-frame RGB565 stages shared by the Guest presenter (byte-order and scale
// stages), the system UI window compaction and screen capture.
inline constexpr uint32_t kScanoutStageSlots = 4U;
inline constexpr int kLvglTaskCore = task_policy::kSystemCore;
static_assert(SOC_PPA_SUPPORTED);

struct CandisBoardState final {
    explicit CandisBoardState(CandisTouchInput& input) : touch_input(input) {}

    // Large task-only state lives in PSRAM. The Board keeps the input, the panel
    // transport and the I2C executor in internal memory.
    CandisTouchInput& touch_input;
    lvgl::FontRegistry fonts{};
    // The panel and LVGL are RGB565, so the App Surface is too; Guest textures keep
    // their own formats and the compositor converts on the way in.
    lvgl::GuestGraphicsEngine guest_graphics{kWidth, kHeight, fonts, graphics::SurfacePixelFormat::kRgb565};
    host_ui::lvgl::square_common::StaticStatusLayerTransition transition{};
    host_ui::lvgl::square_common::SquareSystemUiState ui{touch_input, guest_graphics, transition,
                                                         ui_profile::kSystemUiProfile};
    transports::TinyUsbCdcLocalControl local_control{
        TINYUSB_CDC_ACM_0, transports::TinyUsbCdcLocalControl::InterfaceLifetime::kBoardManaged};
    transports::DevelopmentDisplayControl development_display{};
    // Holds the card structure the SDMMC host fills in, which is larger than a pointer.
    SdCard card{};
};

}  // namespace micropixel::platform::candis::detail
