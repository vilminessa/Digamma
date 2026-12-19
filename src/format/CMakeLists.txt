# Sources for the archive format layer (.v6 container).
set(DIGAMMA_FORMAT_SOURCES)

# Append new sources here, for example:
# list(APPEND DIGAMMA_FORMAT_SOURCES format.cpp)

if(NOT DIGAMMA_FORMAT_SOURCES)
    # Keeps the OBJECT target valid while the directory is still empty.
    set(DIGAMMA_FORMAT_PLACEHOLDER "${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp")
    file(WRITE "${DIGAMMA_FORMAT_PLACEHOLDER}" "namespace digamma::format::detail { void placeholder() {} }\n")
    list(APPEND DIGAMMA_FORMAT_SOURCES "${DIGAMMA_FORMAT_PLACEHOLDER}")
endif()

add_library(digamma_format OBJECT ${DIGAMMA_FORMAT_SOURCES})
target_include_directories(digamma_format PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_format)
