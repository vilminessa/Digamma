# The LZ unit test is hermetic: it needs the LZ OBJECT library, digamma_util
# (the LEB128 codec now lives there) and the test harness. digamma_core does not
# carry the codec OBJECT files (they sit behind the digamma_codec INTERFACE
# target) and would drag in unrelated modules, so it is linked directly here.
add_executable(digamma_lz_test
    lz_roundtrip_test.cpp
    lz_validation_test.cpp
    lz_vectors_test.cpp)
target_include_directories(digamma_lz_test PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(digamma_lz_test PRIVATE digamma_codec_lz digamma_util digamma_test_support)
digamma_set_warnings(digamma_lz_test)

add_test(NAME unit.codec.lz COMMAND digamma_lz_test)
