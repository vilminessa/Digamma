#pragma once

// Entry point shared by both fuzz modes.
//
// Every harness ends with `extern "C" int FUZZ_ENTRY(...)`. A libFuzzer build
// keeps the default name, LLVMFuzzerTestOneInput, because that is the symbol
// libFuzzer looks for. The MSVC replay driver compiles all six harnesses into
// one binary, where six LLVMFuzzerTestOneInput definitions would collide, so
// each harness is compiled with FUZZ_ENTRY set to a unique name (see
// fuzz_targets.cpp and tests/fuzz/CMakeLists.txt).

#include <cstddef>
#include <cstdint>

#ifndef FUZZ_ENTRY
#define FUZZ_ENTRY LLVMFuzzerTestOneInput
#endif
