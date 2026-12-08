
#include <stdlib.h>
#include <sys/cdefs.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_lcd_panel_interface.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_commands.h"
#include "esp_log.h"
#include "esp_lcd_nv3031b.h"

#define LCD_OPCODE_WRITE_CMD        (0x02ULL)
#define LCD_OPCODE_READ_CMD         (0x03ULL)
#define LCD_OPCODE_WRITE_COLOR      (0x32ULL)

static const char *TAG = "nv3031b";

static esp_err_t panel_nv3031b_del(esp_lcd_panel_t *panel);
static esp_err_t panel_nv3031b_reset(esp_lcd_panel_t *panel);
static esp_err_t panel_nv3031b_init(esp_lcd_panel_t *panel);
static esp_err_t panel_nv3031b_draw_bitmap(esp_lcd_panel_t *panel, int x_start, int y_start, int x_end, int y_end, const void *color_data);
static esp_err_t panel_nv3031b_invert_color(esp_lcd_panel_t *panel, bool invert_color_data);
static esp_err_t panel_nv3031b_mirror(esp_lcd_panel_t *panel, bool mirror_x, bool mirror_y);
static esp_err_t panel_nv3031b_swap_xy(esp_lcd_panel_t *panel, bool swap_axes);
static esp_err_t panel_nv3031b_set_gap(esp_lcd_panel_t *panel, int x_gap, int y_gap);
static esp_err_t panel_nv3031b_disp_on_off(esp_lcd_panel_t *panel, bool off);

typedef struct {
    esp_lcd_panel_t base;
    esp_lcd_panel_io_handle_t io;
    int reset_gpio_num;
    int x_gap;
    int y_gap;
    uint8_t fb_bits_per_pixel;
    uint8_t madctl_val; // save current value of LCD_CMD_MADCTL register
    uint8_t colmod_val; // save current value of LCD_CMD_COLMOD register
    const nv3031b_lcd_init_cmd_t *init_cmds;
    uint16_t init_cmds_size;
    struct {
        unsigned int use_qspi_interface: 1;
        unsigned int reset_level: 1;
    } flags;
} nv3031b_panel_t;

