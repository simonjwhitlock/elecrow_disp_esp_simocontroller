idf_component_register(
  SRCS "touch_bsp.c"
  # esp_driver_i2c is the component that ships driver/i2c_master.h in
  # ESP-IDF v5.1+; the umbrella `driver` component alone no longer pulls
  # in the I2C master header path.
  REQUIRES driver esp_driver_i2c esp_driver_gpio
  INCLUDE_DIRS "include")
