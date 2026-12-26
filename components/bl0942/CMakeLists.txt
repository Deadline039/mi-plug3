idf_component_register(
    SRCS "bl0942.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_driver_uart esp_driver_gpio esp_adc esp_timer nvs_flash
)
