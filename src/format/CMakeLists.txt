# Sources for the archive format layer (.v6 container).
set(DIGAMMA_FORMAT_SOURCES
    block.cpp
    byte_source.cpp
    chunk.cpp
    errors.cpp
    file_header.cpp
    footer.cpp
    metadata.cpp
    reader.cpp
    serialize.cpp
    toc.cpp
    writer.cpp)

add_library(digamma_format OBJECT ${DIGAMMA_FORMAT_SOURCES})
target_include_directories(digamma_format PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
target_compile_features(digamma_format PRIVATE cxx_std_20)
digamma_set_warnings(digamma_format)
