idf_component_register(
    SRCS "scheduler.c"
    INCLUDE_DIRS "include"
    REQUIRES board_io wifi_portal
    PRIV_REQUIRES lwip esp_netif nvs_flash esp_timer
)
