cmake_minimum_required(VERSION 3.22)

project(thermolog
    VERSION 0.1.0
    DESCRIPTION "ESP32 thermocouple data acquisition: shared protocol, simulator and ingestion backend"
    LANGUAGES C CXX)

# The ESP32 firmware under firmware/ is an ESP-IDF project and is NOT part of
# this host build. Everything here compiles with a normal host toolchain.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(THERMOLOG_BUILD_TESTS "Build unit and integration tests" ON)
option(THERMOLOG_BUILD_BACKEND "Build the MQTT/SQLite ingestion backend" ON)
option(THERMOLOG_BUILD_BENCHMARKS "Build benchmark executables" ON)
option(THERMOLOG_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
set(THERMOLOG_SANITIZERS "" CACHE STRING
    "Semicolon-separated sanitizers to enable (e.g. address;undefined)")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(ThermologCompilerOptions)

if(THERMOLOG_BUILD_TESTS)
    enable_testing()
endif()

add_subdirectory(shared)
add_subdirectory(simulator)

if(THERMOLOG_BUILD_BACKEND)
    add_subdirectory(backend)
endif()

if(THERMOLOG_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

if(THERMOLOG_BUILD_TESTS)
    add_subdirectory(tests)
endif()
