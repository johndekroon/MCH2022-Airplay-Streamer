idf_component_register(
    SRC_DIRS "mch2022" "."
    INCLUDE_DIRS "mch2022" "."
    REQUIRES esp_driver_i2c
    PRIV_REQUIRES esp_driver_gpio nvs_flash esp_driver_spi bt main display
                  esp_timer
)
