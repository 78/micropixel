// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#include "platform/platform.hpp"

#include <algorithm>

#include "esp_check.h"
#include "esp_log.h"
#include "host/ui/lvgl/square_common/square_system_ui.hpp"
#include "platform/adapters/graphics_adapter.hpp"
#include "platform/boards/esp32-s3-common/landscape_320_state.hpp"
#include "platform/boards/esp32-s3-common/lvgl_display.hpp"
#include "platform/boards/esp32-s3-common/presentation.hpp"
#include "platform/boards/wio_tracker_l2/battery_peripheral.hpp"
#include "platform/boards/wio_tracker_l2/board_config.hpp"
#include "platform/boards/wio_tracker_l2/board_hardware.hpp"
#include "platform/boards/wio_tracker_l2/display_hardware.hpp"
#include "platform/boards/wio_tracker_l2/i2s_audio_sink.hpp"
#include "platform/input/gpio_key_input.hpp"
#include "platform/lvgl/guest_graphics_operations.hpp"
#include "platform/memory/ext_ram_bss.hpp"
#include "platform/memory/internal_ram.hpp"
#include "platform/wifi/native_wifi_radio.hpp"
#include "platform/wifi/wifi_manager.hpp"
#include "work/task_policy.hpp"

// Wio Tracker L2 board port, first bring-up milestone (power tree, display,
// touch, Wi-Fi). Audio (ES8311 + ES7243E), battery (ADS1115), SD storage and
// Grove sensors are deliberately absent until their milestones; the Board
// publishes only what actually initialized.
namespace micropixel::platform {
namespace {

namespace common = esp32_s3_common;
namespace board_detail = wio_tracker_l2;
constexpr char kTag[] = "wio_tracker_l2";

class WioTrackerL2Board final : public Board {
   public:
    WioTrackerL2Board()
        : state_(TaskState(input_state_)),
          graphics_context_{.engine = &state_.guest_graphics, .hooks = state_.ui.GraphicsHooks()},
          graphics_(lvgl::MakeGuestGraphicsOperations(graphics_context_)),
          presentation_(
              state_, kTag,
              [](void* context, int percent) {
                  const auto safe_percent = static_cast<uint8_t>(std::clamp(percent, 0, 100));
                  return static_cast<board_detail::BoardHardware*>(context)->SetBrightness(safe_percent);
              },
              &hardware_),
          system_ui_(state_.ui, presentation_) {
        state_.guest_graphics.SetPresentationHooks(state_.ui.GuestFrameHooks());
    }

