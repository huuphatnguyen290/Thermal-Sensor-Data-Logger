idf_component_register(
    SRCS "health_report.cpp"
    INCLUDE_DIRS "include"
    REQUIRES thermolog_shared esp_system esp_timer freertos heap)
