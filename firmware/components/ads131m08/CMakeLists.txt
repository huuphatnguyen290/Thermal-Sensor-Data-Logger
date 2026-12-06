idf_component_register(
    SRCS "ads131m08_device.cpp" "physical_driver.cpp" "tmp117.cpp"
    INCLUDE_DIRS "include"
    REQUIRES thermolog_shared esp_driver_spi esp_driver_gpio esp_driver_i2c esp_timer freertos log)
