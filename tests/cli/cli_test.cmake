# Shared end-to-end harness for the CLI tests. One test is registered per
# CASE; this script runs the real dgm executable in a scratch directory.
#
# Required definitions:
#   DGM        - path to dgm(.exe)
#   CASE       - scenario name
#   TEST_ROOT  - directory under which the scratch directory is created

cmake_minimum_required(VERSION 3.28)

if(NOT DEFINED DGM OR NOT DEFINED CASE OR NOT DEFINED TEST_ROOT)
    message(FATAL_ERROR "DGM, CASE and TEST_ROOT are required")
endif()

set(work "${TEST_ROOT}/${CASE}")
file(REMOVE_RECURSE "${work}")
file(MAKE_DIRECTORY "${work}")

function(fail message)
    message(FATAL_ERROR "[${CASE}] ${message}")
endfunction()

# run_dgm(<expected exit code> [args...])
# Sets last_out / last_err in the caller's scope.
function(run_dgm expected_code)
    execute_process(
        COMMAND "${DGM}" ${ARGN}
        WORKING_DIRECTORY "${work}"
        RESULT_VARIABLE code
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err)
    if(NOT code EQUAL expected_code)
        fail("dgm ${ARGN} exited with ${code}, expected ${expected_code}\nstdout: ${out}\nstderr: ${err}")
    endif()
    set(last_out "${out}" PARENT_SCOPE)
    set(last_err "${err}" PARENT_SCOPE)
endfunction()

function(expect_contains haystack needle)
    string(FIND "${haystack}" "${needle}" position)
    if(position EQUAL -1)
        fail("expected to find '${needle}' in:\n${haystack}")
    endif()
endfunction()

function(expect_file path)
    if(NOT EXISTS "${path}")
        fail("expected file '${path}' to exist")
    endif()
endfunction()

function(expect_content path expected)
    if(NOT EXISTS "${path}")
        fail("expected file '${path}' to exist")
    endif()
    file(READ "${path}" actual)
    if(NOT actual STREQUAL expected)
        fail("unexpected content of '${path}': '${actual}' (expected '${expected}')")
    endif()
endfunction()

# Overwrites one byte of a binary file with a different value. The byte is
# XORed with 0xFF, which never yields a NUL. Only implemented on Windows (via
# PowerShell), where the CLI test suite runs; callers must skip elsewhere.
function(corrupt_byte path offset)
    if(NOT WIN32)
        message(STATUS "byte corruption is only implemented on Windows, skipping")
        return()
    endif()
    set(script "${work}/corrupt.ps1")
    file(WRITE "${script}"
        "$bytes = [IO.File]::ReadAllBytes('${path}')\n"
        "$bytes[${offset}] = $bytes[${offset}] -bxor 0xFF\n"
        "[IO.File]::WriteAllBytes('${path}', $bytes)\n")
    execute_process(COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File "${script}"
                    RESULT_VARIABLE ps_code)
    if(NOT ps_code EQUAL 0)
        fail("could not corrupt '${path}' (powershell exit ${ps_code})")
    endif()
endfunction()

# --- cases ------------------------------------------------------------------

if(CASE STREQUAL "help")
    run_dgm(0 --help)
    expect_contains("${last_out}" "Usage:")
    expect_contains("${last_out}" "-mx=N")

    run_dgm(0 h)
    expect_contains("${last_out}" "Commands:")

    run_dgm(0 --version)
    expect_contains("${last_out}" "dgm ")

    run_dgm(0 i)
    expect_contains("${last_out}" "CUDA support:")

elseif(CASE STREQUAL "add_list_extract")
    file(WRITE "${work}/a.txt" "alpha\n")
    file(WRITE "${work}/b.txt" "beta\n")

    run_dgm(0 a archive.v6 a.txt b.txt)
    expect_file("${work}/archive.v6")

    run_dgm(0 l archive.v6)
    expect_contains("${last_out}" "a.txt")
    expect_contains("${last_out}" "b.txt")
    expect_contains("${last_out}" "Name")
    expect_contains("${last_out}" "2 entries")

    run_dgm(0 t archive.v6)
    expect_contains("${last_err}" "Checked 1 block")

    run_dgm(0 x archive.v6 -o extracted -y)
    expect_content("${work}/extracted/a.txt" "alpha\n")
    expect_content("${work}/extracted/b.txt" "beta\n")

    # extract-flat drops the directory part.
    run_dgm(0 e archive.v6 -o flat -y)
    expect_content("${work}/flat/a.txt" "alpha\n")

    # Parallel block decoding (-mmt) produces the same files.
    run_dgm(0 x archive.v6 -o extracted-mt -y -mmt=2)
    expect_content("${work}/extracted-mt/a.txt" "alpha\n")
    expect_content("${work}/extracted-mt/b.txt" "beta\n")

