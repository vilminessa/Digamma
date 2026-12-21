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

# Memory checking (needs a CUDA install and a GPU; the tests skip without one):
#   compute-sanitizer --tool memcheck build/<preset>/bin/digamma_cuda_rans_test.exe
add_test(NAME unit.cuda.rans COMMAND digamma_cuda_rans_test)

# The DGLZ adapter test uses the codec layer as its reference.
add_executable(digamma_cuda_dglz_backend_test dglz_backend_test.cpp)
target_link_libraries(digamma_cuda_dglz_backend_test PRIVATE
    digamma_core
    digamma_codec_dglz
    digamma_test_support)
digamma_set_warnings(digamma_cuda_dglz_backend_test)

add_test(NAME unit.cuda.dglz_backend COMMAND digamma_cuda_dglz_backend_test)
