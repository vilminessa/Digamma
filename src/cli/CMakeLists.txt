# Command-line front end: argument parsing plus the `dgm` executable.
add_library(digamma_cli OBJECT args.cpp output.cpp)
target_include_directories(digamma_cli PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(digamma_cli PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_cli)

add_executable(dgm main.cpp)
target_link_libraries(dgm PRIVATE digamma_core digamma_cli)
digamma_set_warnings(dgm)
