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

TEST(cuda_resource_backend_apply_rejects_zero_budget) {
    const auto backend = make_cuda_resource_backend();

    ResourceSnapshot snapshot;
    snapshot.gpu = true;
    snapshot.device.index = 0;
    snapshot.device.name = "test device";
    snapshot.pool_budget_bytes = 0;  // zero = no VRAM, never "unlimited"

    REQUIRE_EQ(backend->apply(snapshot), ResourceError::kOutOfMemory);
    const ResourceStats stats = backend->stats();
    REQUIRE_EQ(stats.allocations, std::uint64_t{1});
    REQUIRE_EQ(stats.allocation_failures, std::uint64_t{1});
}

TEST(cuda_resource_backend_apply_cpu_snapshot_resets_gpu_fields) {
    const auto backend = make_cuda_resource_backend();

    ResourceSnapshot gpu_snapshot;
    gpu_snapshot.gpu = true;
    gpu_snapshot.device.index = 0;
    gpu_snapshot.device.name = "Fake GPU";
    gpu_snapshot.pool_budget_bytes = 1u << 20;
    gpu_snapshot.power_limit_mw = 150000;
    REQUIRE_EQ(backend->apply(gpu_snapshot), ResourceError::kOk);
    REQUIRE(backend->stats().gpu);

    // A CPU snapshot must not leave the GPU-only values behind in stats().
    const ResourceSnapshot cpu_snapshot;
    REQUIRE_EQ(backend->apply(cpu_snapshot), ResourceError::kOk);
    const ResourceStats stats = backend->stats();
    REQUIRE(!stats.gpu);
    REQUIRE(stats.device_name.empty());
    REQUIRE_EQ(stats.pool_budget_bytes, std::uint64_t{0});
    REQUIRE_EQ(stats.power_limit_mw, std::uint32_t{0});
}

TEST(cuda_resource_backend_explicit_zero_vram) {
    // resolve and apply agree on an explicit zero budget: it is a real budget
    // of zero bytes ("no VRAM") and cannot produce a usable snapshot.
    const auto backend = make_cuda_resource_backend();
    ResourceLimits limits;
    limits.vram_bytes = 0;
    ResourceSnapshot snapshot;
    REQUIRE_EQ(backend->resolve(limits, snapshot), ResourceError::kOutOfMemory);
}

TEST(cuda_resource_backend_no_vram_policy) {
    // The pure policy behind resolve(), no GPU needed.
    constexpr std::uint64_t kTotal = 8ull << 30;

    // Auto-selected device with no VRAM left after the reserve: the default
    // allow_cpu_fallback sends the work to the CPU pseudo-device.
    ResourceSnapshot snapshot;
    REQUIRE_EQ(resolve_resources(ResourceLimits{}, 0, kTotal, 0, "Fake GPU", snapshot),
               ResourceError::kOk);
    REQUIRE(!snapshot.gpu);
    REQUIRE_EQ(snapshot.device.index, -1);
    REQUIRE_EQ(snapshot.pool_budget_bytes, std::uint64_t{0});

    // An explicit --device=0 may not fall back: no VRAM is an error.
    ResourceLimits explicit_device;
    explicit_device.device = 0;
    REQUIRE_EQ(resolve_resources(explicit_device, 0, kTotal, 0, "Fake GPU", snapshot),
               ResourceError::kOutOfMemory);

    // Auto-selection with the fallback disabled also fails.
    ResourceLimits no_fallback;
    no_fallback.allow_cpu_fallback = false;
    REQUIRE_EQ(resolve_resources(no_fallback, 0, kTotal, 0, "Fake GPU", snapshot),
               ResourceError::kOutOfMemory);

    // With free VRAM the GPU is used and the budget is positive.
    REQUIRE_EQ(resolve_resources(ResourceLimits{}, kTotal, kTotal, 0, "Fake GPU", snapshot),
               ResourceError::kOk);
    REQUIRE(snapshot.gpu);
    REQUIRE(snapshot.pool_budget_bytes > 0);

    // An explicit CPU device always wins.
    ResourceLimits cpu;
    cpu.device = -1;
    REQUIRE_EQ(resolve_resources(cpu, 0, kTotal, -1, {}, snapshot), ResourceError::kOk);
    REQUIRE(!snapshot.gpu);
}
