add_executable(digamma_rans_test
    errors_test.cpp
    golden_test.cpp
    normalize_test.cpp
    reciprocal_test.cpp
    roundtrip_test.cpp)
# digamma_codec_rans is linked explicitly: OBJECT libraries reached through the
# digamma_codec INTERFACE are not folded into digamma_core.lib.
target_link_libraries(digamma_rans_test PRIVATE digamma_core digamma_codec_rans digamma_test_support)
digamma_set_warnings(digamma_rans_test)

add_test(NAME unit.codec.rans COMMAND digamma_rans_test)
