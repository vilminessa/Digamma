# Streaming codec API and batch decoder: boundaries, chunking determinism,
# limits, retry/sticky semantics, the differential prefix scanner, a property
# test and the workspace reuse of the batch decoder.
add_executable(digamma_stream_test
    alloc_test.cpp
    batch_test.cpp
    compress_test.cpp
    decompress_test.cpp
    prefix_test.cpp
    property_test.cpp
    workspace_test.cpp)

target_include_directories(digamma_stream_test PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    # DecodeWorkspace is an internal type (src-local header).
    "${PROJECT_SOURCE_DIR}/src/codec/dglz2")
# The codec OBJECT libraries are linked explicitly: OBJECT libraries reached
# through the digamma_codec INTERFACE are not folded into digamma_core.lib.
target_link_libraries(digamma_stream_test PRIVATE
    digamma_core
    digamma_codec_stream
    digamma_codec_dglz
    digamma_codec_dglz2
    digamma_test_support)
digamma_set_warnings(digamma_stream_test)

add_test(NAME unit.codec.stream COMMAND digamma_stream_test)
