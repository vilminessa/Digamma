add_library(digamma_test_support STATIC support/test_main.cpp)
target_include_directories(digamma_test_support PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/support")
# PUBLIC, not PRIVATE: test executables that link only the support library and
# an OBJECT codec library (e.g. digamma_lz_test) must still get C++20.
target_compile_features(digamma_test_support PUBLIC cxx_std_20)
digamma_set_warnings(digamma_test_support)

# Each module owns its test subdirectory so parallel work never edits the
# same CMake file.
add_subdirectory(unit)
add_subdirectory(roundtrip)
add_subdirectory(slow)
# The CLI tests run the dgm executable, which only exists when the CLI is
# built (the root project allows tests without the CLI).
if(DIGAMMA_BUILD_CLI)
    add_subdirectory(cli)
endif()
add_subdirectory(consumer)

if(DIGAMMA_BUILD_FUZZ)
    add_subdirectory(fuzz)
endif()