esp_err_t esp_lcd_new_panel_nv3031b(const esp_lcd_panel_io_handle_t io, const esp_lcd_panel_dev_config_t *panel_dev_config, esp_lcd_panel_handle_t *ret_panel)
{
    ESP_RETURN_ON_FALSE(io && panel_dev_config && ret_panel, ESP_ERR_INVALID_ARG, TAG, "invalid argument");

    esp_err_t ret = ESP_OK;
    nv3031b_panel_t *nv3031b = NULL;
    nv3031b = calloc(1, sizeof(nv3031b_panel_t));
    ESP_GOTO_ON_FALSE(nv3031b, ESP_ERR_NO_MEM, err, TAG, "no mem for nv3031b panel");

    if (panel_dev_config->reset_gpio_num >= 0) {
        gpio_config_t io_conf = {
            .mode = GPIO_MODE_OUTPUT,
            .pin_bit_mask = 1ULL << panel_dev_config->reset_gpio_num,
        };
        ESP_GOTO_ON_ERROR(gpio_config(&io_conf), err, TAG, "configure GPIO for RST line failed");
    }

    switch (panel_dev_config->rgb_ele_order) {
    case LCD_RGB_ELEMENT_ORDER_RGB:
        nv3031b->madctl_val = 0;
        break;
    case LCD_RGB_ELEMENT_ORDER_BGR:
        nv3031b->madctl_val |= LCD_CMD_BGR_BIT;
        break;
    default:
        ESP_GOTO_ON_FALSE(false, ESP_ERR_NOT_SUPPORTED, err, TAG, "unsupported color element order");
        break;
    }

    uint8_t fb_bits_per_pixel = 0;
    switch (panel_dev_config->bits_per_pixel) {
    case 16: // RGB565
        nv3031b->colmod_val = 0x55;
        fb_bits_per_pixel = 16;
        break;
    case 18: // RGB666
        nv3031b->colmod_val = 0x66;
        // each color component (R/G/B) should occupy the 6 high bits of a byte, which means 3 full bytes are required for a pixel
        fb_bits_per_pixel = 24;
        break;
    default:
        ESP_GOTO_ON_FALSE(false, ESP_ERR_NOT_SUPPORTED, err, TAG, "unsupported pixel width");
        break;
    }

    nv3031b->io = io;
    nv3031b->reset_gpio_num = panel_dev_config->reset_gpio_num;
    nv3031b->fb_bits_per_pixel = fb_bits_per_pixel;
    nv3031b_vendor_config_t *vendor_config = (nv3031b_vendor_config_t *)panel_dev_config->vendor_config;
    if (vendor_config) {
        nv3031b->init_cmds = vendor_config->init_cmds;
        nv3031b->init_cmds_size = vendor_config->init_cmds_size;
        nv3031b->flags.use_qspi_interface = vendor_config->flags.use_qspi_interface;
    }
    nv3031b->flags.reset_level = panel_dev_config->flags.reset_active_high;
    nv3031b->base.del = panel_nv3031b_del;
    nv3031b->base.reset = panel_nv3031b_reset;
    nv3031b->base.init = panel_nv3031b_init;
    nv3031b->base.draw_bitmap = panel_nv3031b_draw_bitmap;
    nv3031b->base.invert_color = panel_nv3031b_invert_color;
    nv3031b->base.set_gap = panel_nv3031b_set_gap;
    nv3031b->base.mirror = panel_nv3031b_mirror;
    nv3031b->base.swap_xy = panel_nv3031b_swap_xy;
    nv3031b->base.disp_on_off = panel_nv3031b_disp_on_off;
    *ret_panel = &(nv3031b->base);
    ESP_LOGD(TAG, "new nv3031b panel @%p", nv3031b);

    ESP_LOGI(TAG, "LCD panel create success, version: %d.%d.%d", ESP_LCD_NV3031B_VER_MAJOR, ESP_LCD_NV3031B_VER_MINOR,
             ESP_LCD_NV3031B_VER_PATCH);

    return ESP_OK;

err:
    if (nv3031b) {
        if (panel_dev_config->reset_gpio_num >= 0) {
            gpio_reset_pin(panel_dev_config->reset_gpio_num);
        }
        free(nv3031b);
    }
    return ret;
}

static esp_err_t rx_param(nv3031b_panel_t *nv3031b, esp_lcd_panel_io_handle_t io, int lcd_cmd, void *param, size_t param_size)
{
    if (nv3031b->flags.use_qspi_interface) {
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= (LCD_OPCODE_READ_CMD << 24);
    }
    return esp_lcd_panel_io_rx_param(io, lcd_cmd, param, param_size);
}

static esp_err_t tx_param(nv3031b_panel_t *nv3031b, esp_lcd_panel_io_handle_t io, int lcd_cmd, const void *param, size_t param_size)
{
    if (nv3031b->flags.use_qspi_interface) {
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= (LCD_OPCODE_WRITE_CMD << 24);
    }
    return esp_lcd_panel_io_tx_param(io, lcd_cmd, param, param_size);
}

static esp_err_t tx_color(nv3031b_panel_t *nv3031b, esp_lcd_panel_io_handle_t io, int lcd_cmd, const void *param, size_t param_size)
{
    if (nv3031b->flags.use_qspi_interface) {
        lcd_cmd &= 0xff;
        lcd_cmd <<= 8;
        lcd_cmd |= (LCD_OPCODE_WRITE_COLOR << 24);
    }
    return esp_lcd_panel_io_tx_color(io, lcd_cmd, param, param_size);
}

static esp_err_t panel_nv3031b_del(esp_lcd_panel_t *panel)
{
    nv3031b_panel_t *nv3031b = __containerof(panel, nv3031b_panel_t, base);

    if (nv3031b->reset_gpio_num >= 0) {
        gpio_reset_pin(nv3031b->reset_gpio_num);
    }
    ESP_LOGD(TAG, "del nv3031b panel @%p", nv3031b);
    free(nv3031b);
    return ESP_OK;
}

