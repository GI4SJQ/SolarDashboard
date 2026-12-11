idf_component_register(
    SRCS "main.c" "display.c"
    INCLUDE_DIRS "."
    REQUIRES
        driver
        esp_event
        esp_http_client
        esp_http_server
        esp_lcd
        esp_netif
        esp_system
        esp_timer
        esp_wifi
        freertos
        json
        lwip
        nvs_flash
)
