#include "parking_hardware.h"

#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#define TRIGGER_PIN GPIO_NUM_18
#define ECHO_PIN GPIO_NUM_23
#define SERVO_PIN GPIO_NUM_22
#define BUTTON_PIN GPIO_NUM_15
#define RED_PIN GPIO_NUM_25
#define GREEN_PIN GPIO_NUM_26
#define BLUE_PIN GPIO_NUM_27

#define ECHO_RISE_TIMEOUT_US 3000
#define ECHO_PULSE_TIMEOUT_US 25000
#define DISTANCE_MIN_CM 2.0f
#define DISTANCE_MAX_CM 400.0f
#define SOUND_SPEED_CM_PER_US 0.0343f

#define SERVO_PWM_HZ 50U
#define SERVO_PWM_RESOLUTION LEDC_TIMER_14_BIT
#define SERVO_PWM_MODE LEDC_LOW_SPEED_MODE
#define SERVO_PWM_TIMER LEDC_TIMER_0
#define SERVO_PWM_CHANNEL LEDC_CHANNEL_0

static bool initialized;

static uint32_t servo_duty(uint32_t pulse_us)
{
    const uint32_t period_us = 1000000U / SERVO_PWM_HZ;
    const uint32_t counts = 1U << SERVO_PWM_RESOLUTION;
    return (pulse_us * counts + period_us / 2U) / period_us;
}

static esp_err_t init_servo(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = SERVO_PWM_MODE,
        .duty_resolution = SERVO_PWM_RESOLUTION,
        .timer_num = SERVO_PWM_TIMER,
        .freq_hz = SERVO_PWM_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        return err;
    }

    const ledc_channel_config_t channel = {
        .gpio_num = SERVO_PIN,
        .speed_mode = SERVO_PWM_MODE,
        .channel = SERVO_PWM_CHANNEL,
        .timer_sel = SERVO_PWM_TIMER,
        .duty = servo_duty(PARKING_GATE_CLOSED_US),
    };
    return ledc_channel_config(&channel);
}

esp_err_t parking_hardware_init(void)
{
    if (initialized) {
        return ESP_OK;
    }

    const gpio_config_t outputs = {
        .pin_bit_mask = (1ULL << TRIGGER_PIN) | (1ULL << RED_PIN) |
                        (1ULL << GREEN_PIN) | (1ULL << BLUE_PIN),
        .mode = GPIO_MODE_OUTPUT,
    };
    esp_err_t err = gpio_config(&outputs);
    if (err != ESP_OK) {
        return err;
    }
    gpio_set_level(TRIGGER_PIN, 0);
    gpio_set_level(RED_PIN, 0);
    gpio_set_level(GREEN_PIN, 0);
    gpio_set_level(BLUE_PIN, 0);

    const gpio_config_t echo = {
        .pin_bit_mask = 1ULL << ECHO_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    err = gpio_config(&echo);
    if (err != ESP_OK) {
        return err;
    }

    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << BUTTON_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    err = gpio_config(&button);
    if (err != ESP_OK) {
        return err;
    }

    err = init_servo();
    if (err == ESP_OK) {
        initialized = true;
    }
    return err;
}

static esp_err_t wait_for_echo_level(int level, int64_t timeout_us, int64_t *edge_us)
{
    const int64_t deadline = esp_timer_get_time() + timeout_us;
    while (esp_timer_get_time() < deadline) {
        if (gpio_get_level(ECHO_PIN) == level) {
            const int64_t observed = esp_timer_get_time();
            if (observed >= deadline) {
                break;
            }
            *edge_us = observed;
            return ESP_OK;
        }
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t parking_read_distance_cm(float *centimeters)
{
    if (centimeters == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (gpio_get_level(ECHO_PIN) != 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    gpio_set_level(TRIGGER_PIN, 1);
    esp_rom_delay_us(10);
    gpio_set_level(TRIGGER_PIN, 0);

    int64_t rise_us;
    esp_err_t err = wait_for_echo_level(1, ECHO_RISE_TIMEOUT_US, &rise_us);
    if (err != ESP_OK) {
        return err;
    }

    int64_t fall_us;
    err = wait_for_echo_level(0, ECHO_PULSE_TIMEOUT_US, &fall_us);
    if (err != ESP_OK) {
        return err;
    }

    const float distance = (float)(fall_us - rise_us) * SOUND_SPEED_CM_PER_US / 2.0f;
    if (distance < DISTANCE_MIN_CM || distance > DISTANCE_MAX_CM) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *centimeters = distance;
    return ESP_OK;
}

bool parking_button_pressed(void)
{
    return initialized && gpio_get_level(BUTTON_PIN) == 0;
}

esp_err_t parking_set_gate(bool open)
{
    if (!initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    const uint32_t pulse_us = open ? PARKING_GATE_OPEN_US : PARKING_GATE_CLOSED_US;
    /* Only the control task updates this channel after initialization. */
    esp_err_t err = ledc_set_duty(SERVO_PWM_MODE, SERVO_PWM_CHANNEL, servo_duty(pulse_us));
    if (err != ESP_OK) {
        return err;
    }
    return ledc_update_duty(SERVO_PWM_MODE, SERVO_PWM_CHANNEL);
}

void parking_set_rgb(bool red, bool green, bool blue)
{
    if (initialized) {
        gpio_set_level(RED_PIN, red);
        gpio_set_level(GREEN_PIN, green);
        gpio_set_level(BLUE_PIN, blue);
    }
}
