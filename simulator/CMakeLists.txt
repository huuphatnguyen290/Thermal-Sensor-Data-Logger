# Thermal simulator: a deterministic thermal scene, a simulated thermocouple
# driver implementing ISensorDriver, and a virtual device that runs the same
# shared acquisition, journal and replay code as the ESP32 firmware.

add_library(thermolog_sim STATIC
    src/fault_injection.cpp
    src/scene_config.cpp
    src/simulated_driver.cpp
    src/thermal_model.cpp
    src/virtual_device.cpp
)
add_library(thermolog::sim ALIAS thermolog_sim)
target_include_directories(thermolog_sim PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(thermolog_sim
    PUBLIC thermolog::shared
    PRIVATE thermolog::compiler_options)

# The virtual device app reuses the backend's Paho wrapper for MQTT.
if(THERMOLOG_BUILD_BACKEND)
    add_executable(thermolog-virtual-device apps/virtual_device_main.cpp)
    target_link_libraries(thermolog-virtual-device
        PRIVATE thermolog::sim thermolog::mqtt thermolog::compiler_options)
    install(TARGETS thermolog-virtual-device RUNTIME DESTINATION bin)
endif()
