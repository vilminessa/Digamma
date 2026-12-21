add_executable(digamma_resources_test resources_test.cpp)
target_link_libraries(digamma_resources_test PRIVATE digamma_core digamma_test_support)
digamma_set_warnings(digamma_resources_test)
add_test(NAME unit.core_resources COMMAND digamma_resources_test)

add_executable(digamma_error_map_test error_map_test.cpp)
target_link_libraries(digamma_error_map_test PRIVATE digamma_core digamma_test_support)
# error_map.hpp is an internal header living next to the core sources.
target_include_directories(digamma_error_map_test PRIVATE "${PROJECT_SOURCE_DIR}/src/core")
digamma_set_warnings(digamma_error_map_test)
add_test(NAME unit.core_error_map COMMAND digamma_error_map_test)

add_executable(digamma_time_test time_test.cpp)
target_link_libraries(digamma_time_test PRIVATE digamma_core digamma_test_support)
digamma_set_warnings(digamma_time_test)
add_test(NAME unit.core_time COMMAND digamma_time_test)
