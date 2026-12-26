idf_component_register(
    SRCS "homekit_bridge.c"
    INCLUDE_DIRS "include"
    REQUIRES board_io
    PRIV_REQUIRES nvs_flash esp_event
)
