#include "parking_checkout.h"

#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "psa/crypto.h"

#if __has_include("checkout.local.h")
#include "checkout.local.h"
#else
#define CHECKOUT_WIFI_SSID ""
#define CHECKOUT_WIFI_PASSWORD ""
#define CHECKOUT_DEVICE_ORIGIN ""
#define CHECKOUT_BROWSER_ORIGIN ""
#define CHECKOUT_KEY_BYTES { 0 }
#endif

#ifndef CHECKOUT_USB_MOCK
#define CHECKOUT_USB_MOCK 0
#endif

#define SESSION_HEX_SIZE 33
#define MAC_SIZE 32
#define MAC_HEX_SIZE (MAC_SIZE * 2 + 1)
#define CODE_SIZE 4
#define WIFI_READY BIT0
#define RETRY_MS 1000
#define HTTP_TIMEOUT_MS 2500
#define MESSAGE_SIZE 112

static const char *TAG = "checkout";
static QueueHandle_t requests;
static QueueHandle_t results;
static EventGroupHandle_t wifi_state;
static const uint8_t device_key[MAC_SIZE] = CHECKOUT_KEY_BYTES;

static void to_hex(const uint8_t *bytes, size_t length, char *hex)
{
    const char *digits = "0123456789abcdef";
    for (size_t i = 0; i < length; ++i) {
        hex[2 * i] = digits[bytes[i] >> 4];
        hex[2 * i + 1] = digits[bytes[i] & 15];
    }
    hex[2 * length] = '\0';
}

static bool parse_mac(const char *hex, uint8_t *mac)
{
    const char digits[] = "0123456789abcdef";
    if (strlen(hex) != MAC_HEX_SIZE - 1) {
        return false;
    }
    for (size_t i = 0; i < MAC_SIZE; ++i) {
        const char *high = strchr(digits, hex[2 * i]);
        const char *low = strchr(digits, hex[2 * i + 1]);
        if (!high || !low) {
            return false;
        }
        mac[i] = (uint8_t)((high - digits) * 16 + (low - digits));
    }
    return true;
}

static void random_id(char id[SESSION_HEX_SIZE])
{
    uint8_t random_bytes[(SESSION_HEX_SIZE - 1) / 2];
    esp_fill_random(random_bytes, sizeof(random_bytes));
    to_hex(random_bytes, sizeof(random_bytes), id);
}

#if CHECKOUT_USB_MOCK
static int usb_request(esp_http_client_method_t method, const char *path,
                       const char *signature, char *reply, size_t reply_size)
{
    char id[9];
    snprintf(id, sizeof(id), "%08x", (unsigned)esp_random());
    uart_flush_input(CONFIG_ESP_CONSOLE_UART_NUM);
    ESP_LOGI(TAG, "USB_CHECKOUT_REQUEST %s %s %s %s", id,
             method == HTTP_METHOD_POST ? "POST" : "GET", path, signature);

    char expected[sizeof("USB_CHECKOUT_REPLY ") + sizeof(id)];
    snprintf(expected, sizeof(expected), "USB_CHECKOUT_REPLY %s ", id);
    char line[224];
    size_t length = 0;
    const TickType_t start = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(HTTP_TIMEOUT_MS);
    TickType_t elapsed;
    while ((elapsed = xTaskGetTickCount() - start) < timeout) {
        char byte;
        if (uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, &byte, 1, timeout - elapsed) != 1) {
            break;
        }
        if (byte != '\n') {
            if (length < sizeof(line)) {
                line[length++] = byte;
            }
            continue;
        }
        if (length < sizeof(line) && !memchr(line, '\0', length)) {
            line[length] = '\0';
            if (strncmp(line, expected, strlen(expected)) == 0) {
                char *status = line + strlen(expected);
                if (strlen(status) >= 4 && strspn(status, "0123456789") == 3 && status[3] == ' ') {
                    const char *body = status + 4;
                    int code = (status[0] - '0') * 100 + (status[1] - '0') * 10 + status[2] - '0';
                    if (code != 200) {
                        return code;
                    }
                    if (*body && strlen(body) < reply_size) {
                        strcpy(reply, body);
                        return code;
                    }
                }
            }
        }
        length = 0;
    }
    return 0;
}
#endif

