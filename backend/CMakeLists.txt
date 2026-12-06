find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)

# Core backend library: persistence, ingestion pipeline and fault detection.
# Executables link against it so the same code is exercised by unit tests.
add_library(thermolog_backend_core STATIC
    src/database/schema.cpp
    src/database/sqlite.cpp
    src/database/sqlite_repository.cpp
    src/ingestion/ingestion_pipeline.cpp
    src/util/log.cpp
)
add_library(thermolog::backend_core ALIAS thermolog_backend_core)

target_include_directories(thermolog_backend_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(thermolog_backend_core
    PUBLIC thermolog::shared SQLite::SQLite3 Threads::Threads
    PRIVATE thermolog::compiler_options)
