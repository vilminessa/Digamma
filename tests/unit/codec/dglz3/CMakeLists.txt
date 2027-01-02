add_executable(digamma_dglz3_test
    header_test.cpp
    params_test.cpp)
target_include_directories(digamma_dglz3_test PRIVATE "${PROJECT_SOURCE_DIR}/src/codec/dglz3")
target_link_libraries(digamma_dglz3_test PRIVATE digamma_core digamma_codec_dglz3 digamma_test_support)
digamma_set_warnings(digamma_dglz3_test)

add_test(NAME unit.codec.dglz3 COMMAND digamma_dglz3_test)
