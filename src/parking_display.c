#include "parking_display.h"
#include "qrcodegen.h"

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/i2c_master.h"

enum {
    OLED_WIDTH = 128,
    OLED_HEIGHT = 64,
    OLED_PAGES = OLED_HEIGHT / 8,
    OLED_TIMEOUT_MS = 50,
    GLYPH_WIDTH = 5,
    GLYPH_HEIGHT = 7,
    GLYPH_ADVANCE = GLYPH_WIDTH + 1,
    LARGE_TEXT_SCALE = 2,
    LARGE_TEXT_LIMIT = (OLED_WIDTH + LARGE_TEXT_SCALE) /
                       (GLYPH_ADVANCE * LARGE_TEXT_SCALE),
    CHECKOUT_QR_WIDTH = 66,
    CHECKOUT_QR_MAX_VERSION = 5,
};

static i2c_master_dev_handle_t display;
static uint8_t frame[OLED_PAGES][OLED_WIDTH];

/* Each number is one five-pixel row of the compact uppercase font. */
static const uint8_t font['_' - ' ' + 1][GLYPH_HEIGHT] = {
    ['!' - ' '] = {4, 4, 4, 4, 4, 0, 4},
    ['%' - ' '] = {25, 25, 2, 4, 8, 19, 19},
    ['(' - ' '] = {2, 4, 8, 8, 8, 4, 2},
    [')' - ' '] = {8, 4, 2, 2, 2, 4, 8},
    ['+' - ' '] = {0, 4, 4, 31, 4, 4, 0},
    [',' - ' '] = {0, 0, 0, 0, 0, 4, 8},
    ['-' - ' '] = {0, 0, 0, 31, 0, 0, 0},
    ['.' - ' '] = {0, 0, 0, 0, 0, 0, 4},
    ['/' - ' '] = {1, 1, 2, 4, 8, 16, 16},
    ['0' - ' '] = {14, 17, 19, 21, 25, 17, 14},
    ['1' - ' '] = {4, 12, 4, 4, 4, 4, 14},
    ['2' - ' '] = {14, 17, 1, 2, 4, 8, 31},
    ['3' - ' '] = {30, 1, 1, 14, 1, 1, 30},
    ['4' - ' '] = {2, 6, 10, 18, 31, 2, 2},
    ['5' - ' '] = {31, 16, 16, 30, 1, 1, 30},
    ['6' - ' '] = {6, 8, 16, 30, 17, 17, 14},
    ['7' - ' '] = {31, 1, 2, 4, 8, 8, 8},
    ['8' - ' '] = {14, 17, 17, 14, 17, 17, 14},
    ['9' - ' '] = {14, 17, 17, 15, 1, 2, 12},
    [':' - ' '] = {0, 0, 4, 0, 4, 0, 0},
    ['?' - ' '] = {14, 17, 1, 2, 4, 0, 4},
    ['A' - ' '] = {14, 17, 17, 31, 17, 17, 17},
    ['B' - ' '] = {30, 17, 17, 30, 17, 17, 30},
    ['C' - ' '] = {14, 17, 16, 16, 16, 17, 14},
    ['D' - ' '] = {28, 18, 17, 17, 17, 18, 28},
    ['E' - ' '] = {31, 16, 16, 30, 16, 16, 31},
    ['F' - ' '] = {31, 16, 16, 30, 16, 16, 16},
    ['G' - ' '] = {14, 17, 16, 23, 17, 17, 14},
    ['H' - ' '] = {17, 17, 17, 31, 17, 17, 17},
    ['I' - ' '] = {14, 4, 4, 4, 4, 4, 14},
    ['J' - ' '] = {7, 2, 2, 2, 18, 18, 12},
    ['K' - ' '] = {17, 18, 20, 24, 20, 18, 17},
    ['L' - ' '] = {16, 16, 16, 16, 16, 16, 31},
    ['M' - ' '] = {17, 27, 21, 21, 17, 17, 17},
    ['N' - ' '] = {17, 25, 25, 21, 19, 19, 17},
    ['O' - ' '] = {14, 17, 17, 17, 17, 17, 14},
    ['P' - ' '] = {30, 17, 17, 30, 16, 16, 16},
    ['Q' - ' '] = {14, 17, 17, 17, 21, 18, 13},
    ['R' - ' '] = {30, 17, 17, 30, 20, 18, 17},
    ['S' - ' '] = {15, 16, 16, 14, 1, 1, 30},
    ['T' - ' '] = {31, 4, 4, 4, 4, 4, 4},
    ['U' - ' '] = {17, 17, 17, 17, 17, 17, 14},
    ['V' - ' '] = {17, 17, 17, 17, 17, 10, 4},
    ['W' - ' '] = {17, 17, 17, 21, 21, 27, 17},
    ['X' - ' '] = {17, 17, 10, 4, 10, 17, 17},
    ['Y' - ' '] = {17, 17, 10, 4, 4, 4, 4},
    ['Z' - ' '] = {31, 1, 2, 4, 8, 16, 31},
    ['_' - ' '] = {0, 0, 0, 0, 0, 0, 31},
};

