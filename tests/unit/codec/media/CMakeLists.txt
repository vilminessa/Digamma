add_executable(digamma_media_test
    payload_test.cpp
    png_segment_test.cpp)
# payload.hpp is an internal header of the media codec (like the dglz2 detail
# headers): the test checks the envelope layout directly.
target_include_directories(digamma_media_test PRIVATE
    "${PROJECT_SOURCE_DIR}/src/codec/media"
    "${PROJECT_SOURCE_DIR}/src/codec/dglz2")
target_link_libraries(digamma_media_test PRIVATE digamma_codec digamma_test_support)
digamma_set_warnings(digamma_media_test)

add_test(NAME unit.codec.media COMMAND digamma_media_test)
