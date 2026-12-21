# Project options. Every option can also be set from the command line
# (-D<NAME>=<VALUE>) or through a preset in CMakePresets.json.
#
# The defaults are top-level defaults: when Digamma is embedded with
# add_subdirectory(), only the codec is built, nothing is installed and the
# tests are off. An embedding project can still turn any of them on.

option(DIGAMMA_WITH_CUDA "Enable the optional CUDA backend" OFF)
option(DIGAMMA_BUILD_ARCHIVER "Build the archiver layers (core, format, fs, util) and digamma_core"
       ${PROJECT_IS_TOP_LEVEL})
option(DIGAMMA_BUILD_CLI "Build the dgm command-line tool (requires DIGAMMA_BUILD_ARCHIVER)"
       ${PROJECT_IS_TOP_LEVEL})
option(DIGAMMA_BUILD_TESTS "Build the test suite" ${PROJECT_IS_TOP_LEVEL})
option(DIGAMMA_INSTALL "Generate install and CMake package export rules" ${PROJECT_IS_TOP_LEVEL})
option(DIGAMMA_BUILD_FUZZ "Build the decoder fuzz harnesses (libFuzzer, or a replay driver without it)" OFF)
option(DIGAMMA_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
