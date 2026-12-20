add_executable(digamma_cuda_test
    buffer_test.cpp
    checksum_test.cpp
    device_test.cpp
    resources_test.cpp)
target_link_libraries(digamma_cuda_test PRIVATE digamma_core digamma_test_support)
digamma_set_warnings(digamma_cuda_test)

add_test(NAME unit.cuda COMMAND digamma_cuda_test)
