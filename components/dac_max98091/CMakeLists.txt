if(CONFIG_DAC_MAX98091)
    set(srcs "dac_max98091.c")
else()
    set(srcs "")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "."
    REQUIRES dac
    PRIV_REQUIRES esp_driver_i2c board_utils
)
