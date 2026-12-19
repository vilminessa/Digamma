add_executable(digamma_lz_test
    lz_roundtrip_test.cpp
    lz_validation_test.cpp
    lz_vectors_test.cpp)
target_link_libraries(digamma_lz_test PRIVATE digamma_core digamma_codec_lz digamma_test_support)
digamma_set_warnings(digamma_lz_test)

add_test(NAME unit.codec.lz COMMAND digamma_lz_test)
