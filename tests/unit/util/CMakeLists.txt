add_executable(digamma_util_test
    byte_io_test.cpp
    crc32c_test.cpp
    hex_test.cpp
    varint_test.cpp)
target_link_libraries(digamma_util_test PRIVATE digamma_core digamma_test_support)
digamma_set_warnings(digamma_util_test)

add_test(NAME unit.util COMMAND digamma_util_test)
