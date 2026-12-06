idf_component_register(
    SRCS "wifi_manager.cpp"
    INCLUDE_DIRS "include"
    REQUIRES thermolog_shared esp_wifi esp_netif esp_event esp_timer log freertos)
