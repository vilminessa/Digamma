add_library(digamma_test_support STATIC support/test_main.cpp)
target_include_directories(digamma_test_support PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/support")
digamma_set_warnings(digamma_test_support)

# Each module owns its test subdirectory so parallel work never edits the
# same CMake file.
add_subdirectory(unit)
add_subdirectory(roundtrip)
add_subdirectory(cli)
add_subdirectory(consumer)

if(DIGAMMA_BUILD_FUZZ)
    add_subdirectory(fuzz)
endif()
