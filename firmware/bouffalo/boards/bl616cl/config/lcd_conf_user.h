// SPDX-License-Identifier: Apache-2.0
#ifndef MPX_LCD_CONF_USER_H
#define MPX_LCD_CONF_USER_H
#define LCD_DBI_ST7796
#define LCD_DBI_INTERFACE_TYPE 1
#define ST7796_DBI_PIXEL_FORMAT 1
#define ST7796_DBI_W 320
#define ST7796_DBI_H 480
#define ST7796_DBI_OFFSET_X 0
#define ST7796_DBI_OFFSET_Y 0
#define ST7796_DBI_COLOR_ORDER 1
#define ST7796_DBI_COLOR_REVERSAL 1
#define ST7796_DBI_DIR_MIRROR 1
#define LCD_DBI_WORK_MODE 3
#define LCD_DBI_GPIO_INIT_FUNC board_lcd_dbi_type_b_gpio_init
#define LCD_RGB_ORDER_MODE 0
/* Panel transfer byte order; CPU rendering and screenshots stay native RGB565. */
#define MPX_DBI_RGB565_BYTE_SWAP 0
#define LCD_DBI_DMA_NAME "dma0_ch3"
#define DBI_DBI_DATA_SIZE_MAX (320 * 480 * 2)
/* The connector offers EN, not a separate LCD reset/backlight GPIO. */
#define LCD_RESET_EN 0
#define LCD_BACKLIGHT_EN 0
#endif
