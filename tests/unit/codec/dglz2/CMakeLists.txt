add_executable(digamma_dglz2_test
    auto_test.cpp
    backend_equivalence_test.cpp
    backend_threads_test.cpp
    errors_test.cpp
    filters_test.cpp
    lit_ctx_test.cpp
    match_finder_test.cpp
    params_test.cpp
    parser_test.cpp
    ratio_test.cpp
    reconstruct_test.cpp
    registry_test.cpp
    rep_test.cpp
    roundtrip_test.cpp
    sparse_table_test.cpp
    sweep_test.cpp)
# digamma_codec_dglz2 is linked explicitly: OBJECT libraries reached through the
# digamma_codec INTERFACE are not folded into digamma_core.lib. src/core is on
# the include path because the registry is a private header of the core layer.
target_include_directories(digamma_dglz2_test PRIVATE "${PROJECT_SOURCE_DIR}/src/core"
                                                      "${PROJECT_SOURCE_DIR}/src/codec/dglz2")
target_link_libraries(digamma_dglz2_test PRIVATE digamma_core digamma_codec_dglz2 digamma_test_support)
digamma_set_warnings(digamma_dglz2_test)

add_test(NAME unit.codec.dglz2 COMMAND digamma_dglz2_test)