elseif(CASE STREQUAL "extract_filters")
    file(WRITE "${work}/keep.txt" "keep\n")
    file(WRITE "${work}/drop.txt" "drop\n")
    run_dgm(0 a archive.v6 keep.txt drop.txt)

    run_dgm(0 x archive.v6 -o included -y -i "keep*")
    expect_file("${work}/included/keep.txt")
    if(EXISTS "${work}/included/drop.txt")
        fail("excluded file was extracted")
    endif()

    run_dgm(0 x archive.v6 -o excluded -y -x "keep*")
    expect_file("${work}/excluded/drop.txt")
    if(EXISTS "${work}/excluded/keep.txt")
        fail("included file was extracted despite the exclude pattern")
    endif()

    # The extra operand of `l` filters the listing.
    run_dgm(0 l archive.v6 "drop*")
    expect_contains("${last_out}" "drop.txt")
    string(FIND "${last_out}" "keep.txt" position)
    if(NOT position EQUAL -1)
        fail("listing was not filtered: ${last_out}")
    endif()

elseif(CASE STREQUAL "overwrite_modes")
    file(WRITE "${work}/item.txt" "original\n")
    run_dgm(0 a archive.v6 item.txt)

    run_dgm(0 x archive.v6 -o out -y)
    expect_content("${work}/out/item.txt" "original\n")

    file(WRITE "${work}/out/item.txt" "changed\n")
    run_dgm(0 x archive.v6 -o out --overwrite=skip)
    expect_content("${work}/out/item.txt" "changed\n")

    run_dgm(0 x archive.v6 -o out -y)
    expect_content("${work}/out/item.txt" "original\n")

    run_dgm(2 x archive.v6 -o out --overwrite=none)
    expect_content("${work}/out/item.txt" "original\n")

    # Default `ask` must not hang without a terminal: usage error.
    file(WRITE "${work}/empty.txt" "")
    execute_process(
        COMMAND "${DGM}" x archive.v6 -o out
        WORKING_DIRECTORY "${work}"
        INPUT_FILE "${work}/empty.txt"
        RESULT_VARIABLE code
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err)
    if(NOT code EQUAL 3)
        fail("default ask without a terminal exited with ${code}, expected 3\nstderr: ${err}")
    endif()
    expect_contains("${err}" "overwrite")

elseif(CASE STREQUAL "codec_selection")
    # 64 KiB of a repeating pattern: compresses well, so a codec that works is
    # actually invoked instead of falling back to STORE.
    string(REPEAT "0123456789abcdef" 4096 payload)
    file(WRITE "${work}/data.txt" "${payload}")

    # Default: DGLZ2 (0x11).
    run_dgm(0 a default.v6 data.txt)
    run_dgm(0 i --json default.v6)
    string(JSON default_id GET "${last_out}" codecs 0 id)
    if(NOT default_id EQUAL 17)
        fail("expected the default DGLZ2 codec (0x11) in the TOC, got id ${default_id}")
    endif()
    string(JSON default_version GET "${last_out}" codecs 0 version)
    if(NOT default_version EQUAL 3)
        fail("expected DGLZ2 params v3 by default, got version ${default_version}")
    endif()
    run_dgm(0 t default.v6)
    run_dgm(0 x default.v6 -o out-default -y)
    expect_content("${work}/out-default/data.txt" "${payload}")

    # STORE: no codec table entry (STORE is implicit) and no compression.
    run_dgm(0 a store.v6 data.txt --codec=store)
    run_dgm(0 i --json store.v6)
    string(JSON store_codecs LENGTH "${last_out}" codecs)
    if(NOT store_codecs EQUAL 0)
        fail("expected no codec table entries with --codec=store, got ${store_codecs}")
    endif()
    string(JSON store_size GET "${last_out}" size)
    string(JSON store_compressed GET "${last_out}" compressed_size)
    if(NOT store_size EQUAL store_compressed)
        fail("--codec=store did not store blocks: ${store_compressed} of ${store_size} bytes")
    endif()

    # DGLZ2: the TOC gets its parameter block and the archive round-trips.
    run_dgm(0 a dglz2.v6 data.txt --codec=dglz2)
    run_dgm(0 i --json dglz2.v6)
    string(JSON dglz2_id GET "${last_out}" codecs 0 id)
    if(NOT dglz2_id EQUAL 17)
        fail("expected the DGLZ2 codec (0x11) in the TOC, got id ${dglz2_id}")
    endif()
    string(JSON dglz2_size GET "${last_out}" size)
    string(JSON dglz2_compressed GET "${last_out}" compressed_size)
    if(dglz2_compressed GREATER_EQUAL dglz2_size)
        fail("DGLZ2 did not compress the block: ${dglz2_compressed} of ${dglz2_size} bytes")
    endif()
    run_dgm(0 t dglz2.v6)
    run_dgm(0 x dglz2.v6 -o out -y)
    expect_content("${work}/out/data.txt" "${payload}")

    # Unknown codec: usage error with a clear message. A codec on a command
    # other than add is rejected too.
    run_dgm(3 a bad.v6 data.txt --codec=lzma)
    expect_contains("${last_err}" "unknown codec 'lzma'")
    run_dgm(3 l dglz2.v6 --codec=dglz2)
    expect_contains("${last_err}" "--codec")