static esp_err_t panel_nv3031b_reset(esp_lcd_panel_t *panel)
{
    nv3031b_panel_t *nv3031b = __containerof(panel, nv3031b_panel_t, base);
    esp_lcd_panel_io_handle_t io = nv3031b->io;

    // Perform hardware reset
    if (nv3031b->reset_gpio_num >= 0) {
        gpio_set_level(nv3031b->reset_gpio_num, nv3031b->flags.reset_level);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(nv3031b->reset_gpio_num, !nv3031b->flags.reset_level);
        vTaskDelay(pdMS_TO_TICKS(120));
    } else { // Perform software reset
        ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, LCD_CMD_SWRESET, NULL, 0), TAG, "send command failed");
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    return ESP_OK;
}

static const nv3031b_lcd_init_cmd_t vendor_specific_init_default[] = {
//  {cmd, { data }, data_size, delay_ms}
    // {0x00, (uint8_t []){0x00}, 1, 0},
    {0xFD, (uint8_t []){0x06, 0x08}, 2, 0},
    {0x60, (uint8_t []){0x0C}, 1, 0},
    {0x61, (uint8_t []){0x07, 0x04}, 2, 0},
    {0xB4, (uint8_t []){0x01}, 1, 0},
    {0xB1, (uint8_t []){0x0F, 0x02, 0x03}, 3, 0},
    {0xB5, (uint8_t []){0x02, 0x02, 0x0A, 0x14}, 4, 0},
    {0xB6, (uint8_t []){0x44, 0x01, 0x9F, 0x00, 0x02}, 5, 0},
    {0xDF, (uint8_t []){0x11}, 1, 0},
    {0x67, (uint8_t []){0x21}, 1, 0},
    {0x68, (uint8_t []){0x90, 0x4F, 0x27, 0x21}, 4, 0},
    {0xE1, (uint8_t []){0x20, 0x69}, 2, 0},
    {0xE4, (uint8_t []){0x69, 0x20}, 2, 0},
    {0xE2, (uint8_t []){0x10, 0x12, 0x12, 0x30, 0x39, 0x3F}, 6, 0},
    {0xE5, (uint8_t []){0x3F, 0x33, 0x2D, 0x12, 0x12, 0x10}, 6, 0},
    {0xE0, (uint8_t []){0x06, 0x06, 0x0B, 0x12, 0x11, 0x11, 0x0E, 0x19}, 8, 0},
    {0xE3, (uint8_t []){0x19, 0x13, 0x14, 0x14, 0x14, 0x12, 0x08, 0x05}, 8, 0},
    {0xE6, (uint8_t []){0x00, 0xFF}, 2, 0},
    {0xE7, (uint8_t []){0x01, 0x04, 0x03, 0x03, 0x00, 0x12}, 6, 0},
    {0xE8, (uint8_t []){0x00, 0x70, 0x00}, 3, 0},
    {0xEC, (uint8_t []){0x54}, 1, 0},
    {0xFD, (uint8_t []){0xFA, 0xFC}, 2, 0},
    {0x3A, (uint8_t []){0x55}, 1, 0}, // 16 bits/pixel -> 5:6:5
    // {0x3A, (uint8_t []){0x66}, 1, 0}, // 18 bits/pixel -> 6:6:6
    {0x11, (uint8_t []){0x00}, 0, 100}, // Sleep Out + 120ms delay
    // {0x29, (uint8_t []){0x00}, 1, 120},  // Display On + 20ms delay (reduced from 120ms)
};

