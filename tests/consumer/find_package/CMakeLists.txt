cmake_minimum_required(VERSION 3.28)
project(digamma_consumer_find_package LANGUAGES CXX)

if(NOT DEFINED DIGAMMA_EXPECTED_VERSION)
    message(FATAL_ERROR "DIGAMMA_EXPECTED_VERSION must be provided by the parent build")
endif()
if(NOT DEFINED DIGAMMA_EXPECTED_VERSION_STRING)
    message(FATAL_ERROR "DIGAMMA_EXPECTED_VERSION_STRING must be provided by the parent build")
endif()

# Consumes the installed package: Digamma_DIR points at the package config in
# the temporary install prefix.
find_package(Digamma ${DIGAMMA_EXPECTED_VERSION} CONFIG REQUIRED)

add_executable(consumer ../main.cpp)
target_link_libraries(consumer PRIVATE Digamma::codec)
target_compile_definitions(consumer PRIVATE
    "DIGAMMA_EXPECTED_VERSION_STRING=\"${DIGAMMA_EXPECTED_VERSION_STRING}\"")

enable_testing()
add_test(NAME consumer COMMAND consumer)
