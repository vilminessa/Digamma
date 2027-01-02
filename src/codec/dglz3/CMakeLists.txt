# DGLZ3 codec skeleton: params + payload header (v3) for slot+extra distances.
set(DIGAMMA_CODEC_DGLZ3_SOURCES
    params.cpp
    streams.cpp)

add_library(digamma_codec_dglz3 OBJECT ${DIGAMMA_CODEC_DGLZ3_SOURCES})
target_include_directories(digamma_codec_dglz3 PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_codec_dglz3)
