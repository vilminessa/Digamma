add_executable(digamma_cuda_test
    buffer_test.cpp
    checksum_test.cpp
    device_test.cpp
    resources_test.cpp)
target_link_libraries(digamma_cuda_test PRIVATE digamma_core digamma_test_support)
digamma_set_warnings(digamma_cuda_test)

add_test(NAME unit.cuda COMMAND digamma_cuda_test)

# The rANS test uses the CPU codec as its reference, so it links the codec
# objects directly (same pattern as tests/unit/codec/rans).
add_executable(digamma_cuda_rans_test
    rans_encode_test.cpp
    rans_test.cpp)
target_link_libraries(digamma_cuda_rans_test PRIVATE
    digamma_core
    digamma_codec_rans
    digamma_test_support)
digamma_set_warnings(digamma_cuda_rans_test)

# Memory checking (needs a CUDA install and a GPU; the tests skip without one):
#   compute-sanitizer --tool memcheck build/<preset>/bin/digamma_cuda_rans_test.exe
add_test(NAME unit.cuda.rans COMMAND digamma_cuda_rans_test)

# The LIT rANS GPU path is checked against the CPU reference in
# src/codec/dglz2/rans_ctx.cpp; that header is private, so the source dir is on
# the include path (same pattern as tests/unit/codec/dglz2).
add_executable(digamma_cuda_rans_lit_test
    rans_encode_lit_test.cpp
    rans_decode_lit_test.cpp)
target_include_directories(digamma_cuda_rans_lit_test PRIVATE
    "${PROJECT_SOURCE_DIR}/src/codec/dglz2")
target_link_libraries(digamma_cuda_rans_lit_test PRIVATE
    digamma_core
    digamma_codec_dglz2
    digamma_codec_rans
    digamma_test_support)
digamma_set_warnings(digamma_cuda_rans_lit_test)

add_test(NAME unit.cuda.rans_lit COMMAND digamma_cuda_rans_lit_test)

# The DGLZ2 seam test uses the DGLZ2 codec as its reference and its corpus
# helpers, so that test directory is on the include path too.
add_executable(digamma_cuda_dglz2_seam_test dglz2_seam_test.cpp)
target_include_directories(digamma_cuda_dglz2_seam_test PRIVATE
    "${PROJECT_SOURCE_DIR}/tests/unit/codec/dglz2")
target_link_libraries(digamma_cuda_dglz2_seam_test PRIVATE
    digamma_core
    digamma_codec_dglz2
    digamma_test_support)
digamma_set_warnings(digamma_cuda_dglz2_seam_test)

add_test(NAME unit.cuda.dglz2_seam COMMAND digamma_cuda_dglz2_seam_test)

# Full block decode (entropy + LZ reconstruction) on the GPU.
add_executable(digamma_cuda_dglz2_block_test dglz2_block_backend_test.cpp)
target_include_directories(digamma_cuda_dglz2_block_test PRIVATE
    "${PROJECT_SOURCE_DIR}/tests/unit/codec/dglz2")
target_link_libraries(digamma_cuda_dglz2_block_test PRIVATE
    digamma_core
    digamma_codec_dglz2
    digamma_test_support)
digamma_set_warnings(digamma_cuda_dglz2_block_test)

add_test(NAME unit.cuda.dglz2_block COMMAND digamma_cuda_dglz2_block_test)

# Parallel match finder parity and throughput.
add_executable(digamma_cuda_dglz2_match_test dglz2_match_finder_test.cpp)
target_include_directories(digamma_cuda_dglz2_match_test PRIVATE
    "${PROJECT_SOURCE_DIR}/tests/unit/codec/dglz2")
target_link_libraries(digamma_cuda_dglz2_match_test PRIVATE
    digamma_core
    digamma_codec_dglz2
    digamma_test_support)
digamma_set_warnings(digamma_cuda_dglz2_match_test)

add_test(NAME unit.cuda.dglz2_match COMMAND digamma_cuda_dglz2_match_test)

# Token-level parity of the GPU DGLZ2 parser with the CPU reference.
add_executable(digamma_cuda_dglz2_parse_test dglz2_parse_test.cpp)
target_include_directories(digamma_cuda_dglz2_parse_test PRIVATE
    "${PROJECT_SOURCE_DIR}/tests/unit/codec/dglz2"
    "${PROJECT_SOURCE_DIR}/src/cuda")
target_link_libraries(digamma_cuda_dglz2_parse_test PRIVATE
    digamma_core
    digamma_codec_dglz2
    digamma_test_support)
digamma_set_warnings(digamma_cuda_dglz2_parse_test)

add_test(NAME unit.cuda.dglz2_parse COMMAND digamma_cuda_dglz2_parse_test)

# Decision kernel of the GPU parser: token and payload parity with the CPU,
# the batch call, the kDeclined fallback and kernel-only throughput.
add_executable(digamma_cuda_dglz2_decide_test dglz2_parse_decision_test.cpp)
target_include_directories(digamma_cuda_dglz2_decide_test PRIVATE
    "${PROJECT_SOURCE_DIR}/tests/unit/codec/dglz2"
    "${PROJECT_SOURCE_DIR}/src/cuda")
target_link_libraries(digamma_cuda_dglz2_decide_test PRIVATE
    digamma_core
    digamma_codec_dglz2
    digamma_test_support)
digamma_set_warnings(digamma_cuda_dglz2_decide_test)

add_test(NAME unit.cuda.dglz2_decide COMMAND digamma_cuda_dglz2_decide_test)

# GPU model building and the GPU encode path of DGLZ2.
add_executable(digamma_cuda_rans_model_test rans_model_test.cpp)
target_include_directories(digamma_cuda_rans_model_test PRIVATE
    "${PROJECT_SOURCE_DIR}/tests/unit/codec/dglz2")
target_link_libraries(digamma_cuda_rans_model_test PRIVATE
    digamma_core
    digamma_codec_dglz2
    digamma_test_support)
digamma_set_warnings(digamma_cuda_rans_model_test)

add_test(NAME unit.cuda.rans_model COMMAND digamma_cuda_rans_model_test)

# GPU decode wired into the archiver: uses the private core registry header,
# the DGLZ2 corpus helpers and the fs temp-dir helper.
add_executable(digamma_cuda_archiver_test archiver_gpu_test.cpp)
target_include_directories(digamma_cuda_archiver_test PRIVATE
    "${PROJECT_SOURCE_DIR}/src/core"
    "${PROJECT_SOURCE_DIR}/tests/unit/fs"
    "${PROJECT_SOURCE_DIR}/tests/unit/codec/dglz2")
target_link_libraries(digamma_cuda_archiver_test PRIVATE
    digamma_core
    digamma_codec_dglz2
    digamma_test_support)
digamma_set_warnings(digamma_cuda_archiver_test)

add_test(NAME unit.cuda.archiver COMMAND digamma_cuda_archiver_test)

# The DGLZ adapter test uses the codec layer as its reference.
add_executable(digamma_cuda_dglz_backend_test dglz_backend_test.cpp)
target_link_libraries(digamma_cuda_dglz_backend_test PRIVATE
    digamma_core
    digamma_codec_dglz
    digamma_test_support)
digamma_set_warnings(digamma_cuda_dglz_backend_test)

add_test(NAME unit.cuda.dglz_backend COMMAND digamma_cuda_dglz_backend_test)