/* Returns the HTTP status, or 0 for a failed or incomplete exchange. */
static int request(psa_key_id_t key, esp_http_client_method_t method, const char *path,
                   const char *signed_text, char *reply, size_t reply_size)
{
    uint8_t mac[MAC_SIZE];
    size_t mac_length;
    if (psa_mac_compute(key, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                        (const uint8_t *)signed_text, strlen(signed_text), mac,
                        sizeof(mac), &mac_length) != PSA_SUCCESS || mac_length != MAC_SIZE) {
        return 0;
    }
    char signature[MAC_HEX_SIZE];
    to_hex(mac, sizeof(mac), signature);

#if CHECKOUT_USB_MOCK
    if (strncmp(CHECKOUT_DEVICE_ORIGIN, "http://", 7) == 0) {
        return usb_request(method, path, signature, reply, reply_size);
    }
#endif

    char url[sizeof(CHECKOUT_DEVICE_ORIGIN) + 88];
    int url_length = snprintf(url, sizeof(url), "%s%s", CHECKOUT_DEVICE_ORIGIN, path);
    if (url_length < 0 || (size_t)url_length >= sizeof(url)) {
        return 0;
    }
    const esp_http_client_config_t config = {
        .url = url,
        .method = method,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        return 0;
    }

    int status = 0;
    if (esp_http_client_set_header(client, "X-Device-Signature", signature) == ESP_OK &&
        esp_http_client_open(client, 0) == ESP_OK &&
        esp_http_client_fetch_headers(client) >= 0) {
        status = esp_http_client_get_status_code(client);
        if (status == 200) {
            const int length = esp_http_client_read_response(client, reply, reply_size - 1);
            if (length <= 0 || !esp_http_client_is_complete_data_received(client) ||
                memchr(reply, '\0', length) != NULL) {
                status = 0;
            } else {
                reply[length] = '\0';
            }
        }
    }
    esp_http_client_cleanup(client);
    return status;
}

/* Drop the MAC only after authenticating the complete, bounded response. */
static bool authenticate(psa_key_id_t key, char *reply)
{
    char *separator = strrchr(reply, ':');
    uint8_t mac[MAC_SIZE];
    if (!separator || !parse_mac(separator + 1, mac) ||
        psa_mac_verify(key, PSA_ALG_HMAC(PSA_ALG_SHA_256), (const uint8_t *)reply,
                       separator - reply, mac, sizeof(mac)) != PSA_SUCCESS) {
        return false;
    }
    *separator = '\0';
    return true;
}

