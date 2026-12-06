# Project-wide compiler settings exposed as an INTERFACE target so each library
# and executable opts in explicitly with:
#   target_link_libraries(<target> PRIVATE thermolog::compiler_options)

add_library(thermolog_compiler_options INTERFACE)
add_library(thermolog::compiler_options ALIAS thermolog_compiler_options)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(thermolog_compiler_options INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -Wconversion
        -Wsign-conversion
        -Wnon-virtual-dtor
        -Wold-style-cast
        -Wcast-align
        -Wnull-dereference
        -Wdouble-promotion
        -Wformat=2)
    if(THERMOLOG_WARNINGS_AS_ERRORS)
        target_compile_options(thermolog_compiler_options INTERFACE -Werror)
    endif()
elseif(MSVC)
    target_compile_options(thermolog_compiler_options INTERFACE /W4 /permissive-)
    if(THERMOLOG_WARNINGS_AS_ERRORS)
        target_compile_options(thermolog_compiler_options INTERFACE /WX)
    endif()
endif()

if(THERMOLOG_SANITIZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "THERMOLOG_SANITIZERS requires GCC or Clang")
    endif()
    list(JOIN THERMOLOG_SANITIZERS "," _thermolog_sanitizer_list)
    message(STATUS "ThermoLog sanitizers: ${_thermolog_sanitizer_list}")
    target_compile_options(thermolog_compiler_options INTERFACE
        -fsanitize=${_thermolog_sanitizer_list}
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all)
    target_link_options(thermolog_compiler_options INTERFACE
        -fsanitize=${_thermolog_sanitizer_list})
endif()
