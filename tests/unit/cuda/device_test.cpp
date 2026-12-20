// Device discovery and selection.

#include <cstdint>
#include <string>
#include <vector>

#include "cuda_test_util.hpp"
#include "digamma/cuda/device.hpp"
#include "test.hpp"

using namespace digamma::core;
using namespace digamma::cuda;
using digamma::cuda::test::require_device;

TEST(cuda_enumerate_devices) {
    std::vector<DeviceInfo> devices;
    if (const ResourceError error = enumerate_devices(devices); error != ResourceError::kOk) {
        std::printf("[ SKIP ] cuda_enumerate_devices: %s\n", to_string(error));
        return;
    }
    if (devices.empty()) {
        std::printf("[ SKIP ] cuda_enumerate_devices: no CUDA device available\n");
        return;
    }

    REQUIRE_EQ(devices.front().index, 0);  // logical indices are dense from zero
    for (const DeviceInfo& device : devices) {
        REQUIRE(device.index >= 0);
        REQUIRE(!device.is_cpu());
        REQUIRE(!device.name.empty());
        REQUIRE(device.sm_count > 0);
        REQUIRE(device.max_threads_per_sm > 0);
        REQUIRE(device.compute_major >= 1);
        REQUIRE(device.total_memory_bytes > 0);
        REQUIRE(device.free_memory_bytes <= device.total_memory_bytes);
        REQUIRE(device.driver_version > 0);
        REQUIRE(device.runtime_version > 0);
    }
}

TEST(cuda_select_device_cpu) {
    ResourceLimits limits;
    limits.device = -1;
    DeviceInfo info;
    REQUIRE_EQ(select_device(limits, info), ResourceError::kOk);
    REQUIRE_EQ(info.index, -1);
    REQUIRE(info.is_cpu());
}

TEST(cuda_select_device_forced_cpu_without_fallback) {
    ResourceLimits limits;
    limits.device = -1;
    limits.allow_cpu_fallback = false;
    DeviceInfo info;
    REQUIRE_EQ(select_device(limits, info), ResourceError::kOk);
    REQUIRE(info.is_cpu());
}

TEST(cuda_select_device_explicit_and_auto) {
    if (!require_device(__func__)) {
        return;
    }

    ResourceLimits explicit_limits;
    explicit_limits.device = 0;
    DeviceInfo info;
    REQUIRE_EQ(select_device(explicit_limits, info), ResourceError::kOk);
    REQUIRE_EQ(info.index, 0);
    REQUIRE(!info.name.empty());

    DeviceInfo automatic;
    REQUIRE_EQ(select_device(ResourceLimits{}, automatic), ResourceError::kOk);
    REQUIRE(automatic.index >= 0);
    REQUIRE(!automatic.name.empty());
}

TEST(cuda_select_device_out_of_range) {
    // An explicit GPU index that does not exist is an error even when
    // allow_cpu_fallback is set: only automatic selection may fall back.
    ResourceLimits limits;
    limits.device = 999;
    limits.allow_cpu_fallback = true;
    DeviceInfo info;
    REQUIRE_EQ(select_device(limits, info), ResourceError::kNotAvailable);
}

TEST(cuda_select_device_uuid_unsupported) {
    ResourceLimits limits;
    limits.device_uuid = "GPU-1234";
    DeviceInfo info;
    REQUIRE_EQ(select_device(limits, info), ResourceError::kUnsupported);
}
