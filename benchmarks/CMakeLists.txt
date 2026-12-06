# Benchmarks. Each writes machine-readable results; nothing here asserts
# performance numbers.

add_executable(thermolog-fault-bench fault_detection/fault_benchmark.cpp)
target_link_libraries(thermolog-fault-bench PRIVATE thermolog::sim thermolog::compiler_options)
