idf_component_register(
    SRCS "mqtt_uplink.cpp"
    INCLUDE_DIRS "include"
    REQUIRES thermolog_shared mqtt log)
