# End-to-end CLI tests: each case runs the real dgm executable through the
# CMake harness in cli_test.cmake (temporary directories, no framework).

set(DIGAMMA_CLI_TEST_CASES
    help
    add_list_extract
    extract_filters
    overwrite_modes
    checksum_mismatch
    bad_archive
    missing_archive
    usage_errors
    json_documents
    utf8_names
    not_implemented
)

foreach(case IN LISTS DIGAMMA_CLI_TEST_CASES)
    add_test(NAME cli.${case}
             COMMAND ${CMAKE_COMMAND}
                     "-DDGM=$<TARGET_FILE:dgm>"
                     "-DCASE=${case}"
                     "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_test.cmake")
endforeach()
