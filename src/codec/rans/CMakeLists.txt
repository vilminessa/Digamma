# rANS entropy layer: frequency normalization, encoder and decoder.
set(DIGAMMA_CODEC_RANS_SOURCES
    model.cpp
    codec.cpp
    serialize.cpp)

add_library(digamma_codec_rans OBJECT ${DIGAMMA_CODEC_RANS_SOURCES})
target_include_directories(digamma_codec_rans PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_codec_rans)