elseif(CASE STREQUAL "checksum_mismatch")
    # Byte corruption goes through PowerShell, so the case only runs on
    # Windows; elsewhere it is skipped instead of failing.
    if(WIN32)
        # 16 KiB of text, stored uncompressed, then one payload byte is flipped.
        string(REPEAT "0123456789abcdef" 1024 payload)
        file(WRITE "${work}/data.txt" "${payload}")
        run_dgm(0 a -mx=0 archive.v6 data.txt)
        # First block: 4096-aligned start + 32-byte block header; offset 4144 is
        # inside the stored payload.
        corrupt_byte("${work}/archive.v6" 4144)
        run_dgm(5 t archive.v6)
    else()
        message(STATUS "checksum_mismatch: byte corruption needs PowerShell, skipping")
    endif()

elseif(CASE STREQUAL "unsupported_checksum")
    file(WRITE "${work}/data.txt" "some data to pack into a block")
    run_dgm(0 a archive.v6 data.txt)

    execute_process(COMMAND "${PATCHER}" "${work}/archive.v6" 2
                    RESULT_VARIABLE patch_code)
    if(NOT patch_code EQUAL 0)
        fail("could not patch the checksum algorithm (exit ${patch_code})")
    endif()

    # Non-strict: the block is decoded but not verified -> warning, exit 0.
    run_dgm(0 t archive.v6)
    expect_contains("${last_err}" "not verified")

    # Strict: an unsupported checksum is an error (kUnsupportedEntry -> 2).
    run_dgm(2 t archive.v6 --strict-checksums)

    run_dgm(0 x archive.v6 -o out -y)
    run_dgm(2 x archive.v6 -o strict -y --strict-checksums)

    # The container itself is still readable.
    run_dgm(0 l archive.v6)
    expect_contains("${last_out}" "data.txt")

elseif(CASE STREQUAL "bad_archive")
    file(WRITE "${work}/garbage.v6" "this is not an archive")
    run_dgm(2 t garbage.v6)
    run_dgm(2 l garbage.v6)
    expect_contains("${last_err}" "error")

elseif(CASE STREQUAL "missing_archive")
    run_dgm(2 l missing.v6)
    expect_contains("${last_err}" "error")
    run_dgm(2 x missing.v6 -o out -y)

elseif(CASE STREQUAL "usage_errors")
    run_dgm(3)
    run_dgm(3 x)
    run_dgm(3 a archive.v6)
    run_dgm(3 l archive.v6 -z)
    run_dgm(3 l archive.v6 -p)
    run_dgm(3 l archive.v6 -so)
    run_dgm(3 l archive.v6 --dry-run)
    run_dgm(3 l archive.v6 --codec=lzma)
    # Resource switches are only accepted by commands that use or display them.
    run_dgm(3 l archive.v6 --device=cpu)
    expect_contains("${last_err}" "not supported by command")
    run_dgm(3 a archive.v6 a.txt --overwrite=skip)

