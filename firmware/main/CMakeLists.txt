idf_component_register(
    SRCS "app_main.cpp"
    INCLUDE_DIRS "."
    REQUIRES thermolog_shared thermolog_sim ads131m08 acquisition timing persistent_buffer
             wifi_manager mqtt_transport diagnostics nvs_flash esp_event esp_system
             esp_app_format bootloader_support esp_timer)
