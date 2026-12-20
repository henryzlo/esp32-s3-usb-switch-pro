#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t buttons;
    int16_t axes[4];
} controller_state_t;

esp_err_t controller_ble_start(void);
controller_state_t controller_ble_state(void);
bool controller_usb_ready(void);

#ifdef __cplusplus
}
#endif
