/* SPDX-License-Identifier: Apache-2.0 */
#include "gt911.h"

#include <stdio.h>
#include <string.h>

#include "bflb_gpio.h"
#include "bflb_i2c.h"
#include "bflb_mtimer.h"
#include "shared_i2c.h"
static struct bflb_device_s *bus;
static uint8_t address;
static uint16_t width, height;
static int transfer(uint16_t reg, uint8_t *bytes, uint16_t length, bool read) {
    uint8_t subaddress[2] = {(uint8_t)(reg >> 8), (uint8_t)reg};
    struct bflb_i2c_msg_s messages[2] = {
        {.addr = address, .flags = I2C_M_NOSTOP, .buffer = subaddress, .length = 2},
        {.addr = address, .flags = read ? I2C_M_READ : I2C_M_WRITE, .buffer = bytes, .length = length}};
    return bflb_i2c_transfer(bus, messages, 2);
}
int gt911_i2c_init(touch_coord_t *maximum) {
    if (!mpx_shared_i2c_init()) return -1;
    struct bflb_device_s *gpio = bflb_device_get_by_name("gpio");
    bflb_gpio_init(gpio, GPIO_PIN_11, GPIO_FUNC_I2C0 | GPIO_ALTERNATE | GPIO_PULLUP | GPIO_SMT_EN | GPIO_DRV_1);
    bflb_gpio_init(gpio, GPIO_PIN_20, GPIO_FUNC_I2C0 | GPIO_ALTERNATE | GPIO_PULLUP | GPIO_SMT_EN | GPIO_DRV_1);
    bus = bflb_device_get_by_name("i2c0");
    bflb_i2c_init(bus, 100000);
    uint8_t product[4], size[4];
    /* The controller can miss the first access immediately after MCU reset.
     * Retry with a fresh peripheral state without changing sensor config. */
    for (unsigned attempt = 0; attempt < 5; attempt++) {
        for (unsigned i = 0; i < 2; i++) {
            address = i ? 0x14 : 0x5d;
            if (transfer(0x8140, product, 4, true) == 0 && !memcmp(product, "911", 3)) {
                if (transfer(0x8048, size, 4, true) != 0) return -1;
                width = size[0] | size[1] << 8;
                height = size[2] | size[3] << 8;
                if (!width || !height || width > 4096 || height > 4096) return -1;
                if (maximum) *maximum = (touch_coord_t){width, height};
                printf("[GT911] addr=0x%02x product=%.4s range=%ux%u polling; config preserved\r\n", address, product,
                       width, height);
                return 0;
            }
        }
        bflb_i2c_deinit(bus);
        bflb_mtimer_delay_ms(50);
        bflb_i2c_init(bus, 100000);
    }
    printf("[GT911] no response at 0x5d/0x14\r\n");
    return -1;
}
int mpx_gt911_read(uint8_t *count, touch_coord_t *points, uint8_t *ids, uint8_t capacity) {
    if (!count || !points || !capacity) return -1;
    *count = 0;
    uint8_t status = 0, raw[40];
    if (transfer(0x814e, &status, 1, true)) return -1;
    if (!(status & 0x80)) return 0;
    unsigned n = status & 15;
    if (n > 5) {
        status = 0;
        (void)transfer(0x814e, &status, 1, false);
        return -1;
    }
    if (n && transfer(0x814f, raw, n * 8, true)) return -1;
    status = 0;
    if (transfer(0x814e, &status, 1, false)) return -1;
    *count = n > capacity ? capacity : n;
    for (unsigned i = 0; i < *count; i++) {
        if (ids) ids[i] = raw[8 * i] & 15;
        points[i] = (touch_coord_t){raw[8 * i + 1] | raw[8 * i + 2] << 8, raw[8 * i + 3] | raw[8 * i + 4] << 8};
    }
    return 1;
}
int gt911_i2c_read(uint8_t *n, touch_coord_t *p, uint8_t capacity) {
    return mpx_gt911_read(n, p, NULL, capacity) < 0 ? -1 : 0;
}
int gt911_i2c_get_gesture_id(void) {
    uint8_t value;
    return transfer(0x814e, &value, 1, true) ? -1 : value;
}
