# End-to-end CLI tests: each case runs the real dgm executable through the
# CMake harness in cli_test.cmake (temporary directories, no framework).

# Helper used by the checksum case: flips one BLKX checksum algorithm to a
# reserved value this build cannot verify.
add_executable(dgm_patch_checksum_alg patch_checksum_alg.cpp)
target_link_libraries(dgm_patch_checksum_alg PRIVATE digamma_core)
digamma_set_warnings(dgm_patch_checksum_alg)

set(DIGAMMA_CLI_TEST_CASES
    help
    add_list_extract
    extract_filters
    overwrite_modes
    codec_selection
    checksum_mismatch
    unsupported_checksum
    bad_archive
    missing_archive
    usage_errors
    json_documents
    utf8_names
    not_implemented
    gpu_resources
)

foreach(case IN LISTS DIGAMMA_CLI_TEST_CASES)
    add_test(NAME cli.${case}
             COMMAND ${CMAKE_COMMAND}
                     "-DDGM=$<TARGET_FILE:dgm>"
                     "-DPATCHER=$<TARGET_FILE:dgm_patch_checksum_alg>"
                     "-DCASE=${case}"
                     "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_test.cmake")
endforeach()
