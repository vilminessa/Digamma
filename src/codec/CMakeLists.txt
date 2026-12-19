# Sources for the compression layer (LZ + rANS codec, fast/max modes).
set(DIGAMMA_CODEC_SOURCES)

# Append new sources here, for example:
# list(APPEND DIGAMMA_CODEC_SOURCES lz.cpp rans.cpp)

if(NOT DIGAMMA_CODEC_SOURCES)
    # Keeps the OBJECT target valid while the directory is still empty.
    set(DIGAMMA_CODEC_PLACEHOLDER "${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp")
    file(WRITE "${DIGAMMA_CODEC_PLACEHOLDER}" "namespace digamma::codec::detail { void placeholder() {} }\n")
    list(APPEND DIGAMMA_CODEC_SOURCES "${DIGAMMA_CODEC_PLACEHOLDER}")
endif()

add_library(digamma_codec OBJECT ${DIGAMMA_CODEC_SOURCES})
target_include_directories(digamma_codec PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_codec)
