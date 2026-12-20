// CUDA resource backend: enumeration, resolve and stats.

#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "cuda_test_util.hpp"
#include "digamma/cuda/resources.hpp"
#include "test.hpp"

using namespace digamma::core;
using namespace digamma::cuda;

TEST(cuda_resource_backend_enumerate) {
    const auto backend = make_cuda_resource_backend();
    REQUIRE(backend != nullptr);

    std::vector<DeviceResources> devices;
    if (const ResourceError error = backend->enumerate(devices); error != ResourceError::kOk) {
        std::printf("[ SKIP ] cuda_resource_backend_enumerate: %s\n", to_string(error));
        return;
    }
    if (devices.empty()) {
        std::printf("[ SKIP ] cuda_resource_backend_enumerate: no CUDA device available\n");
        return;
    }

    REQUIRE_EQ(devices.front().index, 0);
    REQUIRE(!devices.front().name.empty());
    REQUIRE(devices.front().total_memory_bytes > 0);
    REQUIRE(!devices.front().nvml);  // power data needs NVML, not wired up yet
}

TEST(cuda_resource_backend_resolve) {
    if (!digamma::cuda::test::require_device(__func__)) {
        return;
    }
    const auto backend = make_cuda_resource_backend();

    ResourceSnapshot snapshot;
    REQUIRE_EQ(backend->resolve(ResourceLimits{}, snapshot), ResourceError::kOk);
    REQUIRE(snapshot.gpu);
    REQUIRE(snapshot.device.index >= 0);  // auto-selection on a multi-GPU host may pick any

    REQUIRE(!snapshot.device.name.empty());
    REQUIRE(snapshot.pool_budget_bytes > 0);
    REQUIRE_EQ(snapshot.max_parallel, std::uint32_t{1});
    REQUIRE(!snapshot.power_control);

    // An explicit budget is an upper bound: it is clamped to what is free.
    ResourceLimits limited;
    limited.vram_bytes = 1u << 20;
    limited.max_parallel = 4;
    REQUIRE_EQ(backend->resolve(limited, snapshot), ResourceError::kOk);
    REQUIRE_EQ(snapshot.pool_budget_bytes, std::uint64_t{1u << 20});
    REQUIRE_EQ(snapshot.max_parallel, std::uint32_t{4});

    // An oversized budget is clamped to what fits after the reserve.
    ResourceLimits oversized;
    oversized.vram_bytes = std::numeric_limits<std::uint64_t>::max();
    REQUIRE_EQ(backend->resolve(oversized, snapshot), ResourceError::kOk);
    REQUIRE(snapshot.pool_budget_bytes > 0);
    REQUIRE(snapshot.pool_budget_bytes < oversized.vram_bytes);

    // A power request is recorded but not enforced until NVML lands.
    ResourceLimits power;
    power.power_mw = 150000;
    REQUIRE_EQ(backend->resolve(power, snapshot), ResourceError::kOk);
    REQUIRE_EQ(snapshot.power_limit_mw, std::uint32_t{150000});
    REQUIRE(!snapshot.power_control);

    // device = -1 forces the CPU pseudo-device.
    ResourceLimits cpu;
    cpu.device = -1;
    REQUIRE_EQ(backend->resolve(cpu, snapshot), ResourceError::kOk);
    REQUIRE(!snapshot.gpu);
    REQUIRE_EQ(snapshot.device.index, -1);
}

TEST(cuda_resource_backend_scope_and_stats) {
    if (!digamma::cuda::test::require_device(__func__)) {
        return;
    }
    const auto backend = make_cuda_resource_backend();
    {
        const Result<ResourceScope, ResourceError> scope =
            ResourceScope::begin(ResourceLimits{}, *backend);
        REQUIRE(scope.ok());
        REQUIRE(scope.value().snapshot().gpu);

        const ResourceStats stats = scope.value().stats();
        REQUIRE(stats.gpu);
        REQUIRE(!stats.device_name.empty());
        REQUIRE(stats.pool_budget_bytes > 0);
        REQUIRE_EQ(stats.allocations, std::uint64_t{1});
        REQUIRE_EQ(stats.allocation_failures, std::uint64_t{0});
        REQUIRE(stats.peak_used_bytes > 0);
        REQUIRE_EQ(backend->power_draw_mw(), std::uint32_t{0});
    }
    // restore() ran at scope exit and is a no-op; stats survive it.
    REQUIRE_EQ(backend->stats().allocations, std::uint64_t{1});
}