static esp_err_t panel_nv3031b_init(esp_lcd_panel_t *panel)
{
    nv3031b_panel_t *nv3031b = __containerof(panel, nv3031b_panel_t, base);
    esp_lcd_panel_io_handle_t io = nv3031b->io;
    const nv3031b_lcd_init_cmd_t *init_cmds = NULL;
    uint16_t init_cmds_size = 0;
    bool is_user_set = true;
    bool is_cmd_overwritten = false;

    ESP_LOGI(TAG, "Initializing NV3031B panel...");

    // Send no operation to flush qspi bus
    ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, 0x00, (uint8_t[]) {
        0x00,
    }, 1), TAG, "send command failed");
    
    // Set MADCTL (Memory Access Control)
    ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, LCD_CMD_MADCTL, (uint8_t[]) {
        nv3031b->madctl_val,
    }, 1), TAG, "send command failed");

    // Set COLMOD (Interface Pixel Format)
    ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, LCD_CMD_COLMOD, (uint8_t[]) {
        nv3031b->colmod_val,
    }, 1), TAG, "send command failed");

    // vendor specific initialization, it can be different between manufacturers
    // should consult the LCD supplier for initialization sequence code
    if (nv3031b->init_cmds) {
        init_cmds = nv3031b->init_cmds;
        init_cmds_size = nv3031b->init_cmds_size;
    } else {
        init_cmds = vendor_specific_init_default;
        init_cmds_size = sizeof(vendor_specific_init_default) / sizeof(nv3031b_lcd_init_cmd_t);
    }

    ESP_LOGI(TAG, "Sending %d vendor-specific initialization commands...", init_cmds_size);
    for (int i = 0; i < init_cmds_size; i++) {
        // Check if the command conflicts with internal settings
        if (is_user_set && (init_cmds[i].data_bytes > 0)) {
            switch (init_cmds[i].cmd) {
            case LCD_CMD_MADCTL:
                is_cmd_overwritten = true;
                ESP_LOGW(TAG, "Vendor init command 0x%02X (MADCTL) will override internal setting (0x%02X -> 0x%02X)",
                         init_cmds[i].cmd, nv3031b->madctl_val, ((uint8_t *)init_cmds[i].data)[0]);
                nv3031b->madctl_val = ((uint8_t *)init_cmds[i].data)[0];
                break;
            case LCD_CMD_COLMOD:
                is_cmd_overwritten = true;
                ESP_LOGW(TAG, "Vendor init command 0x%02X (COLMOD) will override internal setting (0x%02X -> 0x%02X)",
                         init_cmds[i].cmd, nv3031b->colmod_val, ((uint8_t *)init_cmds[i].data)[0]);
                nv3031b->colmod_val = ((uint8_t *)init_cmds[i].data)[0];
                break;
            default:
                is_cmd_overwritten = false;
                break;
            }

            if (is_cmd_overwritten) {
                is_cmd_overwritten = false;
            }
        }

        // Send command
        if (init_cmds[i].data_bytes > 0) {
            ESP_LOGD(TAG, "Sending cmd 0x%02X with %d bytes", init_cmds[i].cmd, init_cmds[i].data_bytes);
        } else {
            ESP_LOGD(TAG, "Sending cmd 0x%02X (no data)", init_cmds[i].cmd);
        }
        ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, init_cmds[i].cmd, init_cmds[i].data, init_cmds[i].data_bytes), TAG,
                            "send command failed");
        if (init_cmds[i].delay_ms > 0) {
            ESP_LOGD(TAG, "Delay %d ms after cmd 0x%02X", init_cmds[i].delay_ms, init_cmds[i].cmd);
            vTaskDelay(pdMS_TO_TICKS(init_cmds[i].delay_ms));
        }
    }

    ESP_LOGI(TAG, "Vendor initialization commands completed successfully");

    return ESP_OK;
}

static esp_err_t panel_nv3031b_draw_bitmap(esp_lcd_panel_t *panel, int x_start, int y_start, int x_end, int y_end, const void *color_data)
{
    nv3031b_panel_t *nv3031b = __containerof(panel, nv3031b_panel_t, base);
    assert((x_start < x_end) && (y_start < y_end) && "start position must be smaller than end position");
    esp_lcd_panel_io_handle_t io = nv3031b->io;

    x_start += nv3031b->x_gap;
    x_end += nv3031b->x_gap;
    y_start += nv3031b->y_gap;
    y_end += nv3031b->y_gap;

    // define an area of frame memory where MCU can access
    ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, LCD_CMD_CASET, (uint8_t[]) {
        (x_start >> 8) & 0xFF,
        x_start & 0xFF,
        ((x_end - 1) >> 8) & 0xFF,
        (x_end - 1) & 0xFF,
    }, 4), TAG, "send command failed");
    ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, LCD_CMD_RASET, (uint8_t[]) {
        (y_start >> 8) & 0xFF,
        y_start & 0xFF,
        ((y_end - 1) >> 8) & 0xFF,
        (y_end - 1) & 0xFF,
    }, 4), TAG, "send command failed");
    // transfer frame buffer
    size_t len = (x_end - x_start) * (y_end - y_start) * nv3031b->fb_bits_per_pixel / 8;
    ESP_RETURN_ON_ERROR(tx_color(nv3031b, io, LCD_CMD_RAMWR, color_data, len), TAG, "send color failed");

    return ESP_OK;
}

