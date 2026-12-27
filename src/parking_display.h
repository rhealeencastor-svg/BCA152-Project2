#pragma once

#include <stdbool.h>

#include "esp_err.h"

/* Initialize the optional SSD1306. Call display functions from the same task. */
esp_err_t parking_display_init(void);

/* Write one frame. An invalid distance is displayed as -- CM. */
esp_err_t parking_display_show(const char *status, const char *detail,
                              float distance_cm, bool distance_valid);

/* Show a test checkout QR code and the latest measured distance. */
esp_err_t parking_display_checkout(const char *url, float distance_cm, bool distance_valid);
