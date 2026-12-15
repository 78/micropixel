// SPDX-License-Identifier: Apache-2.0
/* GT911 and ES8388 share I2C0. Serialize complete SDK transactions,
 * including codec changes made by the playback worker. */
#include "shared_i2c.h"

#include <errno.h>

#include "FreeRTOS.h"
#include "bflb_i2c.h"
#include "semphr.h"

static SemaphoreHandle_t bus_lock;

bool mpx_shared_i2c_init(void) {
    /* Both initializers run sequentially in the host startup task. */
    if (bus_lock == NULL) {
        bus_lock = xSemaphoreCreateMutex();
    }
    return bus_lock != NULL;
}

int __real_bflb_i2c_transfer(struct bflb_device_s *dev, struct bflb_i2c_msg_s *msgs, int count);
int __wrap_bflb_i2c_transfer(struct bflb_device_s *dev, struct bflb_i2c_msg_s *msgs, int count) {
    if (bus_lock == NULL || xSemaphoreTake(bus_lock, portMAX_DELAY) != pdTRUE) {
        return -ENOMEM;
    }
    int result = __real_bflb_i2c_transfer(dev, msgs, count);
    xSemaphoreGive(bus_lock);
    return result;
}
