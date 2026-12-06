find_package(GTest REQUIRED)
find_package(Threads REQUIRED)
include(GoogleTest)

# thermolog_add_test(<name> SOURCES <src...> LIBS <libs...> [LABELS <labels...>])
function(thermolog_add_test name)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS;LABELS" ${ARGN})
    add_executable(${name} ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE ${ARG_LIBS} GTest::gtest_main thermolog::compiler_options)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(${name} PRIVATE THERMOLOG_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    if(NOT ARG_LABELS)
        set(ARG_LABELS unit)
    endif()
    gtest_discover_tests(${name}
        PROPERTIES LABELS "${ARG_LABELS}" TIMEOUT 300
        DISCOVERY_TIMEOUT 30)
endfunction()

thermolog_add_test(protocol_tests
    SOURCES
        unit/protocol/batch_codec_test.cpp
        unit/protocol/crc32c_test.cpp
        unit/protocol/frame_json_test.cpp
        unit/protocol/record_codec_test.cpp
    LIBS thermolog::shared)

thermolog_add_test(sensor_tests
    SOURCES
        unit/sensor/adc_scaling_test.cpp
        unit/sensor/ads131m08_test.cpp
        unit/sensor/calibration_test.cpp
        unit/sensor/conversion_window_test.cpp
        unit/sensor/thermocouple_test.cpp
        unit/sensor/validation_test.cpp
    LIBS thermolog::shared)

thermolog_add_test(util_tests
    SOURCES
        unit/util/json_test.cpp
    LIBS thermolog::shared)

thermolog_add_test(acquisition_tests
    SOURCES
        unit/acquisition/deadline_scheduler_test.cpp
        unit/acquisition/frame_assembler_test.cpp
    LIBS thermolog::shared Threads::Threads)

thermolog_add_test(fault_tests
    SOURCES
        unit/fault/neighbor_drift_detector_test.cpp
    LIBS thermolog::shared)

thermolog_add_test(timing_tests
    SOURCES
        unit/timing/clock_sync_model_test.cpp
    LIBS thermolog::shared)

thermolog_add_test(storage_tests
    SOURCES
        unit/storage/journal_format_test.cpp
        unit/storage/persistent_journal_test.cpp
    LIBS thermolog::shared)

thermolog_add_test(uplink_tests
    SOURCES
        unit/uplink/connection_manager_test.cpp
        unit/uplink/replay_manager_test.cpp
    LIBS thermolog::shared)

if(THERMOLOG_BUILD_BACKEND)
    thermolog_add_test(backend_tests
        SOURCES
            unit/backend/fault_engine_test.cpp
            unit/backend/ingestion_pipeline_test.cpp
            unit/backend/sqlite_repository_test.cpp
        LIBS thermolog::backend_core)

    thermolog_add_test(api_tests
        SOURCES
            unit/api/http_server_test.cpp
            unit/api/http_test.cpp
            unit/api/monitoring_api_test.cpp
            unit/api/params_test.cpp
        LIBS thermolog::api)
endif()

thermolog_add_test(sim_tests
    SOURCES
        unit/sim/fault_injection_test.cpp
        unit/sim/scene_config_test.cpp
        unit/sim/simulated_driver_test.cpp
        unit/sim/thermal_model_test.cpp
    LIBS thermolog::sim)

if(THERMOLOG_BUILD_BACKEND)
    thermolog_add_test(sim_pipeline_tests
        SOURCES
            unit/sim/virtual_device_pipeline_test.cpp
        LIBS thermolog::sim thermolog::backend_core)
endif()

# Integration tests: real Mosquitto, thermolog-ingest and
# thermolog-virtual-device processes. Run with `ctest --preset integration`.
if(THERMOLOG_BUILD_BACKEND)
    find_program(MOSQUITTO_EXECUTABLE mosquitto PATHS /usr/sbin /usr/local/sbin)
    if(NOT MOSQUITTO_EXECUTABLE)
        set(MOSQUITTO_EXECUTABLE "/usr/sbin/mosquitto")
    endif()
    thermolog_add_test(integration_tests
        SOURCES
            integration/end_to_end_test.cpp
        LIBS thermolog::backend_core
        LABELS integration)
    target_compile_definitions(integration_tests PRIVATE
        MOSQUITTO_BIN="${MOSQUITTO_EXECUTABLE}"
        THERMOLOG_INGEST_BIN="$<TARGET_FILE:thermolog-ingest>"
        THERMOLOG_DEVICE_BIN="$<TARGET_FILE:thermolog-virtual-device>"
        THERMOLOG_API_BIN="$<TARGET_FILE:thermolog-api>")
    add_dependencies(integration_tests thermolog-ingest thermolog-virtual-device thermolog-api)
endif()
