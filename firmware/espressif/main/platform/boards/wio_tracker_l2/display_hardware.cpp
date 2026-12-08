// SPDX-FileCopyrightText: 2026 wamr-host contributors
// SPDX-License-Identifier: Apache-2.0

#include "platform/boards/wio_tracker_l2/display_hardware.hpp"

#include <cstddef>

#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_nv3031b.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_log.h"
#include "platform/boards/esp32-s3-common/landscape_320_state.hpp"
#include "platform/boards/wio_tracker_l2/board_config.hpp"
#include "platform/boards/wio_tracker_l2/board_hardware.hpp"

// The NV3031B is a 240x320 portrait panel with its own GRAM behind a QSPI
// link. The Host UI runs landscape 320x240; the rotation happens in
// esp_lv_adapter (ROTATE_90) rather than in the panel, because this copy of
// the NV3031B driver does not implement the swap_xy panel op that panel-side
// rotation would need. The GT911 reports in the panel's portrait frame and
// is transposed by its own driver flags.
namespace micropixel::platform::wio_tracker_l2 {
namespace {

constexpr char kTag[] = "wio_tracker_l2_display";
constexpr spi_host_device_t kLcdSpiHost = SPI3_HOST;

// One flush is a partial band across the physical panel width.
constexpr size_t kLcdTransferBytes =
    static_cast<size_t>(board::kDisplayWidth) * CONFIG_MICROPIXEL_LVGL_PARTIAL_BUFFER_HEIGHT * 2U;

void ReleaseDisplayHardware(esp32_s3_common::Landscape320State& state, bool bus_initialized) {
    if (state.panel != nullptr) {
        (void)esp_lcd_panel_del(state.panel);
        state.panel = nullptr;
    }
    if (state.panel_io != nullptr) {
        (void)esp_lcd_panel_io_del(state.panel_io);
        state.panel_io = nullptr;
    }
    if (bus_initialized) {
        (void)spi_bus_free(kLcdSpiHost);
    }
}

}  // namespace

esp_err_t InitializeDisplayHardware(BoardHardware& hardware, esp32_s3_common::Landscape320State& state) {
    ESP_RETURN_ON_ERROR(hardware.Initialize(), kTag, "initialize shared board hardware failed");

    // In spi_bus_config_t the QSPI data lines are unions with the single-line
    // names: data0 is mosi, data1 is miso, data2 is quadwp, data3 is quadhd.
    // The unused octal lines must stay -1: zero is a valid pin and would
    // claim GPIO0, the boot button.
    spi_bus_config_t bus_config{};
    bus_config.data0_io_num = board::kLcdData0;
    bus_config.data1_io_num = board::kLcdData1;
    bus_config.sclk_io_num = board::kLcdPclk;
    bus_config.data2_io_num = board::kLcdData2;
    bus_config.data3_io_num = board::kLcdData3;
    bus_config.data4_io_num = GPIO_NUM_NC;
    bus_config.data5_io_num = GPIO_NUM_NC;
    bus_config.data6_io_num = GPIO_NUM_NC;
    bus_config.data7_io_num = GPIO_NUM_NC;
    bus_config.max_transfer_sz = static_cast<int>(kLcdTransferBytes);
    esp_err_t status = spi_bus_initialize(kLcdSpiHost, &bus_config, SPI_DMA_CH_AUTO);
    if (status != ESP_OK) {
        return status;
    }

    esp_lcd_panel_io_spi_config_t io_config{};
    io_config.cs_gpio_num = board::kLcdCs;
    // A QSPI panel carries no command/data line; the command framing below
    // tells the driver where the command ends.
    io_config.dc_gpio_num = GPIO_NUM_NC;
    io_config.spi_mode = board::kLcdSpiMode;
    io_config.pclk_hz = board::kLcdPixelClockHz;
    io_config.trans_queue_depth = 10U;
    io_config.lcd_cmd_bits = board::kLcdCommandBits;
    io_config.lcd_param_bits = board::kLcdParameterBits;
    io_config.flags.quad_mode = true;
    status = esp_lcd_new_panel_io_spi(static_cast<esp_lcd_spi_bus_handle_t>(kLcdSpiHost), &io_config, &state.panel_io);
    if (status != ESP_OK) {
        ReleaseDisplayHardware(state, true);
        return status;
    }

    nv3031b_vendor_config_t vendor_config{};
    vendor_config.flags.use_qspi_interface = 1;
    esp_lcd_panel_dev_config_t panel_config{};
    panel_config.reset_gpio_num = GPIO_NUM_NC;  // reset lives on the expander
    panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panel_config.bits_per_pixel = 16;
    panel_config.vendor_config = &vendor_config;
    status = esp_lcd_new_panel_nv3031b(state.panel_io, &panel_config, &state.panel);
    if (status == ESP_OK) {
        // The hardware reset already ran in the board power sequence; the
        // driver's reset with no GPIO is a register-level reset that the
        // vendor sequence also tolerates.
        status = esp_lcd_panel_reset(state.panel);
    }
    if (status == ESP_OK) {
        status = esp_lcd_panel_init(state.panel);
    }
    // Panel-level rotation to landscape: the vendored driver implements
    // swap_xy through the MADCTL MV bit, and the Host UI then registers a
    // plain 320x240 ROTATE_0 display. esp_lv_adapter does NOT rotate SPI
    // panels itself (it logs "SPI rotation is not handled by adapter").
    // The mirror combination is calibrated on the panel.
    if (status == ESP_OK) {
        status = esp_lcd_panel_swap_xy(state.panel, true);
    }
    if (status == ESP_OK) {
        // Landscape calibration, solved from two on-panel observations:
        // MV alone        -> left-right mirrored
        // MV + MX (bit6)  -> upside down
        // so the MY (bit7) flip restores the upright view: MV + MY.
        status = esp_lcd_panel_mirror(state.panel, false, true);
    }
    if (status == ESP_OK) {
        status = esp_lcd_panel_disp_on_off(state.panel, true);
    }
    if (status != ESP_OK) {
        ReleaseDisplayHardware(state, true);
        return status;
    }
    state.panel_name = "NV3031B";
    ESP_LOGI(kTag, "NV3031B ready: %dx%d panel in landscape (MADCTL swap), QSPI at %lu MHz", board::kDisplayWidth,
             board::kDisplayHeight, static_cast<unsigned long>(board::kLcdPixelClockHz / 1000000U));
    return ESP_OK;
}

esp_err_t InitializeTouch(BoardHardware& hardware, esp32_s3_common::Landscape320State& state) {
    // GT911 reports in the panel's portrait frame: 240 wide, 320 tall. The
    // driver flags transpose and mirror into the logical landscape frame;
    // the exact mirror combination is calibrated on the panel and follows
    // the same pattern the SZPI board uses for its rotated touch.
    esp_lcd_touch_config_t touch_config{};
    touch_config.x_max = board::kDisplayWidth;   // native X range (portrait width)
    touch_config.y_max = board::kDisplayHeight;  // native Y range (portrait height)
    touch_config.rst_gpio_num = GPIO_NUM_NC;     // reset lives on the expander
    touch_config.int_gpio_num = GPIO_NUM_NC;     // polled
    touch_config.levels.reset = 0;
    touch_config.levels.interrupt = 0;
    touch_config.flags.swap_xy = true;
    touch_config.flags.mirror_x = false;
    touch_config.flags.mirror_y = true;

    esp_lcd_panel_io_i2c_config_t io_config{};
    io_config.dev_addr = board::kGt911Address;
    io_config.scl_speed_hz = board::kControlI2cClockHz;
    // The GT911's own component macro values: a 16-bit register address with
    // the control phase disabled. With the default dc_bit_offset (8) the
    // panel-IO creation fails with "D/C bit exceeds control bytes".
    io_config.control_phase_bytes = 1;
    io_config.dc_bit_offset = 0;
    io_config.lcd_cmd_bits = 16;
    io_config.flags.disable_control_phase = 1;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(hardware.I2cBus(), &io_config, &state.touch_io), kTag,
                        "create GT911 panel IO failed");
    ESP_RETURN_ON_ERROR(esp_lcd_touch_new_i2c_gt911(state.touch_io, &touch_config, &state.touch), kTag,
                        "initialize GT911 failed");
    state.touch_name = "GT911";
    return ESP_OK;
}

}  // namespace micropixel::platform::wio_tracker_l2