    [[nodiscard]] esp_err_t Initialize(BoardContext& context) override {
        ESP_RETURN_ON_FALSE(memory::IsInternalObject(*this), ESP_ERR_INVALID_STATE, kTag,
                            "Board control objects must reside in internal RAM");
        presentation_.BindAudioEngine(context.AudioEngine());
        ESP_LOGI(kTag, "initializing Seeed Studio Wio Tracker L2 (NV3031B 240x320 + GT911, rotated landscape)");
        ESP_RETURN_ON_ERROR(board_detail::InitializeDisplayHardware(hardware_, state_), kTag,
                            "initialize NV3031B display failed");
        // Panel-level landscape rotation happened in the display bring-up
        // (MADCTL swap), so the shared 320x240 ROTATE_0 registration applies.
        ESP_RETURN_ON_ERROR(common::RegisterLvglDisplay(state_, false), kTag, "register LVGL display failed");
        const esp_err_t shadow_status = state_.display_shadow.Initialize(state_.display);
        if (shadow_status != ESP_OK) {
            ESP_LOGW(kTag, "display shadow unavailable, screenshots off: %s", esp_err_to_name(shadow_status));
        }
        ESP_RETURN_ON_ERROR(state_.i2c_executor.Initialize(), kTag, "start shared I2C executor failed");
        const esp_err_t touch_status = board_detail::InitializeTouch(hardware_, state_);
        if (touch_status == ESP_OK) {
            const esp_err_t bind_status = state_.touch_input.Initialize(state_.touch, state_.i2c_executor);
            if (bind_status != ESP_OK) {
                ESP_LOGW(kTag, "bind GT911 touch input failed: %s", esp_err_to_name(bind_status));
            }
        } else {
            ESP_LOGW(kTag, "GT911 unavailable for this boot: %s", esp_err_to_name(touch_status));
        }
        ESP_RETURN_ON_ERROR(state_.guest_graphics.Initialize(state_.display, nullptr), kTag,
                            "initialize RGB565 Guest graphics failed");

        if (esp_lv_adapter_lock(-1) != ESP_OK) {
            return ESP_FAIL;
        }
        const esp_err_t ui_status = state_.ui.InitializeLocked(state_.display);
        esp_lv_adapter_unlock();
        ESP_RETURN_ON_ERROR(ui_status, kTag, "initialize 320x240 Host UI failed");
        ESP_RETURN_ON_ERROR(esp_lv_adapter_start(), kTag, "start LVGL adapter failed");
        if (touch_status == ESP_OK) {
            const esp_err_t touch_start = state_.touch_input.Start(state_.display);
            if (touch_start != ESP_OK) {
                ESP_LOGW(kTag, "polled touch input did not start: %s", esp_err_to_name(touch_start));
            }
        }
        ESP_RETURN_ON_ERROR(boot_button_.Initialize(state_.ui.Input()), kTag, "initialize BOOT key failed");
        ESP_RETURN_ON_ERROR(
            state_.development_display.Start(state_.touch_input, state_.local_control, common::kWidth, common::kHeight,
                                             transports::DevelopmentCaptureHook::For(presentation_)),
            kTag, "start USB development control failed");
        ESP_RETURN_ON_ERROR(hardware_.SetBrightness(80), kTag, "set startup brightness failed");

        // Audio is optional the way the other boards treat it: with no
        // published sink every tone and PCM stream is dropped, so a probe
        // failure must not take the board down.
        const esp_err_t audio_status = audio_output_.Configure(hardware_.I2cBus(), state_.i2c_executor);
        if (audio_status != ESP_OK) {
            ESP_LOGW(kTag, "audio unavailable for this boot: %s", esp_err_to_name(audio_status));
        }
        // The battery monitor publishes the pack level to the status bar.
        const esp_err_t battery_status = battery_.Initialize(hardware_, state_.i2c_executor);
        if (battery_status != ESP_OK) {
            ESP_LOGW(kTag, "battery monitor unavailable for this boot: %s", esp_err_to_name(battery_status));
        }

        // Static like the Watcher board: the registration is too large for a
        // 1536-byte stack frame under -Werror=frame-larger-than.
        static MICROPIXEL_EXT_RAM_BSS BoardRegistration registration{{
            .board = "Seeed Studio Wio Tracker L2",
            .host_chip = "ESP32-S3",
            .firmware_target = "wio-tracker-l2",
            .wifi_coprocessor = "Native ESP32-S3",
            .touch_controller = state_.touch_name,
            .display =
                {
                    .driver = state_.panel_name,
                    .interface = "QSPI 40 MHz (portrait panel, MADCTL-rotated landscape)",
                    .pixel_format = "RGB565",
                    .width_pixels = static_cast<uint32_t>(common::kWidth),
                    .height_pixels = static_cast<uint32_t>(common::kHeight),
                },
            .graphics_acceleration = "CPU only; QSPI panel with internal GRAM",
        }};
        registration.SetInput(state_.ui.Input());
        registration.SetGraphics(graphics_);
        if (audio_status == ESP_OK) {
            registration.SetAudioOutput(audio_output_, audio_output_.SampleRate());
        }
        registration.SetWifi(wifi_);
        registration.SetLocalControl(state_.local_control);
        registration.SetSystemUi(system_ui_);
        if (battery_status == ESP_OK) {
            registration.SetBattery(battery_);
        }
        ESP_LOGI(kTag, "ready: NV3031B + GT911 (landscape 320x240), native Wi-Fi, audio=%s, battery=%s",
                 audio_status == ESP_OK ? "ES8311" : "off", battery_status == ESP_OK ? "ADS1115" : "off");
        return context.Publish(registration) ? ESP_OK : ESP_ERR_INVALID_STATE;
    }

    void BindBackgroundExecutor(work::BackgroundExecutor& executor) override {
        state_.ui.BindBackgroundExecutor(executor);
        state_.guest_graphics.BindBackgroundExecutor(executor);
        wifi_.BindBackgroundExecutor(executor);
    }

   private:
    static common::Landscape320State& TaskState(common::Landscape320InputState& input) {
        static MICROPIXEL_EXT_RAM_BSS common::Landscape320State state(input);
        return state;
    }

    common::Landscape320InputState input_state_{};
    common::Landscape320State& state_;
    lvgl::GuestGraphicsOperationsContext graphics_context_{};
    adapters::GraphicsAdapter graphics_;
    board_detail::BoardHardware hardware_{};
    board_detail::I2sAudioSink audio_output_{hardware_};
    board_detail::BatteryPeripheral battery_{};
    common::Landscape320Presentation presentation_;
    host_ui::lvgl::square_common::SquareSystemUi system_ui_;
    input::GpioKeyInput boot_button_{{.pin = board_detail::board::kBootButton,
                                      .code = device::KeyCode::kConfirm,
                                      .log_tag = "wio_button",
                                      .task_name = "wio_button",
                                      .task_core = task_policy::kSystemCore}};
    wifi::NativeWifiRadio wifi_radio_{};
    wifi::WifiManager wifi_{wifi_radio_};
};

}  // namespace

Board& ConfiguredBoard() {
    static WioTrackerL2Board board;
    return board;
}

}  // namespace micropixel::platform
