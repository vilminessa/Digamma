add_executable(digamma_dglz2_test
    errors_test.cpp
    lit_ctx_test.cpp
    params_test.cpp
    ratio_test.cpp
    registry_test.cpp
    rep_test.cpp
    roundtrip_test.cpp)
# digamma_codec_dglz2 is linked explicitly: OBJECT libraries reached through the
# digamma_codec INTERFACE are not folded into digamma_core.lib. The round-trip
# suite's header-only archive builder is reused for the registry tests.
target_include_directories(digamma_dglz2_test PRIVATE "${PROJECT_SOURCE_DIR}/tests/roundtrip")
target_link_libraries(digamma_dglz2_test PRIVATE digamma_core digamma_codec_dglz2 digamma_test_support)
digamma_set_warnings(digamma_dglz2_test)

add_test(NAME unit.codec.dglz2 COMMAND digamma_dglz2_test)
