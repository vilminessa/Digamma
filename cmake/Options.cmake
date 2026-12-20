# Project options. Every option can also be set from the command line
# (-D<NAME>=<VALUE>) or through a preset in CMakePresets.json.

option(DIGAMMA_WITH_CUDA "Enable the optional CUDA backend" OFF)
option(DIGAMMA_BUILD_TESTS "Build the test suite" ON)
option(DIGAMMA_BUILD_FUZZ "Build the decoder fuzz harnesses (libFuzzer, or a replay driver without it)" OFF)
option(DIGAMMA_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
