add_executable(digamma_media_png2_slow png2_codec_test.cpp)
target_include_directories(digamma_media_png2_slow PRIVATE
    "${PROJECT_SOURCE_DIR}/src/core"
    "${PROJECT_SOURCE_DIR}/src/codec/media")
target_link_libraries(digamma_media_png2_slow PRIVATE digamma_core)
digamma_set_warnings(digamma_media_png2_slow)
