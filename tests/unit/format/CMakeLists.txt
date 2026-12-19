add_executable(digamma_format_test
    golden_test.cpp
    roundtrip_test.cpp
    negative_test.cpp
    footer_search_test.cpp
    reader_test.cpp)
target_link_libraries(digamma_format_test PRIVATE digamma_core digamma_test_support)
digamma_set_warnings(digamma_format_test)

add_test(NAME unit.format COMMAND digamma_format_test)
