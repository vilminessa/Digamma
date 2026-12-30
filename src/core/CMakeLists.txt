# Sources for the core layer: archive creation, reading and extraction.
set(DIGAMMA_CORE_SOURCES
    accel.cpp
    archive_extract.cpp
    archive_reader.cpp
    archive_writer.cpp
    codec_registry.cpp
    errors.cpp
    path_stat.cpp
    writer_plan.cpp
    resources.cpp)

if(NOT DIGAMMA_CORE_SOURCES)
    # Keeps the OBJECT target valid while the directory is still empty.
    set(DIGAMMA_CORE_PLACEHOLDER "${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp")
    file(WRITE "${DIGAMMA_CORE_PLACEHOLDER}" "namespace digamma::core::detail { void placeholder() {} }\n")
    list(APPEND DIGAMMA_CORE_SOURCES "${DIGAMMA_CORE_PLACEHOLDER}")
endif()

add_library(digamma_core_objects OBJECT ${DIGAMMA_CORE_SOURCES})
target_include_directories(digamma_core_objects PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}"
    "${PROJECT_SOURCE_DIR}/src/codec/media")
# State the standard per target: as a subproject the host decides
# CMAKE_CXX_STANDARD, and the archiver sources need C++20 regardless.
target_compile_features(digamma_core_objects PRIVATE cxx_std_20)
digamma_set_warnings(digamma_core_objects)
