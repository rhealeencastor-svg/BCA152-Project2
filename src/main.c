#include <stdbool.h>
#include <string.h>
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "parking_checkout.h"
#include "parking_display.h"
#include "parking_hardware.h"

#define SENSE_PERIOD_MS 100
#define BUTTON_PERIOD_MS 10
#define DEBOUNCE_MS 40
#define EMPTY_ENTRY_TIMEOUT_MS 6000
#define MIN_ENTRY_OPEN_MS 2000
#define MIN_EXIT_OPEN_MS 2000
#define EXIT_AUTHORIZATION_MS 5000
#define SENSOR_STALE_MS 400
#define CONFIRM_SAMPLES 3
#define OCCUPIED_DISTANCE_CM 12.0f
#define VACANT_DISTANCE_CM 16.0f

static const char *TAG = "parking";
static QueueHandle_t event_queue;
static QueueHandle_t display_queue;

typedef enum {
    CHECKING,
    AVAILABLE,
    ENTRY_OPEN,
    OCCUPIED_UNPAID,
    PAYMENT_PENDING,
    EXIT_AUTHORIZED,
    EXIT_OPEN,
    FAULT
} parking_state_t;

typedef struct {
    bool button;
    bool distance_valid;
    float distance_cm;
    TickType_t sampled_at;
} parking_event_t;

typedef struct {
    parking_state_t state;
    bool gate_open;
    bool distance_valid;
    float distance_cm;
    char checkout_url[PARKING_CHECKOUT_URL_SIZE];
} parking_view_t;

typedef struct {
    bool distance_valid;
    float distance_cm;
    TickType_t sampled_at;
    bool known;
    bool occupied;
    bool candidate_occupied;
    unsigned confirmations;
    unsigned failures;
} parking_range_t;

static const struct {
    const char *name;
    const char *detail;
    bool red;
    bool green;
    bool blue;
} status_info[] = {
    [CHECKING] = { "CHECKING", "WAIT FOR SENSOR", false, false, true },
    [AVAILABLE] = { "AVAILABLE", "PRESS BUTTON", false, true, false },
    [ENTRY_OPEN] = { "ENTRY OPEN", "MOVE MODEL CAR IN", false, false, true },
    [OCCUPIED_UNPAID] = { "OCCUPIED UNPAID", "WAIT FOR CHECKOUT", true, false, false },
    [PAYMENT_PENDING] = { "PAYMENT PENDING", "SCAN TO PAY", true, false, false },
    [EXIT_AUTHORIZED] = { "PAYMENT VERIFIED", "WAIT FOR GATE", false, true, true },
    [EXIT_OPEN] = { "EXIT OPEN", "MOVE MODEL CAR OUT", false, true, true },
    [FAULT] = { "FAULT", "CHECK SERIAL LOG", true, true, false },
};

static void sensor_task(void *arg)
{
    (void)arg;
    for (;;) {
        parking_event_t event = { 0 };
        event.distance_valid = parking_read_distance_cm(&event.distance_cm) == ESP_OK;
        event.sampled_at = xTaskGetTickCount();
        if (xQueueSend(event_queue, &event, 0) != pdTRUE) {
            ESP_LOGW(TAG, "Sensor update dropped: event queue full");
        }
        vTaskDelay(pdMS_TO_TICKS(SENSE_PERIOD_MS));
    }
}

