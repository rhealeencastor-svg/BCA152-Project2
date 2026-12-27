idf_component_register(
    SRCS "main.c" "parking_hardware.c" "parking_display.c" "parking_checkout.c" "qrcodegen.c"
    PRIV_REQUIRES esp_driver_gpio esp_driver_i2c esp_driver_ledc esp_driver_uart esp_rom esp_timer freertos log
                  esp_event esp_http_client esp_netif esp_wifi lwip mbedtls nvs_flash
)
