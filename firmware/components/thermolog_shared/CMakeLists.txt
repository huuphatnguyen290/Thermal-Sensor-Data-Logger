# Compiles the repository's portable shared library (../../../shared) for the
# target. These are the same sources the host tests exercise. (Re-run CMake
# after adding a shared source file: ESP-IDF evaluates this in script mode,
# where CONFIGURE_DEPENDS globbing is unavailable.)
set(THERMOLOG_SHARED_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../shared")
file(GLOB_RECURSE THERMOLOG_SHARED_SOURCES "${THERMOLOG_SHARED_ROOT}/src/*.cpp")

idf_component_register(
    SRCS ${THERMOLOG_SHARED_SOURCES}
    INCLUDE_DIRS "${THERMOLOG_SHARED_ROOT}/include"
    REQUIRES pthread)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