static esp_err_t flush_frame(i2c_master_dev_handle_t device)
{
    static const uint8_t address_window[] = {
        0x00,                         /* Command control byte */
        0x21, 0x00, OLED_WIDTH - 1,   /* Column range */
        0x22, 0x00, OLED_PAGES - 1,   /* Page range */
    };
    esp_err_t err = i2c_master_transmit(device, address_window, sizeof(address_window),
                                        OLED_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t page_packet[1 + OLED_WIDTH];
    page_packet[0] = 0x40; /* Display data control byte */
    for (size_t page = 0; page < OLED_PAGES; page++) {
        memcpy(&page_packet[1], frame[page], OLED_WIDTH);
        err = i2c_master_transmit(device, page_packet, sizeof(page_packet), OLED_TIMEOUT_MS);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static void draw_glyph(char character, int x, int y, int scale)
{
    int codepoint = toupper((unsigned char)character);
    if (codepoint < ' ' || codepoint > '_') {
        codepoint = '?';
    }
    const uint8_t *glyph = font[codepoint - ' '];
    for (int row = 0; row < GLYPH_HEIGHT; row++) {
        for (int col = 0; col < GLYPH_WIDTH; col++) {
            if (!(glyph[row] & (1U << (GLYPH_WIDTH - 1 - col)))) {
                continue;
            }
            for (int dy = 0; dy < scale; dy++) {
                int pixel_y = y + row * scale + dy;
                for (int dx = 0; dx < scale; dx++) {
                    int pixel_x = x + col * scale + dx;
                    frame[pixel_y / 8][pixel_x] |= 1U << (pixel_y % 8);
                }
            }
        }
    }
}

static void draw_centered_line_in_region(const char *text, int y, int scale,
                                         int left, int region_width)
{
    if (text == NULL || *text == '\0') {
        return;
    }

    size_t max_chars = (region_width + scale) / (GLYPH_ADVANCE * scale);
    size_t length = strnlen(text, max_chars);
    int width = ((int)length * GLYPH_ADVANCE - 1) * scale;
    int x = left + (region_width - width) / 2;
    for (size_t i = 0; i < length; i++) {
        draw_glyph(text[i], x, y, scale);
        x += GLYPH_ADVANCE * scale;
    }
}

static void draw_centered_line(const char *text, int y, int scale)
{
    draw_centered_line_in_region(text, y, scale, 0, OLED_WIDTH);
}

static void draw_checkout_line(const char *text, int y, int scale)
{
    draw_centered_line_in_region(text, y, scale, CHECKOUT_QR_WIDTH,
                                  OLED_WIDTH - CHECKOUT_QR_WIDTH);
}

static void format_distance(char *text, size_t size, float distance_cm, bool distance_valid)
{
    if (distance_valid && isfinite(distance_cm) && distance_cm >= 0.0f) {
        snprintf(text, size, "%.1f CM", (double)distance_cm);
    } else {
        snprintf(text, size, "-- CM");
    }
}

esp_err_t parking_display_init(void)
{
    if (display != NULL) {
        return ESP_OK;
    }

    const i2c_master_bus_config_t bus_config = {
        .i2c_port = -1,
        .sda_io_num = GPIO_NUM_21,
        .scl_io_num = GPIO_NUM_19,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    esp_err_t err = i2c_new_master_bus(&bus_config, &bus);
    if (err != ESP_OK) {
        return err;
    }

    uint16_t address = 0x3C;
    err = i2c_master_probe(bus, address, OLED_TIMEOUT_MS);
    if (err == ESP_ERR_NOT_FOUND) {
        address = 0x3D;
        err = i2c_master_probe(bus, address, OLED_TIMEOUT_MS);
    }
    if (err != ESP_OK) {
        i2c_del_master_bus(bus);
        return err;
    }

    const i2c_device_config_t device_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = 100000,
    };
    i2c_master_dev_handle_t device;
    err = i2c_master_bus_add_device(bus, &device_config, &device);
    if (err != ESP_OK) {
        i2c_del_master_bus(bus);
        return err;
    }

    static const uint8_t init_commands[] = {
        0x00,       /* Command control byte */
        0xAE,       /* Display off during setup */
        0xD5, 0x80, /* Display clock */
        0xA8, OLED_HEIGHT - 1,
        0xD3, 0x00, /* Display offset */
        0x40,       /* Display start line 0 */
        0x8D, 0x14, /* Enable internal charge pump */
        0x20, 0x00, /* Horizontal addressing */
        0xA1, 0xC8, /* Segment and COM remap */
        0xDA, 0x12, /* COM pin hardware configuration for 128 x 64 */
        0x81, 0x7F, /* Contrast */
        0xD9, 0xF1, /* Pre-charge period */
        0xDB, 0x20, /* VCOMH deselect level */
        0xA4, 0xA6, /* Use display RAM, normal polarity */
        0x2E,       /* Disable scrolling */
    };
    err = i2c_master_transmit(device, init_commands, sizeof(init_commands), OLED_TIMEOUT_MS);
    if (err == ESP_OK) {
        memset(frame, 0, sizeof(frame));
        err = flush_frame(device);
    }
    if (err == ESP_OK) {
        static const uint8_t display_on[] = {0x00, 0xAF};
        err = i2c_master_transmit(device, display_on, sizeof(display_on), OLED_TIMEOUT_MS);
    }
    if (err != ESP_OK) {
        i2c_master_bus_rm_device(device);
        i2c_del_master_bus(bus);
        return err;
    }

    display = device;
    return ESP_OK;
}

esp_err_t parking_display_show(const char *status, const char *detail,
                              float distance_cm, bool distance_valid)
{
    if (display == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    char distance_text[24];
    format_distance(distance_text, sizeof(distance_text), distance_cm, distance_valid);

    memset(frame, 0, sizeof(frame));
    if (status != NULL) {
        int status_scale = strnlen(status, LARGE_TEXT_LIMIT + 1) <= LARGE_TEXT_LIMIT
                           ? LARGE_TEXT_SCALE : 1;
        draw_centered_line(status, 4 + (LARGE_TEXT_SCALE - status_scale) * 3, status_scale);
    }
    for (size_t x = 8; x < OLED_WIDTH - 8; x++) {
        frame[2][x] |= 1U << 5; /* Separator at row 21 */
    }
    draw_centered_line(detail, 28, 1);
    int distance_scale = strlen(distance_text) <= LARGE_TEXT_LIMIT ? LARGE_TEXT_SCALE : 1;
    draw_centered_line(distance_text, 44, distance_scale);
    return flush_frame(display);
}

esp_err_t parking_display_checkout(const char *url, float distance_cm, bool distance_valid)
{
    if (display == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (url == NULL || *url == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t scratch[qrcodegen_BUFFER_LEN_FOR_VERSION(CHECKOUT_QR_MAX_VERSION)];
    uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(CHECKOUT_QR_MAX_VERSION)];
    if (!qrcodegen_encodeText(url, scratch, qr, qrcodegen_Ecc_LOW, qrcodegen_VERSION_MIN,
                              CHECKOUT_QR_MAX_VERSION, qrcodegen_Mask_AUTO, true)) {
        return ESP_ERR_INVALID_SIZE;
    }

    memset(frame, 0, sizeof(frame));
    for (size_t page = 0; page < OLED_PAGES; ++page) {
        memset(frame[page], 0xFF, CHECKOUT_QR_WIDTH);
    }

    const int modules = qrcodegen_getSize(qr);
    /* Versions 1 and 2 fit at 2 px per module. Version 2 has a 7 px vertical margin. */
    const int scale = modules <= 25 ? 2 : 1;
    const int left = (CHECKOUT_QR_WIDTH - modules * scale) / 2;
    const int top = (OLED_HEIGHT - modules * scale) / 2;
    for (int row = 0; row < modules; ++row) {
        for (int col = 0; col < modules; ++col) {
            if (!qrcodegen_getModule(qr, col, row)) {
                continue;
            }
            for (int dy = 0; dy < scale; ++dy) {
                const int y = top + row * scale + dy;
                const uint8_t mask = (uint8_t)~(1U << (y % 8));
                for (int dx = 0; dx < scale; ++dx) {
                    frame[y / 8][left + col * scale + dx] &= mask;
                }
            }
        }
    }

    char distance_text[24];
    format_distance(distance_text, sizeof(distance_text), distance_cm, distance_valid);
    draw_checkout_line("SCAN TO", 7, 1);
    draw_checkout_line("PAY", 20, 2);
    draw_checkout_line("TEST", 40, 1);
    draw_checkout_line(distance_text, 52, 1);
    return flush_frame(display);
}
