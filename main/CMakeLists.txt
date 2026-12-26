idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash esp_event esp_netif app_update board_io bl0942 wifi_portal web_admin homekit_bridge mqtt_bridge scheduler
)
