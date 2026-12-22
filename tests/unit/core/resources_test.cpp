// Resource-limit layer: validation, the CPU backend and ResourceScope RAII.

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "digamma/config.hpp"
#include "digamma/core/resources.hpp"
#include "test.hpp"

using namespace digamma::core;

namespace {

// Scriptable backend: records calls and simulates failures.
class FakeBackend final : public ResourceBackend {
public:
    ResourceError enumerate(std::vector<DeviceResources>& out) override {
        out = devices;
        return enumerate_error;
    }

    ResourceError resolve(const ResourceLimits& limits, ResourceSnapshot& out) override {
        ++resolve_calls;
        if (resolve_error != ResourceError::kOk) {
            return resolve_error;
        }
        out = snapshot;
        out.requested = limits;
        return ResourceError::kOk;
    }

    ResourceError apply(const ResourceSnapshot&) override {
        ++apply_calls;
        return apply_error;
    }

    void restore() noexcept override { ++restore_calls; }
    std::uint32_t power_draw_mw() const noexcept override { return 0; }

    ResourceStats stats() const override { return stats_value; }

    ResourceError enumerate_error = ResourceError::kOk;
    ResourceError resolve_error = ResourceError::kOk;
    ResourceError apply_error = ResourceError::kOk;
    std::vector<DeviceResources> devices;
    ResourceSnapshot snapshot;
    ResourceStats stats_value;
    int resolve_calls = 0;
    int apply_calls = 0;
    int restore_calls = 0;
};

}  // namespace

TEST(config_header_is_generated) {
    REQUIRE((DIGAMMA_HAS_CUDA == 0 || DIGAMMA_HAS_CUDA == 1));
    REQUIRE((DIGAMMA_HAS_NVML == 0 || DIGAMMA_HAS_NVML == 1));
}

TEST(resources_error_strings) {
    for (int value = 0; value <= 6; ++value) {
        REQUIRE(to_string(static_cast<ResourceError>(value)) != nullptr);
    }
    REQUIRE_EQ(std::string(to_string(ResourceError::kOutOfMemory)), std::string("out of memory"));
}

TEST(resources_validate_matrix) {
    REQUIRE_EQ(validate(ResourceLimits{}), ResourceError::kOk);

    ResourceLimits limits;
    limits.vram_bytes = 0;
    REQUIRE_EQ(validate(limits), ResourceError::kInvalidArgument);

    limits = {};
    limits.power_mw = 0;
    REQUIRE_EQ(validate(limits), ResourceError::kInvalidArgument);

    limits = {};
    limits.max_parallel = 0;
    REQUIRE_EQ(validate(limits), ResourceError::kInvalidArgument);

    limits = {};
    limits.device = -2;  // only -1 is a valid explicit value
    REQUIRE_EQ(validate(limits), ResourceError::kInvalidArgument);

    limits = {};
    limits.device = -1;  // force CPU
    REQUIRE_EQ(validate(limits), ResourceError::kOk);

    limits = {};
    limits.device = 3;
    REQUIRE_EQ(validate(limits), ResourceError::kOk);

    limits = {};
    limits.device_uuid = "";
    REQUIRE_EQ(validate(limits), ResourceError::kInvalidArgument);

    limits = {};
    limits.device_uuid = "GPU-1234";
    REQUIRE_EQ(validate(limits), ResourceError::kOk);

    limits = {};
    limits.device = 0;
    limits.device_uuid = "GPU-1234";  // two selectors at once
    REQUIRE_EQ(validate(limits), ResourceError::kInvalidArgument);

    limits = {};
    limits.device = -1;
    limits.device_uuid = "GPU-1234";
    REQUIRE_EQ(validate(limits), ResourceError::kInvalidArgument);

    limits = {};
    limits.vram_bytes = 1;
    limits.power_mw = 500;
    limits.max_parallel = 4;
    limits.enforce_power = true;
    REQUIRE_EQ(validate(limits), ResourceError::kOk);
}

