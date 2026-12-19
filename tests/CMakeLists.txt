add_library(digamma_test_support STATIC support/test_main.cpp)
target_include_directories(digamma_test_support PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/support")
digamma_set_warnings(digamma_test_support)

add_executable(digamma_args_test unit/args_test.cpp)
target_link_libraries(digamma_args_test PRIVATE digamma_core digamma_cli digamma_test_support)
digamma_set_warnings(digamma_args_test)

add_test(NAME unit.args COMMAND digamma_args_test)
