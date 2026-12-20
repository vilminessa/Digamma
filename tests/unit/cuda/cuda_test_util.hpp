#pragma once

// Shared helpers for the CUDA unit tests. There is no GPU in every
// environment (CI), so a test prints a skip line and returns instead of
// failing when no device is visible.

#include <cstdio>
#include <vector>

#include "digamma/cuda/device.hpp"

namespace digamma::cuda::test {

inline bool has_device() {
    std::vector<DeviceInfo> devices;
    return enumerate_devices(devices) == core::ResourceError::kOk && !devices.empty();
}

inline bool require_device(const char* test_name) {
    if (has_device()) {
        return true;
    }
    std::printf("[ SKIP ] %s: no CUDA device available\n", test_name);
    return false;
}

}  // namespace digamma::cuda::test