elseif(CASE STREQUAL "json_documents")
    file(WRITE "${work}/a.txt" "alpha\n")
    run_dgm(0 a archive.v6 a.txt)

    run_dgm(0 l --json archive.v6)
    string(JSON list_schema GET "${last_out}" schema)
    if(NOT list_schema STREQUAL "dgm.list/1")
        fail("unexpected list schema: ${list_schema}")
    endif()
    string(JSON entry_count LENGTH "${last_out}" entries)
    if(NOT entry_count EQUAL 1)
        fail("unexpected entry count: ${entry_count}")
    endif()

    run_dgm(0 i --json archive.v6)
    string(JSON info_schema GET "${last_out}" schema)
    if(NOT info_schema STREQUAL "dgm.info/1")
        fail("unexpected info schema: ${info_schema}")
    endif()
    string(JSON format_version GET "${last_out}" format_version)
    if(NOT format_version EQUAL 6)
        fail("unexpected format version: ${format_version}")
    endif()

    run_dgm(0 t --json archive.v6)
    string(JSON test_schema GET "${last_out}" schema)
    if(NOT test_schema STREQUAL "dgm.test/1")
        fail("unexpected test schema: ${test_schema}")
    endif()

    run_dgm(3 --json -z)
    string(JSON error_schema GET "${last_err}" schema)
    if(NOT error_schema STREQUAL "dgm.error/1")
        fail("unexpected error schema: ${error_schema}")
    endif()
    string(JSON error_code GET "${last_err}" code)
    if(NOT error_code STREQUAL "unknown_option")
        fail("unexpected error code: ${error_code}")
    endif()

    run_dgm(0 a --json second.v6 a.txt)
    string(JSON add_schema GET "${last_out}" schema)
    if(NOT add_schema STREQUAL "dgm.add/1")
        fail("unexpected add schema: ${add_schema}")
    endif()

    # One entry is singular in the human listing.
    run_dgm(0 l second.v6)
    expect_contains("${last_out}" "1 entry")

elseif(CASE STREQUAL "utf8_names")
    file(WRITE "${work}/файл.txt" "привет\n")
    run_dgm(0 a "архив.v6" "файл.txt")
    expect_file("${work}/архив.v6")

    run_dgm(0 t "архив.v6")

    # The JSON structure is checked instead of the captured text: the CTest
    # process decodes pipe output with the console code page, so the Cyrillic
    # name itself may come back as mojibake even though dgm wrote UTF-8.
    run_dgm(0 l --json "архив.v6")
    string(JSON entry_count LENGTH "${last_out}" entries)
    if(NOT entry_count EQUAL 1)
        fail("unexpected entry count: ${entry_count}")
    endif()

    run_dgm(0 x "архив.v6" -o "извлечено" -y)
    expect_content("${work}/извлечено/файл.txt" "привет\n")

elseif(CASE STREQUAL "not_implemented")
    file(WRITE "${work}/a.txt" "alpha\n")
    run_dgm(0 a archive.v6 a.txt)
    run_dgm(2 u archive.v6)
    expect_contains("${last_err}" "not implemented")
    run_dgm(2 d archive.v6)
    expect_contains("${last_err}" "not implemented")

elseif(CASE STREQUAL "gpu_resources")
    file(WRITE "${work}/a.txt" "alpha beta gamma\n")
    run_dgm(0 a archive.v6 a.txt)

    # The requested selection is echoed by `dgm i` (no device needed).
    run_dgm(0 i --device=0)
    expect_contains("${last_out}" "device gpu:0")
    run_dgm(0 i --device=cpu)
    expect_contains("${last_out}" "device cpu")
    run_dgm(0 i --gpu-max-memory=64M --no-cpu-fallback)
    expect_contains("${last_out}" "vram-limit 64.0 MiB")
    expect_contains("${last_out}" "cpu-fallback no")

    # The selector that was requested is echoed, even when --cpu-fallback
    # overrides the fallback bit afterwards.
    run_dgm(0 i --device=gpu --cpu-fallback)
    expect_contains("${last_out}" "device gpu, cpu-fallback yes")

    # An explicit device that does not exist is an error (independent of the
    # hardware: the index is out of range even with a GPU).
    run_dgm(2 t archive.v6 --device=1000)

    # No GPU visible and no fallback allowed: the operation fails. The
    # environment variable is read by the driver at process start, so a
    # subprocess is needed.
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env CUDA_VISIBLE_DEVICES=-1
                "${DGM}" t archive.v6 --no-cpu-fallback
        WORKING_DIRECTORY "${work}"
        RESULT_VARIABLE code
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err)
    if(NOT code EQUAL 2)
        fail("dgm t --no-cpu-fallback without a device exited with ${code}, expected 2\nstdout: ${out}\nstderr: ${err}")
    endif()

    # A tiny --gpu-max-memory keeps decoding correct (fallback or partial
    # acceleration); auto selection, so a no-device machine runs it on the CPU.
    run_dgm(0 t archive.v6 --gpu-max-memory=1)
    expect_contains("${last_err}" "Checked 1 block")

    # Default behaviour without --device: auto selection (GPU when usable,
    # CPU otherwise), and the archive still verifies.
    run_dgm(0 t archive.v6)
    expect_contains("${last_err}" "Checked 1 block")

else()
    message(FATAL_ERROR "unknown CLI test case '${CASE}'")
endif()
