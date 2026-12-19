# Sources for filesystem access (file and directory handling).
set(DIGAMMA_FS_SOURCES)

# Append new sources here, for example:
# list(APPEND DIGAMMA_FS_SOURCES file.cpp)

if(NOT DIGAMMA_FS_SOURCES)
    # Keeps the OBJECT target valid while the directory is still empty.
    set(DIGAMMA_FS_PLACEHOLDER "${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp")
    file(WRITE "${DIGAMMA_FS_PLACEHOLDER}" "namespace digamma::fs::detail { void placeholder() {} }\n")
    list(APPEND DIGAMMA_FS_SOURCES "${DIGAMMA_FS_PLACEHOLDER}")
endif()

add_library(digamma_fs OBJECT ${DIGAMMA_FS_SOURCES})
target_include_directories(digamma_fs PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_fs)
