# Portable protocol and device-logic library shared by the ESP32 firmware, the
# simulator and the backend. Must stay free of OS-specific APIs and exceptions
# so the same sources compile under ESP-IDF (see firmware/components/thermolog_shared).

add_library(thermolog_shared STATIC
    src/acquisition/deadline_scheduler.cpp
    src/acquisition/frame_assembler.cpp
    src/device/device_pipeline.cpp
    src/fault/detection_config.cpp
    src/fault/fault_state_machine.cpp
    src/fault/neighbor_drift_detector.cpp
    src/protocol/ack.cpp
    src/protocol/batch_codec.cpp
    src/protocol/crc32c.cpp
    src/protocol/enum_names.cpp
    src/protocol/frame_json.cpp
    src/protocol/identity.cpp
    src/protocol/record_codec.cpp
    src/protocol/topics.cpp
    src/sensor/adc_scaling.cpp
    src/sensor/ads131m08.cpp
    src/sensor/calibration.cpp
    src/sensor/conversion_window.cpp
    src/sensor/thermocouple.cpp
    src/sensor/validation.cpp
    src/storage/file_system.cpp
    src/storage/journal_format.cpp
    src/storage/persistent_journal.cpp
    src/storage/segment_scanner.cpp
    src/timing/clock_sync_model.cpp
    src/uplink/connection_manager.cpp
    src/uplink/replay_manager.cpp
    src/util/json.cpp
)
add_library(thermolog::shared ALIAS thermolog_shared)

target_include_directories(thermolog_shared PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(thermolog_shared PUBLIC cxx_std_17)
target_link_libraries(thermolog_shared PRIVATE thermolog::compiler_options)
