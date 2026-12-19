add_executable(digamma_fs_test
    path_test.cpp
    file_io_test.cpp
    walk_test.cpp)
target_link_libraries(digamma_fs_test PRIVATE digamma_core digamma_test_support)
digamma_set_warnings(digamma_fs_test)

add_test(NAME unit.fs COMMAND digamma_fs_test)
