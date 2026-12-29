# Linux AArch64 numerical/graph build. This does not enable a device backend.
# Override CMAKE_C/CXX_COMPILER and CMAKE_SYSROOT for a private SDK. Set
# CMAKE_CROSSCOMPILING_EMULATOR explicitly to run tests on a different host ISA.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

# ABI checks create a single-language subproject and reload this file before
# restoring compiler information. Preserve both caller-selected paths there;
# a private SDK need not expose unversioned compiler names on the host PATH.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CMAKE_C_COMPILER CMAKE_CXX_COMPILER)
list(REMOVE_DUPLICATES CMAKE_TRY_COMPILE_PLATFORM_VARIABLES)

foreach(_aura_language C CXX)
    if(NOT CMAKE_${_aura_language}_COMPILER)
        if(_aura_language STREQUAL "C")
            find_program(CMAKE_C_COMPILER NAMES aarch64-linux-gnu-gcc REQUIRED)
        else()
            find_program(CMAKE_CXX_COMPILER NAMES aarch64-linux-gnu-g++ REQUIRED)
        endif()
    endif()
    execute_process(COMMAND "${CMAKE_${_aura_language}_COMPILER}" -dumpmachine
        RESULT_VARIABLE _aura_target_result OUTPUT_VARIABLE _aura_target
        ERROR_VARIABLE _aura_target_error OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _aura_target_result EQUAL 0 OR NOT _aura_target MATCHES "^aarch64(-[A-Za-z0-9_]+)?-linux-gnu$")
        message(FATAL_ERROR "Expected a Linux AArch64 ${_aura_language} compiler, got '${_aura_target}': ${_aura_target_error}")
    endif()
endforeach()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
