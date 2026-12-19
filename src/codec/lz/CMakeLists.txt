# LZ layer: match finder, parser and the six token streams.
set(DIGAMMA_CODEC_LZ_SOURCES
    common.cpp
    decoder.cpp
    encoder.cpp
    header.cpp
    match_finder.cpp
    parser.cpp
    streams.cpp)

# Append new sources here, for example:
# list(APPEND DIGAMMA_CODEC_LZ_SOURCES match_finder.cpp parser.cpp)

if(NOT DIGAMMA_CODEC_LZ_SOURCES)
    # Keeps the OBJECT target valid while the directory is still empty.
    set(DIGAMMA_CODEC_LZ_PLACEHOLDER "${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp")
    file(WRITE "${DIGAMMA_CODEC_LZ_PLACEHOLDER}" "namespace digamma::codec::lz::detail { void placeholder() {} }\n")
    list(APPEND DIGAMMA_CODEC_LZ_SOURCES "${DIGAMMA_CODEC_LZ_PLACEHOLDER}")
endif()

add_library(digamma_codec_lz OBJECT ${DIGAMMA_CODEC_LZ_SOURCES})
target_include_directories(digamma_codec_lz PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_codec_lz)
