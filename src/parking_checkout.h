#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define PARKING_CHECKOUT_URL_SIZE 33

typedef enum {
    CHECKOUT_READY,
    CHECKOUT_PAID,
    CHECKOUT_EXPIRED
} parking_checkout_status_t;

typedef struct {
    uint32_t generation;
    parking_checkout_status_t status;
    char url[PARKING_CHECKOUT_URL_SIZE];
} parking_checkout_event_t;

esp_err_t parking_checkout_start(void);
/* Generation 0 ends the current checkout. The control task owns generations. */
void parking_checkout_set_session(uint32_t generation);
bool parking_checkout_read(parking_checkout_event_t *event);
