idf_component_register(
    SRCS "acquisition_timer.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_gptimer esp_timer freertos)
