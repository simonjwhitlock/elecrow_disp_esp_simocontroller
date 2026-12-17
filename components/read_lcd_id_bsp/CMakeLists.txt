idf_component_register(
  SRCS "read_lcd_id_bsp.c"
  # driver/gpio.h lives in esp_driver_gpio in IDF v5.1+; `driver`
  # alone no longer pulls it in transitively.
  REQUIRES driver esp_driver_gpio
  INCLUDE_DIRS .)
