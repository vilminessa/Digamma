# DGLZ2 codec: the DGLZ v1 token model plus repeat distances and
# context-modelled literals, assembled into the block payload defined by
# docs/DGLZ2.md.
set(DIGAMMA_CODEC_DGLZ2_SOURCES
    backend.cpp
    dglz2.cpp
    filters.cpp
    match_finder.cpp
    params.cpp
    parser.cpp
    rans_ctx.cpp
    streams.cpp
    tables.cpp)

add_library(digamma_codec_dglz2 OBJECT ${DIGAMMA_CODEC_DGLZ2_SOURCES})
target_include_directories(digamma_codec_dglz2 PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_codec_dglz2)