static bool checkout_url(const char *reply, const char *session, char *url, size_t url_size)
{
    char expected[sizeof("checkout:") + SESSION_HEX_SIZE];
    int prefix_length = snprintf(expected, sizeof(expected), "checkout:%s:", session);
    if (strncmp(reply, expected, prefix_length) != 0) {
        return false;
    }
    const char *code = reply + prefix_length;
    if (strlen(code) != CODE_SIZE || strspn(code, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != CODE_SIZE) {
        return false;
    }
    int length = snprintf(url, url_size, "%s/%s", CHECKOUT_BROWSER_ORIGIN, code);
    return length > 0 && (size_t)length < url_size;
}

static void payment_task(void *arg)
{
    (void)arg;
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE | PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&attributes, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t key;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_import_key(&attributes, device_key, sizeof(device_key), &key) != PSA_SUCCESS) {
        ESP_LOGE(TAG, "Device signing key unavailable");
        vTaskDelete(NULL);
        return;
    }

    uint32_t generation = 0;
    char session[SESSION_HEX_SIZE] = "";
    bool registered = false;
    for (;;) {
        uint32_t requested;
        if (xQueueReceive(requests, &requested, generation ? pdMS_TO_TICKS(RETRY_MS) : portMAX_DELAY)
                == pdTRUE) {
            generation = requested;
            session[0] = '\0';
            registered = false;
        }
        if (!generation || (!CHECKOUT_USB_MOCK && !(xEventGroupGetBits(wifi_state) & WIFI_READY))) {
            continue;
        }
        if (!session[0]) {
            random_id(session);
        }

        parking_checkout_event_t event = { .generation = generation };
        char path[80];
        char frame[MESSAGE_SIZE];
        char reply[MESSAGE_SIZE + MAC_HEX_SIZE];
        if (!registered) {
            snprintf(path, sizeof(path), "/s/%s", session);
            snprintf(frame, sizeof(frame), "register:%s", session);
            int status = request(key, HTTP_METHOD_POST, path, frame, reply, sizeof(reply));
            if (status == 410) {
                session[0] = '\0';
            } else if (status == 200 && authenticate(key, reply) &&
                       checkout_url(reply, session, event.url, sizeof(event.url))) {
                registered = true;
                event.status = CHECKOUT_READY;
                xQueueOverwrite(results, &event);
                ESP_LOGI(TAG, "Test checkout ready at %s", event.url);
            }
            continue;
        }

        char nonce[SESSION_HEX_SIZE];
        random_id(nonce);
        snprintf(path, sizeof(path), "/s/%s?r=%s", session, nonce);
        snprintf(frame, sizeof(frame), "poll:%s:%s", session, nonce);
        if (request(key, HTTP_METHOD_GET, path, frame, reply, sizeof(reply)) != 200 ||
            !authenticate(key, reply)) {
            continue;
        }
        snprintf(frame, sizeof(frame), "paid:%s:%s", session, nonce);
        if (strcmp(reply, frame) == 0) {
            event.status = CHECKOUT_PAID;
        } else {
            snprintf(frame, sizeof(frame), "expired:%s:%s", session, nonce);
            if (strcmp(reply, frame) != 0) {
                continue;
            }
            event.status = CHECKOUT_EXPIRED;
        }
        xQueueOverwrite(results, &event);
        generation = 0;
    }
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(wifi_state, WIFI_READY);
        ESP_LOGI(TAG, "Wi-Fi connected");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(wifi_state, WIFI_READY);
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    }
}

esp_err_t parking_checkout_start(void)
{
    if (!CHECKOUT_WIFI_SSID[0] || !CHECKOUT_DEVICE_ORIGIN[0]) {
        return ESP_ERR_NOT_FOUND;
    }
#if CHECKOUT_USB_MOCK
    if (strncmp(CHECKOUT_DEVICE_ORIGIN, "http://", 7) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t uart_error = uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, 512, 0, 0, NULL, 0);
    if (uart_error != ESP_OK) {
        return uart_error;
    }
    ESP_LOGI(TAG, "Mock checkout transport: USB");
#endif
    wifi_state = xEventGroupCreate();
    requests = xQueueCreate(1, sizeof(uint32_t));
    results = xQueueCreate(1, sizeof(parking_checkout_event_t));
    if (!wifi_state || !requests || !results) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        return err;
    }
    if ((err = esp_netif_init()) != ESP_OK ||
        (err = esp_event_loop_create_default()) != ESP_OK) {
        return err;
    }
    if (!esp_netif_create_default_wifi_sta()) {
        return ESP_FAIL;
    }
    wifi_init_config_t wifi_init = WIFI_INIT_CONFIG_DEFAULT();
    if ((err = esp_wifi_init(&wifi_init)) != ESP_OK ||
        (err = esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK ||
        (err = esp_wifi_set_ps(WIFI_PS_NONE)) != ESP_OK ||
        (err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL)) != ESP_OK ||
        (err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL)) != ESP_OK) {
        return err;
    }
    wifi_config_t config = { .sta = {
        .ssid = CHECKOUT_WIFI_SSID,
        .password = CHECKOUT_WIFI_PASSWORD,
    } };
    if ((err = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK ||
        (err = esp_wifi_set_config(WIFI_IF_STA, &config)) != ESP_OK ||
        (err = esp_wifi_start()) != ESP_OK) {
        return err;
    }
    if (strncmp(CHECKOUT_DEVICE_ORIGIN, "https://", 8) == 0) {
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_init();
    }
    return xTaskCreate(payment_task, "parking_checkout", 8192, NULL, 2, NULL) == pdPASS
            ? ESP_OK : ESP_ERR_NO_MEM;
}

void parking_checkout_set_session(uint32_t generation)
{
    if (requests) {
        xQueueOverwrite(requests, &generation);
    }
}

bool parking_checkout_read(parking_checkout_event_t *event)
{
    return results && xQueueReceive(results, event, 0) == pdTRUE;
}
