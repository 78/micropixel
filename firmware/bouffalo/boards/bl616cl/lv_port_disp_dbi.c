/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "bflb_l1c.h"
#include "lcd.h"
#include "lv_port_disp.h"
#include "media_display.h"
#include "mipi_dbi/bl_mipi_dbi.h"

/* One retained CPU framebuffer. Blocking DBI DMA finishes before the caller
 * can mutate or release it; panel GRAM retains the presented image. */
static uint16_t framebuffer[LCD_W * LCD_H] __ALIGNED(64) ATTR_NOINIT_PSRAM_SECTION;
static bool ready;
static bool byte_swap = MPX_DBI_RGB565_BYTE_SWAP;

/* The graphics lock excludes renderers and screenshots until the synchronous
 * transfer has finished and the retained native framebuffer is restored. */
static void swap_frame_bytes(uint16_t *pixels) {
    typedef uint32_t alias_u32 __attribute__((may_alias));
    alias_u32 *words = (alias_u32 *)pixels;
    for (size_t i = 0; i < LCD_W * LCD_H / 2; ++i) {
        uint32_t p = words[i];
        words[i] = ((p & 0x00ff00ffU) << 8) | ((p >> 8) & 0x00ff00ffU);
    }
}

void media_display_set_rgb565_byte_swap(bool enabled) { byte_swap = enabled; }

/* Portrait MADCTL keeps the physically verified horizontal mirror setting. */
void media_display_set_panel_colors(bool bgr, bool inverted) {
    uint32_t madctl = (ST7796_DBI_DIR_MIRROR ? 0x40U : 0U) | (bgr ? 0x08U : 0U);
    lcd_dbi_transmit_cmd_para(0x36, &madctl, 1);
    lcd_dbi_transmit_cmd_para(inverted ? 0x21 : 0x20, NULL, 0);
}
static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels) {
    (void)area;
    (void)pixels;
    lv_display_flush_ready(display);
}
lv_display_t *lv_port_disp_init(void) {
    if (lcd_init() != 0) return NULL;
    lcd_set_dir(0, 0);
    memset(framebuffer, 0, sizeof(framebuffer));
    lv_display_t *display = lv_display_create(LCD_W, LCD_H);
    if (!display) return NULL;
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(display, flush);
    lv_display_set_buffers(display, framebuffer, NULL, sizeof(framebuffer), LV_DISPLAY_RENDER_MODE_FULL);
    ready = true;
    return display;
}
bool media_display_begin_direct_rgb565(void) { return ready; }
bool media_display_end_direct_rgb565(void) { return ready; }
bool media_display_is_direct_rgb565(void) { return ready; }
uint16_t *media_display_acquire_direct_rgb565(uint32_t *stride) {
    if (stride) *stride = LCD_W;
    return ready ? framebuffer : NULL;
}
bool media_display_copy_direct_rgb565(const uint8_t *source, uint32_t stride, uint16_t *destination) {
    if (!source || destination != framebuffer || stride < LCD_W * 2) return false;
    for (uint32_t y = 0; y < LCD_H; y++) memcpy(destination + y * LCD_W, source + y * stride, LCD_W * 2);
    return true;
}
bool media_display_present_direct_rgb565(uint16_t *buffer, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!ready || buffer != framebuffer || x || y || w != LCD_W || h != LCD_H) return false;
    if (byte_swap) swap_frame_bytes(buffer);
    bflb_l1c_dcache_clean_range(buffer, sizeof(framebuffer));
    lcd_draw_picture_blocking(0, 0, LCD_W - 1, LCD_H - 1, buffer);
    if (byte_swap) swap_frame_bytes(buffer);
    return true;
}
const void *media_display_get_scanout(lv_color_format_t *format) {
    if (format) *format = LV_COLOR_FORMAT_RGB565;
    return ready ? framebuffer : NULL;
}
bool media_display_enter_video_mode(void) { return false; }
bool media_display_leave_video_mode(void) { return true; }
bool media_display_is_video_mode(void) { return false; }
