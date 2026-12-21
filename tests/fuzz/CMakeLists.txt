# Fuzz harnesses for the decoders.
#
# Every harness is one source exporting LLVMFuzzerTestOneInput (see
# fuzz_entry.hpp). With clang + libFuzzer each harness becomes its own fuzz
# executable; without libFuzzer (MSVC) the same sources are compiled into one
# replay driver: dgm_fuzz_replay <target> <file-or-directory>...

include(CheckCXXSourceCompiles)

set(DIGAMMA_FUZZ_SANITIZERS "fuzzer,address,undefined" CACHE STRING
    "Sanitizer set for libFuzzer targets (clang only)")

# Probe for the libFuzzer runtime instead of guessing from the compiler name:
# the probe has no main() and links only when libFuzzer provides one. Only
# clang on a non-MSVC toolchain is considered: cl.exe silently links the probe
# without a main(), so the probe cannot be trusted there. Without a successful
# probe the variable stays undefined and the replay driver is built.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT MSVC)
    set(CMAKE_REQUIRED_FLAGS "-fsanitize=fuzzer")
    check_cxx_source_compiles("
#include <cstddef>
#include <cstdint>
extern \"C\" int LLVMFuzzerTestOneInput(const std::uint8_t*, std::size_t) { return 0; }
" DIGAMMA_FUZZ_HAS_LIBFUZZER)
    unset(CMAKE_REQUIRED_FLAGS)
endif()

set(DIGAMMA_FUZZ_TARGETS
    format_reader
    dglz_decompress
    dglz2_decode
    lz_decode
    rans_frame
    uleb128
    lz_header
    media_payload
    stream)

# Entry point names for the replay driver: one binary cannot hold one
# LLVMFuzzerTestOneInput definition per harness, so each is renamed
# (fuzz_targets.cpp declares the same names).
set(DIGAMMA_FUZZ_ENTRIES
    format_reader=FuzzFormatReader
    dglz_decompress=FuzzDglzDecompress
    dglz2_decode=FuzzDglz2Decode
    lz_decode=FuzzLzDecode
    rans_frame=FuzzRansFrame
    uleb128=FuzzUleb128
    lz_header=FuzzLzHeader
    media_payload=FuzzMediaPayload
    stream=FuzzStream)

# Seed corpus: generated from real encoder output, never committed.
add_executable(dgm_fuzz_corpus corpus_gen.cpp)
target_link_libraries(dgm_fuzz_corpus PRIVATE digamma_core)
digamma_set_warnings(dgm_fuzz_corpus)

set(DIGAMMA_FUZZ_CORPUS_DIR "${CMAKE_CURRENT_BINARY_DIR}/corpus")
add_custom_command(
    OUTPUT "${DIGAMMA_FUZZ_CORPUS_DIR}/.stamp"
    COMMAND dgm_fuzz_corpus "${DIGAMMA_FUZZ_CORPUS_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E touch "${DIGAMMA_FUZZ_CORPUS_DIR}/.stamp"
    DEPENDS dgm_fuzz_corpus
    COMMENT "Writing the fuzz seed corpus")
add_custom_target(digamma_fuzz_corpus ALL DEPENDS "${DIGAMMA_FUZZ_CORPUS_DIR}/.stamp")

if(DIGAMMA_FUZZ_HAS_LIBFUZZER)
    foreach(target IN LISTS DIGAMMA_FUZZ_TARGETS)
        add_executable(fuzz_${target} fuzz_${target}.cpp)
        target_link_libraries(fuzz_${target} PRIVATE digamma_core)
        target_compile_options(fuzz_${target} PRIVATE
            "-fsanitize=${DIGAMMA_FUZZ_SANITIZERS}" -fno-omit-frame-pointer -g)
        target_link_options(fuzz_${target} PRIVATE "-fsanitize=${DIGAMMA_FUZZ_SANITIZERS}")
        digamma_set_warnings(fuzz_${target})
        # Bounded smoke run over the seed corpus; a real campaign is started by hand.
        add_test(NAME fuzz.smoke.${target}
            COMMAND fuzz_${target} "${DIGAMMA_FUZZ_CORPUS_DIR}/${target}"
                    -runs=2000 -rss_limit_mb=2048 -timeout=25)
    endforeach()
else()
    message(STATUS "libFuzzer not available: building the fuzz replay driver dgm_fuzz_replay")

    set(DIGAMMA_FUZZ_REPLAY_SOURCES fuzz_replay_main.cpp fuzz_targets.cpp)
    foreach(target IN LISTS DIGAMMA_FUZZ_TARGETS)
        list(APPEND DIGAMMA_FUZZ_REPLAY_SOURCES fuzz_${target}.cpp)
    endforeach()
    add_executable(dgm_fuzz_replay ${DIGAMMA_FUZZ_REPLAY_SOURCES})
    target_link_libraries(dgm_fuzz_replay PRIVATE digamma_core)
    digamma_set_warnings(dgm_fuzz_replay)

    foreach(pair IN LISTS DIGAMMA_FUZZ_ENTRIES)
        string(REPLACE "=" ";" fields "${pair}")
        list(GET fields 0 target)
        list(GET fields 1 entry)
        set_source_files_properties(fuzz_${target}.cpp PROPERTIES COMPILE_DEFINITIONS "FUZZ_ENTRY=${entry}")
    endforeach()

    foreach(target IN LISTS DIGAMMA_FUZZ_TARGETS)
        add_test(NAME fuzz.replay.${target}
            COMMAND dgm_fuzz_replay ${target} "${DIGAMMA_FUZZ_CORPUS_DIR}/${target}")
    endforeach()
endif()
