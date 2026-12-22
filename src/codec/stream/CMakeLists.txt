# Streaming API of the block codecs (R6) and the batch decoder (R7): the
# prefix scanner, the stream state machines and the batch workspace.
set(DIGAMMA_CODEC_STREAM_SOURCES
    stream.cpp)

add_library(digamma_codec_stream OBJECT ${DIGAMMA_CODEC_STREAM_SOURCES})
target_include_directories(digamma_codec_stream PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/src/codec/dglz2"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_codec_stream)
