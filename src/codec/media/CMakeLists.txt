# Media wrapper codec (codec id 0x12): a versioned, self-describing payload
# around per-entry recipes. Recipe 0 is one DGLZ2 stream over the whole entry
# (docs/MEDIA.md).
set(DIGAMMA_CODEC_MEDIA_SOURCES
    payload.cpp
    png_segment.cpp)

add_library(digamma_codec_media OBJECT ${DIGAMMA_CODEC_MEDIA_SOURCES})
target_include_directories(digamma_codec_media PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_codec_media)
