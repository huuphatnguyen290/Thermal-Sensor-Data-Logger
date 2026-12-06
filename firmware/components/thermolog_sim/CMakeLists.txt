# The simulator's thermal scene and simulated thermocouple driver, so the
# firmware can run on a bare development board (frames are flagged simulated).
set(THERMOLOG_SIM_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../simulator")

idf_component_register(
    SRCS "${THERMOLOG_SIM_ROOT}/src/thermal_model.cpp"
         "${THERMOLOG_SIM_ROOT}/src/simulated_driver.cpp"
    INCLUDE_DIRS "${THERMOLOG_SIM_ROOT}/include"
    REQUIRES thermolog_shared)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