static void button_task(void *arg)
{
    (void)arg;
    bool stable = parking_button_pressed();
    bool candidate = stable;
    TickType_t changed_at = xTaskGetTickCount();
    for (;;) {
        const TickType_t now = xTaskGetTickCount();
        const bool pressed = parking_button_pressed();
        if (pressed != candidate) {
            candidate = pressed;
            changed_at = now;
        } else if (pressed != stable && now - changed_at >= pdMS_TO_TICKS(DEBOUNCE_MS)) {
            stable = pressed;
            if (stable) {
                const parking_event_t event = { .button = true, .sampled_at = now };
                if (xQueueSend(event_queue, &event, 0) != pdTRUE) {
                    ESP_LOGW(TAG, "Button press dropped: event queue full");
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(BUTTON_PERIOD_MS));
    }
}

static void update_range(parking_range_t *range, const parking_event_t *event)
{
    range->distance_valid = event->distance_valid;
    range->distance_cm = event->distance_cm;
    range->sampled_at = event->sampled_at;
    if (!event->distance_valid) {
        range->confirmations = 0;
        if (range->failures < CONFIRM_SAMPLES) {
            ++range->failures;
        }
        return;
    }
    range->failures = 0;

    const float distance = event->distance_cm;
    if (!range->known && distance > OCCUPIED_DISTANCE_CM && distance < VACANT_DISTANCE_CM) {
        range->confirmations = 0;
        return;
    }
    const bool occupied = distance <= OCCUPIED_DISTANCE_CM ||
                          (range->known && range->occupied && distance < VACANT_DISTANCE_CM);
    if (range->confirmations == 0 || range->candidate_occupied != occupied) {
        range->candidate_occupied = occupied;
        range->confirmations = 1;
    } else if (range->confirmations < CONFIRM_SAMPLES) {
        ++range->confirmations;
    }
    if (range->confirmations == CONFIRM_SAMPLES) {
        range->known = true;
        range->occupied = occupied;
    }
}

static void start_checkout(uint32_t *generation)
{
    if (++*generation == 0) {
        ++*generation;
    }
    parking_checkout_set_session(*generation);
}

static void control_task(void *arg)
{
    (void)arg;
    parking_range_t range = { .sampled_at = xTaskGetTickCount() };
    parking_state_t state = CHECKING;
    parking_state_t last_reported = FAULT;
    bool gate_open = false;
    bool actuator_fault = false;
    TickType_t opened_at = 0;
    TickType_t authorized_at = 0;
    TickType_t last_report_at = xTaskGetTickCount();
    uint32_t checkout_generation = 0;
    char checkout_url[PARKING_CHECKOUT_URL_SIZE] = "";

    for (;;) {
        parking_event_t event = { 0 };
        const bool received = xQueueReceive(event_queue, &event, pdMS_TO_TICKS(100)) == pdTRUE;
        const TickType_t now = xTaskGetTickCount();
        if (received && !event.button) {
            update_range(&range, &event);
        }
        const bool fresh = now - range.sampled_at <= pdMS_TO_TICKS(SENSOR_STALE_MS);
        const bool fault = actuator_fault || !fresh || range.failures >= CONFIRM_SAMPLES;
        const bool confirmed = fresh && range.distance_valid && range.confirmations == CONFIRM_SAMPLES;
        if (received && event.button) {
            ESP_LOGI(TAG, "Button pressed");
        }

        parking_checkout_event_t checkout;
        if (parking_checkout_read(&checkout) && checkout.generation == checkout_generation &&
            (state == OCCUPIED_UNPAID || state == PAYMENT_PENDING)) {
            if (checkout.status == CHECKOUT_READY) {
                strcpy(checkout_url, checkout.url);
                state = PAYMENT_PENDING;
            } else if (checkout.status == CHECKOUT_PAID) {
                checkout_url[0] = '\0';
                authorized_at = now;
                state = EXIT_AUTHORIZED;
                ESP_LOGI(TAG, "Session payment verified");
            } else {
                checkout_url[0] = '\0';
                state = OCCUPIED_UNPAID;
                start_checkout(&checkout_generation);
            }
        }

        if (state == EXIT_AUTHORIZED && now - authorized_at >= pdMS_TO_TICKS(EXIT_AUTHORIZATION_MS)) {
            state = OCCUPIED_UNPAID;
            start_checkout(&checkout_generation);
            ESP_LOGW(TAG, "Exit authorization expired before a safe opening");
        }

        if (!fault && confirmed) {
            if (state == CHECKING || (state == AVAILABLE && range.occupied)) {
                if (range.occupied) {
                    state = OCCUPIED_UNPAID;
                    start_checkout(&checkout_generation);
                } else {
                    state = AVAILABLE;
                }
            }

            if (received && event.button && state == AVAILABLE && !range.occupied &&
                now - event.sampled_at <= pdMS_TO_TICKS(SENSOR_STALE_MS)) {
                if (parking_set_gate(true) == ESP_OK) {
                    gate_open = true;
                    opened_at = now;
                    state = ENTRY_OPEN;
                } else {
                    actuator_fault = true;
                }
            }

            if (state == ENTRY_OPEN) {
                const unsigned hold_ms = range.occupied ? MIN_ENTRY_OPEN_MS : EMPTY_ENTRY_TIMEOUT_MS;
                if (now - opened_at >= pdMS_TO_TICKS(hold_ms)) {
                    if (parking_set_gate(false) == ESP_OK) {
                        gate_open = false;
                        if (range.occupied) {
                            state = OCCUPIED_UNPAID;
                            start_checkout(&checkout_generation);
                        } else {
                            state = AVAILABLE;
                        }
                    } else {
                        actuator_fault = true;
                    }
                }
            }

            if (state == EXIT_AUTHORIZED && range.occupied) {
                if (parking_set_gate(true) == ESP_OK) {
                    gate_open = true;
                    opened_at = now;
                    state = EXIT_OPEN;
                } else {
                    actuator_fault = true;
                }
            }

            if (state == EXIT_OPEN && !range.occupied &&
                now - opened_at >= pdMS_TO_TICKS(MIN_EXIT_OPEN_MS)) {
                if (parking_set_gate(false) == ESP_OK) {
                    gate_open = false;
                    state = AVAILABLE;
                    parking_checkout_set_session(0);
                } else {
                    actuator_fault = true;
                }
            }
        }

        parking_view_t view = {
            .state = fault || actuator_fault ? FAULT : state,
            .gate_open = gate_open,
            .distance_valid = fresh && range.distance_valid,
            .distance_cm = range.distance_cm,
        };
        if (view.state == PAYMENT_PENDING) {
            strcpy(view.checkout_url, checkout_url);
        }
        if (view.state != last_reported || now - last_report_at >= pdMS_TO_TICKS(1000)) {
            xQueueOverwrite(display_queue, &view);
            const char *gate = view.gate_open ? "OPEN" : "CLOSED";
            if (view.distance_valid) {
                ESP_LOGI(TAG, "%s | gate %s | distance %.1f cm",
                         status_info[view.state].name, gate, view.distance_cm);
            } else {
                ESP_LOGW(TAG, "%s | gate %s | ultrasonic reading unavailable",
                         status_info[view.state].name, gate);
            }
            last_reported = view.state;
            last_report_at = now;
        }
    }
}

static void display_task(void *arg)
{
    (void)arg;
    const bool oled_ready = parking_display_init() == ESP_OK;
    ESP_LOGI(TAG, "OLED %s; checking RGB channels", oled_ready ? "ready" : "unavailable");
    if (oled_ready && parking_display_show("STARTUP", "RGB SELF-TEST", 0.0f, false) != ESP_OK) {
        ESP_LOGW(TAG, "OLED startup screen failed");
    }
    parking_set_rgb(true, false, false);
    vTaskDelay(pdMS_TO_TICKS(250));
    parking_set_rgb(false, true, false);
    vTaskDelay(pdMS_TO_TICKS(250));
    parking_set_rgb(false, false, true);
    vTaskDelay(pdMS_TO_TICKS(250));

    parking_view_t view;
    while (xQueueReceive(display_queue, &view, portMAX_DELAY) == pdTRUE) {
        parking_set_rgb(status_info[view.state].red, status_info[view.state].green,
                        status_info[view.state].blue);
        if (oled_ready) {
            esp_err_t err = view.checkout_url[0]
                ? parking_display_checkout(view.checkout_url, view.distance_cm, view.distance_valid)
                : parking_display_show(status_info[view.state].name, status_info[view.state].detail,
                                       view.distance_cm, view.distance_valid);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "OLED refresh failed");
            }
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "Project 2 - Smart Parking (ESP32-WROOM)");
    ESP_ERROR_CHECK(parking_hardware_init());
    esp_err_t checkout_error = parking_checkout_start();
    if (checkout_error != ESP_OK) {
        ESP_LOGW(TAG, "Checkout unavailable: %s", esp_err_to_name(checkout_error));
    }
    event_queue = xQueueCreate(8, sizeof(parking_event_t));
    display_queue = xQueueCreate(1, sizeof(parking_view_t));
    ESP_ERROR_CHECK(event_queue && display_queue ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(control_task, "parking_control", 3072, NULL, 4, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(sensor_task, "parking_sensor", 3072, NULL, 3, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(button_task, "parking_button", 2048, NULL, 3, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(display_task, "parking_display", 4096, NULL, 2, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);
}
