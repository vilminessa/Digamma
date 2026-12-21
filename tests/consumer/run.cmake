# Runs one consumer scenario: (for find_package) installs Digamma into a
# temporary prefix, configures the mini-project, builds it and runs its CTest.
#
# Parameters (all passed as -D from tests/consumer/CMakeLists.txt):
#   MODE               find_package | add_subdirectory
#   CONSUMER_DIR       tests/consumer source directory
#   DIGAMMA_SOURCE_DIR Digamma source tree (add_subdirectory)
#   DIGAMMA_BUILD_DIR  Digamma build tree to install from (find_package)
#   WORK_DIR           scratch directory owned by this test
#   CONFIG             build configuration (may be empty for single-config)
#   GENERATOR, GENERATOR_PLATFORM, GENERATOR_TOOLSET, CXX_COMPILER, MAKE_PROGRAM
#                      toolchain of the parent build, forwarded to the consumer

foreach(required MODE CONSUMER_DIR WORK_DIR)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "${required} is required")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

set(consumer_source "${CONSUMER_DIR}/${MODE}")
if(NOT IS_DIRECTORY "${consumer_source}")
    message(FATAL_ERROR "consumer project not found: ${consumer_source}")
endif()

set(consumer_build "${WORK_DIR}/build")
set(config_args)
if(DEFINED CONFIG AND NOT "${CONFIG}" STREQUAL "")
    set(config_args --config "${CONFIG}")
endif()

set(configure_command
    "${CMAKE_COMMAND}"
    -S "${consumer_source}"
    -B "${consumer_build}")
if(DEFINED CONFIG AND NOT "${CONFIG}" STREQUAL "")
    list(APPEND configure_command "-DCMAKE_BUILD_TYPE=${CONFIG}")
endif()
if(DEFINED GENERATOR AND NOT "${GENERATOR}" STREQUAL "")
    list(APPEND configure_command -G "${GENERATOR}")
endif()
if(DEFINED GENERATOR_PLATFORM AND NOT "${GENERATOR_PLATFORM}" STREQUAL "")
    list(APPEND configure_command -A "${GENERATOR_PLATFORM}")
endif()
if(DEFINED GENERATOR_TOOLSET AND NOT "${GENERATOR_TOOLSET}" STREQUAL "")
    list(APPEND configure_command -T "${GENERATOR_TOOLSET}")
endif()
if(DEFINED CXX_COMPILER AND NOT "${CXX_COMPILER}" STREQUAL "")
    list(APPEND configure_command "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}")
endif()
if(DEFINED MAKE_PROGRAM AND NOT "${MAKE_PROGRAM}" STREQUAL "")
    list(APPEND configure_command "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()

if(MODE STREQUAL "find_package")
    if(NOT DEFINED DIGAMMA_BUILD_DIR OR "${DIGAMMA_BUILD_DIR}" STREQUAL "")
        message(FATAL_ERROR "DIGAMMA_BUILD_DIR is required for find_package")
    endif()
    set(install_prefix "${WORK_DIR}/prefix")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" --install "${DIGAMMA_BUILD_DIR}"
                --prefix "${install_prefix}" ${config_args}
        RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "cmake --install failed (${result})")
    endif()
    list(APPEND configure_command "-DCMAKE_PREFIX_PATH=${install_prefix}")
elseif(MODE STREQUAL "add_subdirectory")
    if(NOT DEFINED DIGAMMA_SOURCE_DIR OR "${DIGAMMA_SOURCE_DIR}" STREQUAL "")
        message(FATAL_ERROR "DIGAMMA_SOURCE_DIR is required for add_subdirectory")
    endif()
    list(APPEND configure_command "-DDIGAMMA_SOURCE_DIR=${DIGAMMA_SOURCE_DIR}")
else()
    message(FATAL_ERROR "unknown MODE: ${MODE}")
endif()

execute_process(COMMAND ${configure_command} RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "configuring the ${MODE} consumer failed (${result})")
endif()

execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${consumer_build}" ${config_args}
    RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "building the ${MODE} consumer failed (${result})")
endif()

find_program(CTEST_EXECUTABLE NAMES ctest REQUIRED)
set(ctest_command "${CTEST_EXECUTABLE}" --test-dir "${consumer_build}" --output-on-failure)
if(DEFINED CONFIG AND NOT "${CONFIG}" STREQUAL "")
    list(APPEND ctest_command -C "${CONFIG}")
endif()
execute_process(COMMAND ${ctest_command} RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "running the ${MODE} consumer failed (${result})")
endif()

message(STATUS "consumer ${MODE}: OK")
