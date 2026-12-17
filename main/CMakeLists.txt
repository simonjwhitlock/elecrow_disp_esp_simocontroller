idf_component_register(
    SRCS "main.c" "display_bsp.c"
    INCLUDE_DIRS "."
    REQUIRES fatfs wifi_manager esp_lcd esp_driver_i2c esp_driver_gpio driver)
