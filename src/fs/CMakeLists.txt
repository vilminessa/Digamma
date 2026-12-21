# Sources for filesystem access (file and directory handling).
set(DIGAMMA_FS_SOURCES)

list(APPEND DIGAMMA_FS_SOURCES path.cpp)
list(APPEND DIGAMMA_FS_SOURCES file_io.cpp)
list(APPEND DIGAMMA_FS_SOURCES walk.cpp)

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
target_compile_features(digamma_fs PRIVATE cxx_std_20)
digamma_set_warnings(digamma_fs)
