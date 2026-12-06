idf_component_register(
    SRCS "time_sync.cpp"
    INCLUDE_DIRS "include"
    REQUIRES thermolog_shared esp_netif esp_timer lwip log)
