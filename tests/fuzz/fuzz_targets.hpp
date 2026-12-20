#pragma once

// Registry of the harnesses compiled into the MSVC replay driver.

#include <cstddef>
#include <cstdint>
#include <span>

namespace fuzz {

struct Target {
    const char* name;
    int (*entry)(const std::uint8_t*, std::size_t);
};

// Sorted by name; used by dgm_fuzz_replay <target> <file>...
std::span<const Target> targets();

}  // namespace fuzz
