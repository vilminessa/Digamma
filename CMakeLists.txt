cmake_minimum_required(VERSION 3.28)

project(Digamma VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(Options)
include(CudaSupport)
include(Warnings)

# Generated headers (digamma/version.hpp) live in the build tree.
set(DIGAMMA_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/digamma/version.hpp.in"
    "${DIGAMMA_GENERATED_DIR}/digamma/version.hpp"
    @ONLY)

# Capability macros (DIGAMMA_HAS_CUDA / DIGAMMA_HAS_NVML) for
# digamma/config.hpp. NVML belongs to the NVIDIA stack, so both follow the
# CUDA option; the NVML backend itself is not implemented yet.
if(DIGAMMA_WITH_CUDA)
    set(DIGAMMA_HAS_CUDA 1)
    set(DIGAMMA_HAS_NVML 1)
else()
    set(DIGAMMA_HAS_CUDA 0)
    set(DIGAMMA_HAS_NVML 0)
endif()
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/digamma/config.hpp.in"
    "${DIGAMMA_GENERATED_DIR}/digamma/config.hpp"
    @ONLY)

# Every src/* subdirectory owns its CMakeLists.txt and declares an OBJECT
# library, so separate contributors can work in parallel without touching
# the same file.
add_subdirectory(src/core)
add_subdirectory(src/format)
add_subdirectory(src/codec)
add_subdirectory(src/fs)
add_subdirectory(src/util)
if(DIGAMMA_WITH_CUDA)
    add_subdirectory(src/cuda)
endif()

# Aggregate library: the objects of every layer are collected here so the
# CLI and the tests link a single target.
add_library(digamma_core STATIC)
target_include_directories(digamma_core PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${DIGAMMA_GENERATED_DIR}>")
target_link_libraries(digamma_core PUBLIC
    digamma_core_objects
    digamma_format
    digamma_codec
    digamma_fs
    digamma_util)
if(DIGAMMA_WITH_CUDA)
    target_link_libraries(digamma_core PUBLIC digamma_cuda)
endif()

add_subdirectory(src/cli)

if(DIGAMMA_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
