add_executable(digamma_dglz_test
    backend_seam_test.cpp
    errors_test.cpp
    params_test.cpp
    ratio_test.cpp
    roundtrip_test.cpp
    seam_test.cpp)
# digamma_codec_dglz is linked explicitly: OBJECT libraries reached through the
# digamma_codec INTERFACE are not folded into digamma_core.lib.
target_link_libraries(digamma_dglz_test PRIVATE digamma_core digamma_codec_dglz digamma_test_support)
digamma_set_warnings(digamma_dglz_test)

add_test(NAME unit.codec.dglz COMMAND digamma_dglz_test)