static esp_err_t panel_nv3031b_invert_color(esp_lcd_panel_t *panel, bool invert_color_data)
{
    nv3031b_panel_t *nv3031b = __containerof(panel, nv3031b_panel_t, base);
    esp_lcd_panel_io_handle_t io = nv3031b->io;
    int command = 0;
    if (invert_color_data) {
        command = LCD_CMD_INVON;
    } else {
        command = LCD_CMD_INVOFF;
    }
    ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, command, NULL, 0), TAG, "send command failed");
    return ESP_OK;
}

static esp_err_t panel_nv3031b_mirror(esp_lcd_panel_t *panel, bool mirror_x, bool mirror_y)
{
    nv3031b_panel_t *nv3031b = __containerof(panel, nv3031b_panel_t, base);
    esp_lcd_panel_io_handle_t io = nv3031b->io;
    // Standard MADCTL address-order bits: MX = bit6 (0x40) flips the column
    // order, MY = bit7 (0x80) flips the row order. The original copy used
    // BIT(1)/BIT(0) (the ML/MH scan-order bits), which never manifested
    // because the vendor defaults kept both mirrors off.
    if (mirror_x) {
        nv3031b->madctl_val |= 0x40U;
    } else {
        nv3031b->madctl_val &= ~0x40U;
    }
    if (mirror_y) {
        nv3031b->madctl_val |= 0x80U;
    } else {
        nv3031b->madctl_val &= ~0x80U;
    }
    ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, LCD_CMD_MADCTL, (uint8_t[]) {
        nv3031b->madctl_val
    }, 1), TAG, "send command failed");
    return ESP_OK;
}

static esp_err_t panel_nv3031b_swap_xy(esp_lcd_panel_t *panel, bool swap_axes)
{
    nv3031b_panel_t *nv3031b = __containerof(panel, nv3031b_panel_t, base);
    esp_lcd_panel_io_handle_t io = nv3031b->io;
    // MADCTL MV bit: the controller transposes the CASET/RASET address
    // window and the pixel scan direction itself, so draw_bitmap needs no
    // coordinate handling (same approach as the st77916 SPI/QSPI driver).
    if (swap_axes) {
        nv3031b->madctl_val |= 0x20U;
    } else {
        nv3031b->madctl_val &= ~0x20U;
    }
    ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, LCD_CMD_MADCTL, (uint8_t[]) {
        nv3031b->madctl_val
    }, 1), TAG, "send command failed");
    return ESP_OK;
}

static esp_err_t panel_nv3031b_set_gap(esp_lcd_panel_t *panel, int x_gap, int y_gap)
{
    nv3031b_panel_t *nv3031b = __containerof(panel, nv3031b_panel_t, base);
    nv3031b->x_gap = x_gap;
    nv3031b->y_gap = y_gap;
    return ESP_OK;
}

static esp_err_t panel_nv3031b_disp_on_off(esp_lcd_panel_t *panel, bool on_off)
{
    nv3031b_panel_t *nv3031b = __containerof(panel, nv3031b_panel_t, base);
    esp_lcd_panel_io_handle_t io = nv3031b->io;
    int command = 0;
    if (on_off) {
        command = LCD_CMD_DISPON;
    } else {
        command = LCD_CMD_DISPOFF;
    }
    ESP_RETURN_ON_ERROR(tx_param(nv3031b, io, command, NULL, 0), TAG, "send command failed");
    return ESP_OK;
}
