#pragma once

#include <stdbool.h>

#include "esp_err.h"

#define PARKING_GATE_CLOSED_US 1100U
#define PARKING_GATE_OPEN_US 1500U

esp_err_t parking_hardware_init(void);

/* Call from one task, at least 60 ms apart. The output changes only on success. */
esp_err_t parking_read_distance_cm(float *centimeters);

bool parking_button_pressed(void);
esp_err_t parking_set_gate(bool open);
void parking_set_rgb(bool red, bool green, bool blue);
