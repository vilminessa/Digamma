# The LZ unit test is hermetic: it needs the LZ OBJECT library and the test
# harness. The LEB128 codec lives in the codec layer itself
# (digamma/codec/detail/lz/varint.hpp), so no other Digamma module is linked.
add_executable(digamma_lz_test
    copy_match_test.cpp
    dist_slot_test.cpp
    lz_roundtrip_test.cpp
    lz_validation_test.cpp
    lz_vectors_test.cpp)
target_include_directories(digamma_lz_test PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(digamma_lz_test PRIVATE digamma_codec_lz digamma_test_support)
digamma_set_warnings(digamma_lz_test)

add_test(NAME unit.codec.lz COMMAND digamma_lz_test)
