idf_component_register(SRCS "runtime.c" "native_exports.c"
                       INCLUDE_DIRS "include" "../../sdk/include"
                       PRIV_REQUIRES esp_driver_gpio esp_driver_rmt esp_driver_spi esp_driver_i2c esp_driver_ledc esp_adc
                                     esp_timer esp_system heap freertos log pthread)
