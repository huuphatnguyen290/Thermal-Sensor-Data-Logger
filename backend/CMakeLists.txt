find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)

# Core backend library: persistence, ingestion pipeline and fault detection.
# Executables link against it so the same code is exercised by unit tests.
add_library(thermolog_backend_core STATIC
    src/database/schema.cpp
    src/database/sqlite.cpp
    src/database/sqlite_repository.cpp
    src/fault_detection/fault_engine.cpp
    src/ingestion/ingestion_pipeline.cpp
    src/util/log.cpp
)
add_library(thermolog::backend_core ALIAS thermolog_backend_core)

target_include_directories(thermolog_backend_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(thermolog_backend_core
    PUBLIC thermolog::shared SQLite::SQLite3 Threads::Threads
    PRIVATE thermolog::compiler_options)

# Read-only monitoring API (HTTP/1.1 over POSIX sockets, no extra dependencies).
add_library(thermolog_api STATIC
    src/api/http.cpp
    src/api/http_server.cpp
    src/api/monitoring_api.cpp
    src/api/params.cpp
)
add_library(thermolog::api ALIAS thermolog_api)
target_include_directories(thermolog_api PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(thermolog_api
    PUBLIC thermolog::backend_core
    PRIVATE thermolog::compiler_options)

# MQTT transport (Eclipse Paho C, asynchronous API with TLS support). Also used
# by the simulator's virtual device.
find_package(OpenSSL REQUIRED)  # required by the paho-mqtt3as imported target
find_package(eclipse-paho-mqtt-c REQUIRED)

add_library(thermolog_mqtt STATIC
    src/mqtt/mqtt_client.cpp
)
add_library(thermolog::mqtt ALIAS thermolog_mqtt)
target_include_directories(thermolog_mqtt PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(thermolog_mqtt
    PUBLIC thermolog::backend_core eclipse-paho-mqtt-c::paho-mqtt3as
    PRIVATE thermolog::compiler_options)

add_executable(thermolog-ingest apps/ingest_main.cpp)
target_link_libraries(thermolog-ingest PRIVATE thermolog::mqtt thermolog::compiler_options)
install(TARGETS thermolog-ingest RUNTIME DESTINATION bin)

add_executable(thermolog-api apps/api_main.cpp)
target_link_libraries(thermolog-api PRIVATE thermolog::api thermolog::compiler_options)
install(TARGETS thermolog-api RUNTIME DESTINATION bin)
