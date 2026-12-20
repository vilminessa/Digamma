add_executable(digamma_cuda_test
    buffer_test.cpp
    checksum_test.cpp
    device_test.cpp
    resources_test.cpp)
target_link_libraries(digamma_cuda_test PRIVATE digamma_core digamma_test_support)
digamma_set_warnings(digamma_cuda_test)

add_test(NAME unit.cuda COMMAND digamma_cuda_test)

# The rANS test uses the CPU codec as its reference, so it links the codec
# objects directly (same pattern as tests/unit/codec/rans).
add_executable(digamma_cuda_rans_test
    rans_encode_test.cpp
    rans_test.cpp)
target_link_libraries(digamma_cuda_rans_test PRIVATE
    digamma_core
    digamma_codec_rans
    digamma_test_support)
digamma_set_warnings(digamma_cuda_rans_test)

add_test(NAME unit.cuda.rans COMMAND digamma_cuda_rans_test)