#if !DIGAMMA_HAS_CUDA
TEST(resources_null_backend_without_cuda) {
    const std::unique_ptr<ResourceBackend> backend = make_resource_backend();
    REQUIRE(backend != nullptr);

    std::vector<DeviceResources> devices;
    REQUIRE_EQ(backend->enumerate(devices), ResourceError::kOk);
    REQUIRE(devices.empty());

    ResourceSnapshot snapshot;
    REQUIRE_EQ(backend->resolve(ResourceLimits{}, snapshot), ResourceError::kOk);
    REQUIRE(!snapshot.gpu);
    REQUIRE_EQ(snapshot.max_parallel, std::uint32_t{1});
    REQUIRE_EQ(snapshot.power_limit_mw, std::uint32_t{0});
    REQUIRE(!snapshot.power_control);

    ResourceLimits parallel;
    parallel.max_parallel = 6;
    REQUIRE_EQ(backend->resolve(parallel, snapshot), ResourceError::kOk);
    REQUIRE_EQ(snapshot.max_parallel, std::uint32_t{6});

    ResourceLimits explicit_gpu;
    explicit_gpu.device = 0;
    REQUIRE_EQ(backend->resolve(explicit_gpu, snapshot), ResourceError::kNotAvailable);

    ResourceLimits by_uuid;
    by_uuid.device_uuid = "GPU-1234";
    REQUIRE_EQ(backend->resolve(by_uuid, snapshot), ResourceError::kNotAvailable);

    ResourceLimits no_fallback;
    no_fallback.allow_cpu_fallback = false;
    REQUIRE_EQ(backend->resolve(no_fallback, snapshot), ResourceError::kNotAvailable);

    ResourceLimits forced_cpu;
    forced_cpu.device = -1;
    forced_cpu.allow_cpu_fallback = false;
    REQUIRE_EQ(backend->resolve(forced_cpu, snapshot), ResourceError::kOk);
    REQUIRE(!snapshot.gpu);

    REQUIRE_EQ(backend->apply(snapshot), ResourceError::kOk);
    backend->restore();
    REQUIRE_EQ(backend->power_draw_mw(), std::uint32_t{0});
    const ResourceStats stats = backend->stats();
    REQUIRE(!stats.gpu);
    REQUIRE_EQ(stats.allocations, std::uint64_t{0});
}
#else
// With CUDA enabled the factory must hand out the CUDA backend. Tests skip
// when no GPU is visible (CI), e.g. under CUDA_VISIBLE_DEVICES=-1.
TEST(resources_factory_uses_cuda_backend) {
    const std::unique_ptr<ResourceBackend> backend = make_resource_backend();
    REQUIRE(backend != nullptr);

    std::vector<DeviceResources> devices;
    if (backend->enumerate(devices) != ResourceError::kOk || devices.empty()) {
        std::printf("[ SKIP ] resources_factory_uses_cuda_backend: no CUDA device visible\n");
        return;
    }
    REQUIRE_EQ(devices.front().index, 0);
    REQUIRE(!devices.front().name.empty());
    REQUIRE(devices.front().total_memory_bytes > 0);
    std::printf("[ INFO ] CUDA device: %s\n", devices.front().name.c_str());

    ResourceSnapshot snapshot;
    REQUIRE_EQ(backend->resolve(ResourceLimits{}, snapshot), ResourceError::kOk);
    // Auto selection may legally fall back to the CPU (busy or unusable GPU);
    // gpu and device.index must agree either way.
    REQUIRE_EQ(snapshot.gpu, snapshot.device.index >= 0);
    if (snapshot.gpu) {
        REQUIRE(snapshot.pool_budget_bytes > 0);
    } else {
        std::printf("[ SKIP ] resources_factory_uses_cuda_backend: auto selection resolved to the CPU\n");
    }

    ResourceLimits forced_cpu;
    forced_cpu.device = -1;
    REQUIRE_EQ(backend->resolve(forced_cpu, snapshot), ResourceError::kOk);
    REQUIRE(!snapshot.gpu);
    REQUIRE_EQ(snapshot.device.index, -1);
}
#endif

TEST(resource_scope_applies_and_restores_once) {
    FakeBackend backend;
    {
        const Result<ResourceScope, ResourceError> scope =
            ResourceScope::begin(ResourceLimits{}, backend);
        REQUIRE(scope.ok());
        REQUIRE_EQ(backend.apply_calls, 1);
        REQUIRE_EQ(backend.restore_calls, 0);
    }
    REQUIRE_EQ(backend.restore_calls, 1);  // exactly once at scope exit
    REQUIRE_EQ(backend.apply_calls, 1);

    // Early return from a helper keeps the same guarantee.
    const auto early_return = [&]() -> Result<void> {
        const Result<ResourceScope, ResourceError> scope =
            ResourceScope::begin(ResourceLimits{}, backend);
        if (!scope.ok()) {
            return CoreError::kInvalidArgument;
        }
        return {};
    };
    backend.restore_calls = 0;
    REQUIRE(early_return().ok());
    REQUIRE_EQ(backend.restore_calls, 1);
    REQUIRE_EQ(backend.apply_calls, 2);
}

