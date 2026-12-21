# Sources for shared utilities (strings, endian helpers, error handling).
set(DIGAMMA_UTIL_SOURCES
    byte_io.cpp
    crc32c.cpp
    hex.cpp
    varint.cpp)

# Append new sources here, for example:
# list(APPEND DIGAMMA_UTIL_SOURCES strings.cpp)

if(NOT DIGAMMA_UTIL_SOURCES)
    # Keeps the OBJECT target valid while the directory is still empty.
    set(DIGAMMA_UTIL_PLACEHOLDER "${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp")
    file(WRITE "${DIGAMMA_UTIL_PLACEHOLDER}" "namespace digamma::util::detail { void placeholder() {} }\n")
    list(APPEND DIGAMMA_UTIL_SOURCES "${DIGAMMA_UTIL_PLACEHOLDER}")
endif()

add_library(digamma_util OBJECT ${DIGAMMA_UTIL_SOURCES})
target_include_directories(digamma_util PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
target_compile_features(digamma_util PRIVATE cxx_std_20)
digamma_set_warnings(digamma_util)
