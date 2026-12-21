# Codec micro-benchmarks (zone B). Registered from tests/unit/codec/CMakeLists.txt
# because the root build files are frozen; the executable is Release-only and is
# never part of a unit test binary.
#
# With a multi-config generator the target is excluded from the default build:
# the source refuses to compile without NDEBUG, so a Debug solution build would
# break. Build it explicitly:
#   cmake --build build --config Release --target digamma_codec_bench
if(CMAKE_CONFIGURATION_TYPES)
    set(DIGAMMA_BENCH_EXCLUDE_FROM_ALL EXCLUDE_FROM_ALL)
endif()

add_executable(digamma_codec_bench ${DIGAMMA_BENCH_EXCLUDE_FROM_ALL} codec_bench.cpp)
target_compile_features(digamma_codec_bench PRIVATE cxx_std_20)
# src/codec/dglz2: the internal headers dglz2.cpp uses (byte_io.hpp, rans_ctx.hpp).
# tests/unit/codec/dglz2 + tests/support: the shared deterministic corpora and
# the header-only test macros they use.
target_include_directories(digamma_codec_bench PRIVATE
    "${PROJECT_SOURCE_DIR}/src/codec/dglz2"
    "${PROJECT_SOURCE_DIR}/tests/unit/codec/dglz2"
    "${PROJECT_SOURCE_DIR}/tests/support")
target_link_libraries(digamma_codec_bench PRIVATE digamma_core digamma_codec_dglz2)
digamma_set_warnings(digamma_codec_bench)
