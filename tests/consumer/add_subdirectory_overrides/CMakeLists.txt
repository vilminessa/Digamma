cmake_minimum_required(VERSION 3.28)
project(digamma_consumer_add_subdirectory_overrides LANGUAGES CXX)

if(NOT DEFINED DIGAMMA_SOURCE_DIR)
    message(FATAL_ERROR "DIGAMMA_SOURCE_DIR must point at the Digamma source tree")
endif()
if(NOT DEFINED DIGAMMA_EXPECTED_VERSION_STRING)
    message(FATAL_ERROR "DIGAMMA_EXPECTED_VERSION_STRING must be provided by the parent build")
endif()

# CMP0077: normal variables set by the host before add_subdirectory() must win
# over Digamma's option() defaults (docs/EMBEDDING.md, "Building for embedding").
set(DIGAMMA_BUILD_ARCHIVER ON)
set(DIGAMMA_INSTALL ON)
add_subdirectory("${DIGAMMA_SOURCE_DIR}" digamma)

foreach(host_override DIGAMMA_BUILD_ARCHIVER DIGAMMA_INSTALL)
    if(NOT ${host_override})
        message(FATAL_ERROR
            "CMP0077 override dropped: ${host_override} was ON before "
            "add_subdirectory() but is OFF afterwards")
    endif()
endforeach()
if(NOT TARGET digamma_core)
    message(FATAL_ERROR
        "DIGAMMA_BUILD_ARCHIVER=ON was accepted but digamma_core was not created")
endif()
# DIGAMMA_INSTALL=ON really applied: the package config was generated.
if(NOT EXISTS "${CMAKE_CURRENT_BINARY_DIR}/digamma/DigammaConfig.cmake")
    message(FATAL_ERROR
        "DIGAMMA_INSTALL=ON was accepted but the package config was not generated")
endif()

add_executable(consumer ../main.cpp)
target_link_libraries(consumer PRIVATE Digamma::codec)
target_compile_definitions(consumer PRIVATE
    "DIGAMMA_EXPECTED_VERSION_STRING=\"${DIGAMMA_EXPECTED_VERSION_STRING}\"")

enable_testing()
add_test(NAME consumer COMMAND consumer)
