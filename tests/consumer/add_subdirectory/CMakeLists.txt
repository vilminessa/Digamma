cmake_minimum_required(VERSION 3.28)
project(digamma_consumer_add_subdirectory LANGUAGES CXX)

if(NOT DEFINED DIGAMMA_SOURCE_DIR)
    message(FATAL_ERROR "DIGAMMA_SOURCE_DIR must point at the Digamma source tree")
endif()

# Embedding defaults: only the codec is built, nothing is installed and the
# test suite of the embedded project stays off. They are plain variables, so
# the project's own options (CMP0077) keep them.
set(DIGAMMA_BUILD_ARCHIVER OFF)
set(DIGAMMA_BUILD_CLI OFF)
set(DIGAMMA_BUILD_TESTS OFF)
set(DIGAMMA_INSTALL OFF)
add_subdirectory("${DIGAMMA_SOURCE_DIR}" digamma)

add_executable(consumer ../main.cpp)
target_link_libraries(consumer PRIVATE Digamma::codec)

enable_testing()
add_test(NAME consumer COMMAND consumer)
