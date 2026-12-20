# DGLZ codec: the LZ token streams compressed with rANS, assembled into the
# block payload defined by docs/DGLZ.md.
set(DIGAMMA_CODEC_DGLZ_SOURCES
    backend.cpp
    dglz.cpp
    params.cpp)

# Append new sources here, for example:
# list(APPEND DIGAMMA_CODEC_DGLZ_SOURCES dglz.cpp)

if(NOT DIGAMMA_CODEC_DGLZ_SOURCES)
    # Keeps the OBJECT target valid while the directory is still empty.
    set(DIGAMMA_CODEC_DGLZ_PLACEHOLDER "${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp")
    file(WRITE "${DIGAMMA_CODEC_DGLZ_PLACEHOLDER}" "namespace digamma::codec::dglz::detail { void placeholder() {} }\n")
    list(APPEND DIGAMMA_CODEC_DGLZ_SOURCES "${DIGAMMA_CODEC_DGLZ_PLACEHOLDER}")
endif()

add_library(digamma_codec_dglz OBJECT ${DIGAMMA_CODEC_DGLZ_SOURCES})
target_include_directories(digamma_codec_dglz PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_codec_dglz)
