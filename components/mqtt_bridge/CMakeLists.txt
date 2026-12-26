idf_component_register(
    SRCS "mqtt_bridge.c"
    INCLUDE_DIRS "include"
    REQUIRES board_io bl0942 wifi_portal
    PRIV_REQUIRES lwip nvs_flash esp_timer
)
