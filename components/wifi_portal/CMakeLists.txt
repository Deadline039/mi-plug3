idf_component_register(
    SRCS "wifi_portal.c"
    INCLUDE_DIRS "include"
    REQUIRES board_io
    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash lwip esp_timer
)