TEST(resource_scope_move_semantics) {
    FakeBackend backend;
    {
        Result<ResourceScope, ResourceError> first = ResourceScope::begin(ResourceLimits{}, backend);
        REQUIRE(first.ok());
        ResourceScope moved = std::move(first.value());
        REQUIRE_EQ(backend.restore_calls, 0);

        ResourceScope second = std::move(moved);
        REQUIRE_EQ(backend.restore_calls, 0);
        REQUIRE_EQ(second.snapshot().max_parallel, std::uint32_t{1});
    }
    REQUIRE_EQ(backend.restore_calls, 1);  // only the final owner restores
    REQUIRE_EQ(backend.apply_calls, 1);

    // Move assignment restores the target's previous scope first.
    {
        Result<ResourceScope, ResourceError> a = ResourceScope::begin(ResourceLimits{}, backend);
        Result<ResourceScope, ResourceError> b = ResourceScope::begin(ResourceLimits{}, backend);
        REQUIRE(a.ok());
        REQUIRE(b.ok());
        REQUIRE_EQ(backend.apply_calls, 3);
        REQUIRE_EQ(backend.restore_calls, 1);

        a.value() = std::move(b.value());
        REQUIRE_EQ(backend.restore_calls, 2);
    }
    REQUIRE_EQ(backend.restore_calls, 3);
}

TEST(resource_scope_error_paths) {
    FakeBackend backend;
    backend.resolve_error = ResourceError::kOutOfMemory;
    const Result<ResourceScope, ResourceError> failed_resolve =
        ResourceScope::begin(ResourceLimits{}, backend);
    REQUIRE(!failed_resolve.ok());
    REQUIRE_EQ(failed_resolve.error(), ResourceError::kOutOfMemory);
    REQUIRE_EQ(backend.apply_calls, 0);
    REQUIRE_EQ(backend.restore_calls, 0);

    backend.resolve_error = ResourceError::kOk;
    backend.apply_error = ResourceError::kPermissionDenied;
    const Result<ResourceScope, ResourceError> failed_apply =
        ResourceScope::begin(ResourceLimits{}, backend);
    REQUIRE(!failed_apply.ok());
    REQUIRE_EQ(failed_apply.error(), ResourceError::kPermissionDenied);
    REQUIRE_EQ(backend.apply_calls, 1);
    REQUIRE_EQ(backend.restore_calls, 1);  // defensive cleanup after a failed apply

    backend.apply_error = ResourceError::kOk;
    ResourceLimits invalid;
    invalid.vram_bytes = 0;
    const Result<ResourceScope, ResourceError> failed_validation =
        ResourceScope::begin(invalid, backend);
    REQUIRE(!failed_validation.ok());
    REQUIRE_EQ(failed_validation.error(), ResourceError::kInvalidArgument);
    REQUIRE_EQ(backend.resolve_calls, 2);  // validation runs before resolve

    // No scope was ever built from the failures above, so no further restores.
    REQUIRE_EQ(backend.restore_calls, 1);
}

TEST(resources_fake_backend_enumerates_devices) {
    FakeBackend backend;
    backend.devices.push_back(DeviceResources{0, "Fake GPU 0", 8ull << 30, 4ull << 30, 100000, 300000, true});
    backend.devices.push_back(DeviceResources{1, "Fake GPU 1", 8ull << 30, 6ull << 30, 100000, 300000, false});

    std::vector<DeviceResources> devices;
    REQUIRE_EQ(backend.enumerate(devices), ResourceError::kOk);
    REQUIRE_EQ(devices.size(), std::size_t{2});
    REQUIRE_EQ(devices[0].name, std::string("Fake GPU 0"));
    REQUIRE_EQ(devices[0].total_memory_bytes, std::uint64_t{8ull << 30});
    REQUIRE(devices[0].nvml);
    REQUIRE(!devices[1].nvml);
}

TEST(resources_stats_are_reported) {
    FakeBackend backend;
    backend.stats_value.gpu = true;
    backend.stats_value.device_name = "Fake GPU";
    backend.stats_value.pool_budget_bytes = 1234;
    backend.stats_value.peak_used_bytes = 1000;
    backend.stats_value.allocations = 5;
    backend.stats_value.allocation_failures = 1;
    backend.stats_value.power_limit_mw = 250000;
    backend.stats_value.peak_power_mw = 240000;
    backend.stats_value.avg_power_mw = 200000;
    backend.stats_value.energy_mj = 42;

    const Result<ResourceScope, ResourceError> scope =
        ResourceScope::begin(ResourceLimits{}, backend);
    REQUIRE(scope.ok());
    const ResourceStats stats = scope.value().stats();
    REQUIRE(stats.gpu);
    REQUIRE_EQ(stats.device_name, std::string("Fake GPU"));
    REQUIRE_EQ(stats.pool_budget_bytes, std::uint64_t{1234});
    REQUIRE_EQ(stats.peak_used_bytes, std::uint64_t{1000});
    REQUIRE_EQ(stats.allocations, std::uint64_t{5});
    REQUIRE_EQ(stats.allocation_failures, std::uint64_t{1});
    REQUIRE_EQ(stats.power_limit_mw, std::uint32_t{250000});
    REQUIRE_EQ(stats.peak_power_mw, std::uint32_t{240000});
    REQUIRE_EQ(stats.avg_power_mw, std::uint32_t{200000});
    REQUIRE_EQ(stats.energy_mj, std::uint64_t{42});
}
