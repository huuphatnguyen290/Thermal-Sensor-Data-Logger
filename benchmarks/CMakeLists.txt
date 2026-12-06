# Benchmarks. Each writes machine-readable results; nothing here asserts
# performance numbers.

add_executable(thermolog-fault-bench fault_detection/fault_benchmark.cpp)
target_link_libraries(thermolog-fault-bench PRIVATE thermolog::sim thermolog::compiler_options)

if(THERMOLOG_BUILD_BACKEND)
    add_executable(thermolog-ingest-bench ingestion/ingest_benchmark.cpp)
    target_link_libraries(thermolog-ingest-bench
        PRIVATE thermolog::backend_core thermolog::compiler_options)
endif()
