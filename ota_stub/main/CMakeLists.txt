idf_component_register(
    SRCS "main.c" "ota_ui.c"
    INCLUDE_DIRS "."
    REQUIRES nvs_flash esp_wifi esp_netif esp_event esp_http_server app_update esp_lcd esp_mm esp_timer esp_driver_i2c esp_driver_gpio mbedtls
)
