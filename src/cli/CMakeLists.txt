# Command-line front end: argument parsing, output helpers, the run_cli seam
# and the `dgm` executable.
add_library(digamma_cli OBJECT args.cpp output.cpp run.cpp)
target_include_directories(digamma_cli PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(digamma_cli PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
if(DIGAMMA_WITH_CUDA)
    target_compile_definitions(digamma_cli PRIVATE DIGAMMA_CUDA_ENABLED=1)
else()
    target_compile_definitions(digamma_cli PRIVATE DIGAMMA_CUDA_ENABLED=0)
endif()
target_compile_features(digamma_cli PRIVATE cxx_std_20)
digamma_set_warnings(digamma_cli)

add_executable(dgm main.cpp)
target_link_libraries(dgm PRIVATE digamma_core digamma_cli)
target_compile_features(dgm PRIVATE cxx_std_20)
if(WIN32)
    # CommandLineToArgvW lives in shell32.
    target_link_libraries(dgm PRIVATE shell32)
endif()
digamma_set_warnings(dgm)
