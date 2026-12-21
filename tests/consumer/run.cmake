# Runs one consumer scenario: (for find_package) installs Digamma into a
# temporary prefix, configures the mini-project, builds it and runs its CTest.
#
# Parameters (all passed as -D from tests/consumer/CMakeLists.txt):
#   MODE               find_package | add_subdirectory | add_subdirectory_overrides
#   CONSUMER_DIR       tests/consumer source directory
#   DIGAMMA_SOURCE_DIR Digamma source tree (add_subdirectory modes)
#   DIGAMMA_BUILD_DIR  Digamma build tree to install from (find_package)
#   WORK_DIR           scratch directory owned by this test
#   SETTINGS_FILE      generated file with the parent's toolchain settings
#                      (CMAKE_* values, per-config flags, MSVC runtime, ...)
#   CTEST_COMMAND      ctest executable of the parent build
#   CONFIG             build configuration (may be empty for single-config)
#   GENERATOR, GENERATOR_PLATFORM, GENERATOR_TOOLSET, CXX_COMPILER, MAKE_PROGRAM
#                      toolchain of the parent build, forwarded to the consumer
#   INSTALL_LIBDIR     install libdir, used to locate the installed package
#   DIGAMMA_VERSION    major.minor version the consumer asks for
#   DIGAMMA_VERSION_STRING  full version the consumer program expects
#   BUILD_TARGET       optional target to build instead of the default one

foreach(required MODE CONSUMER_DIR WORK_DIR SETTINGS_FILE CTEST_COMMAND)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "${required} is required")
    endif()
endforeach()

# Toolchain settings collected by the parent, including per-config flags.
include("${SETTINGS_FILE}")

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

# Forward the parent's toolchain settings and flags so the consumer is built
# exactly like the host project (a C++17 host would otherwise fail on
# std::span, a different runtime library would fail to link). The values come
# from SETTINGS_FILE; per-config flags are picked for the active CONFIG.
set(forwarded_settings
    "MSVC_RUNTIME_LIBRARY=CMAKE_MSVC_RUNTIME_LIBRARY"
    "TOOLCHAIN_FILE=CMAKE_TOOLCHAIN_FILE"
    "CXX_FLAGS=CMAKE_CXX_FLAGS"
    "EXE_LINKER_FLAGS=CMAKE_EXE_LINKER_FLAGS"
    "CROSSCOMPILING_EMULATOR=CMAKE_CROSSCOMPILING_EMULATOR")
if(DEFINED CONFIG AND NOT "${CONFIG}" STREQUAL "")
    string(TOUPPER "${CONFIG}" config_upper)
    list(APPEND forwarded_settings
        "CXX_FLAGS_${config_upper}=CMAKE_CXX_FLAGS_${config_upper}"
        "EXE_LINKER_FLAGS_${config_upper}=CMAKE_EXE_LINKER_FLAGS_${config_upper}")
endif()
foreach(pair IN LISTS forwarded_settings)
    string(REPLACE "=" ";" fields "${pair}")
    list(GET fields 0 source_var)
    list(GET fields 1 target_var)
    if(DEFINED ${source_var} AND NOT "${${source_var}}" STREQUAL "")
        # Escape semicolons so a list value stays one -D argument.
        string(REPLACE ";" "\\;" value "${${source_var}}")
        list(APPEND configure_command "-D${target_var}=${value}")
    endif()
endforeach()

# The version the consumer expects comes from the parent project, not from the
# header it is about to include.
if(DEFINED DIGAMMA_VERSION AND NOT "${DIGAMMA_VERSION}" STREQUAL "")
    list(APPEND configure_command "-DDIGAMMA_EXPECTED_VERSION=${DIGAMMA_VERSION}")
endif()
if(DEFINED DIGAMMA_VERSION_STRING AND NOT "${DIGAMMA_VERSION_STRING}" STREQUAL "")
    list(APPEND configure_command "-DDIGAMMA_EXPECTED_VERSION_STRING=${DIGAMMA_VERSION_STRING}")
endif()

if(MODE STREQUAL "find_package")
    if(NOT DEFINED DIGAMMA_BUILD_DIR OR "${DIGAMMA_BUILD_DIR}" STREQUAL "")
        message(FATAL_ERROR "DIGAMMA_BUILD_DIR is required for find_package")
    endif()
    if(NOT DEFINED INSTALL_LIBDIR OR "${INSTALL_LIBDIR}" STREQUAL "")
        message(FATAL_ERROR "INSTALL_LIBDIR is required for find_package")
    endif()
    set(install_prefix "${WORK_DIR}/prefix")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" --install "${DIGAMMA_BUILD_DIR}"
                --prefix "${install_prefix}" ${config_args}
        RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "cmake --install failed (${result})")
    endif()
    # Point straight at the installed package config: a CMAKE_PREFIX_PATH
    # could pick up another Digamma installation of the machine.
    list(APPEND configure_command "-DDigamma_DIR=${install_prefix}/${INSTALL_LIBDIR}/cmake/Digamma")
elseif(MODE STREQUAL "add_subdirectory" OR MODE STREQUAL "add_subdirectory_overrides")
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

set(build_command "${CMAKE_COMMAND}" --build "${consumer_build}" ${config_args})
if(DEFINED BUILD_TARGET AND NOT "${BUILD_TARGET}" STREQUAL "")
    list(APPEND build_command --target "${BUILD_TARGET}")
endif()
execute_process(COMMAND ${build_command} RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "building the ${MODE} consumer failed (${result})")
endif()

# --no-tests=error: a consumer that registered no test at all must not pass.
set(ctest_command "${CTEST_COMMAND}" --test-dir "${consumer_build}"
                  --output-on-failure --no-tests=error)
if(DEFINED CONFIG AND NOT "${CONFIG}" STREQUAL "")
    list(APPEND ctest_command -C "${CONFIG}")
endif()
execute_process(COMMAND ${ctest_command} RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "running the ${MODE} consumer failed (${result})")
endif()

message(STATUS "consumer ${MODE}: OK")
# Keep the scratch tree (build and install prefix) for inspection only when
# the scenario failed; the failure paths above return before this point.
file(REMOVE_RECURSE "${WORK_DIR}")
