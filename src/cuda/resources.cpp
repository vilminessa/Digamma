#include "digamma/cuda/resources.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <cuda_runtime.h>

#include "cuda_error.hpp"
#include "cuda_util.hpp"
#include "digamma/cuda/device.hpp"

namespace digamma::cuda {
namespace {

// Headroom kept free on the device so other processes and the driver can
// still allocate: 512 MiB or 5% of the card, whichever is larger.
constexpr std::uint64_t kReserveFloorBytes = 512ull << 20;
constexpr std::uint64_t kReservePercent = 5;

[[nodiscard]] std::uint64_t reserve_bytes(std::uint64_t total_bytes) noexcept {
    return std::max(kReserveFloorBytes, total_bytes / 100 * kReservePercent);
}

// The CPU pseudo-device snapshot: no accelerator, no power control, no pool.
void fill_cpu_snapshot(const core::ResourceLimits& limits,
                       core::ResourceSnapshot& out) noexcept {
    out = core::ResourceSnapshot{};
    out.requested = limits;
    out.device.index = -1;
    out.gpu = false;
    out.pool_budget_bytes = 0;
    out.power_limit_mw = 0;
    out.power_control = false;
    out.max_parallel = limits.max_parallel.value_or(1);
}

class CudaResourceBackend final : public core::ResourceBackend {
public:
    core::ResourceError enumerate(std::vector<core::DeviceResources>& out) override {
        std::vector<DeviceInfo> devices;
        if (const core::ResourceError error = enumerate_devices(devices);
            error != core::ResourceError::kOk) {
            return error;
        }
        out.clear();
        out.reserve(devices.size());
        for (const DeviceInfo& device : devices) {
            core::DeviceResources resources;
            resources.index = device.index;
            resources.name = device.name;
            resources.total_memory_bytes = device.total_memory_bytes;
            resources.free_memory_bytes = device.free_memory_bytes;
            // Power limits need NVML, which is not wired up yet.
            resources.power_min_mw = 0;
            resources.power_max_mw = 0;
            resources.nvml = false;
            out.push_back(std::move(resources));
        }
        return core::ResourceError::kOk;
    }

    core::ResourceError resolve(const core::ResourceLimits& limits,
                                core::ResourceSnapshot& out) override {
        out = core::ResourceSnapshot{};
        out.requested = limits;

        DeviceInfo device;
        if (const core::ResourceError error = select_device(limits, device);
            error != core::ResourceError::kOk) {
            return error;
        }

        if (device.is_cpu()) {
            fill_cpu_snapshot(limits, out);
            return core::ResourceError::kOk;
        }

        // Free memory changes between enumeration and resolution, so query it
        // again for the device that was actually selected.
        std::size_t free_bytes = 0;
        std::size_t total_bytes = 0;
        if (const cudaError_t status =
                detail::query_device_memory(device.index, free_bytes, total_bytes);
            status != cudaSuccess) {
            return detail::to_resource_error(status);
        }
        return resolve_resources(limits, free_bytes, total_bytes, device.index, device.name, out);
    }

    core::ResourceError apply(const core::ResourceSnapshot& snapshot) override {
        // No power limit to apply yet. Accounting only: a scope that starts on
        // the GPU counts as one reservation and samples VRAM usage.
        if (!snapshot.gpu) {
            // Reset the GPU-only fields, otherwise stats() would report
            // gpu = false mixed with values from an earlier GPU scope.
            gpu_ = false;
            device_name_.clear();
            pool_budget_bytes_ = 0;
            power_limit_mw_ = 0;
            return core::ResourceError::kOk;
        }
        gpu_ = true;
        device_name_ = snapshot.device.name;
        pool_budget_bytes_ = snapshot.pool_budget_bytes;
        power_limit_mw_ = snapshot.power_limit_mw;
        ++allocations_;
        if (snapshot.pool_budget_bytes == 0) {
            // A zero budget is "no VRAM available", so the reservation cannot
            // be satisfied. Report it instead of a silently successful apply.
            ++allocation_failures_;
            return core::ResourceError::kOutOfMemory;
        }
        std::size_t free_bytes = 0;
        std::size_t total_bytes = 0;
        if (detail::query_device_memory(snapshot.device.index, free_bytes, total_bytes) ==
            cudaSuccess) {
            const std::uint64_t total = static_cast<std::uint64_t>(total_bytes);
            const std::uint64_t free_now = static_cast<std::uint64_t>(free_bytes);
            // free can exceed total in a racy multi-process query: clamp.
            const std::uint64_t used = total > free_now ? total - free_now : 0;
            peak_used_bytes_ = std::max(peak_used_bytes_, used);
        }
        return core::ResourceError::kOk;
    }

    void restore() noexcept override {
        // Nothing was changed by apply(), so there is nothing to undo.
    }

    std::uint32_t power_draw_mw() const noexcept override {
        return 0;  // NVML is not wired up yet
    }

    core::ResourceStats stats() const override {
        core::ResourceStats result;
        result.gpu = gpu_;
        result.device_name = device_name_;
        result.pool_budget_bytes = pool_budget_bytes_;
        result.peak_used_bytes = peak_used_bytes_;
        result.allocations = allocations_;
        result.allocation_failures = allocation_failures_;
        result.power_limit_mw = power_limit_mw_;
        result.peak_power_mw = 0;
        result.avg_power_mw = 0;
        result.energy_mj = 0;
        return result;
    }

private:
    bool gpu_ = false;
    std::string device_name_;
    std::uint64_t pool_budget_bytes_ = 0;
    std::uint64_t peak_used_bytes_ = 0;
    std::uint64_t allocations_ = 0;
    std::uint64_t allocation_failures_ = 0;
    std::uint32_t power_limit_mw_ = 0;
};

}  // namespace

core::ResourceError resolve_resources(const core::ResourceLimits& limits,
                                      std::uint64_t free_bytes,
                                      std::uint64_t total_bytes,
                                      int device_index,
                                      const std::string& device_name,
                                      core::ResourceSnapshot& out) {
    out = core::ResourceSnapshot{};
    out.requested = limits;
    if (limits.vram_bytes && *limits.vram_bytes == 0) {
        // An explicit zero budget can never be applied (apply() rejects it):
        // agree here instead of returning a snapshot that fails later.
        return core::ResourceError::kOutOfMemory;
    }
    if (device_index < 0) {
        fill_cpu_snapshot(limits, out);
        return core::ResourceError::kOk;
    }

    out.device.index = device_index;
    out.device.name = device_name;
    out.device.total_memory_bytes = total_bytes;
    out.device.free_memory_bytes = free_bytes;
    out.device.power_min_mw = 0;
    out.device.power_max_mw = 0;
    out.device.nvml = false;

    out.gpu = true;
    const std::uint64_t reserve = reserve_bytes(total_bytes);
    const std::uint64_t available = free_bytes > reserve ? free_bytes - reserve : 0;
    if (available == 0) {
        // Zero is a real budget of zero bytes ("no VRAM"), never "no limit".
        // An automatically selected device may fall back to the CPU (as it
        // does when no GPU is visible); an explicit GPU request may not.
        if (!limits.device && limits.allow_cpu_fallback) {
            fill_cpu_snapshot(limits, out);
            return core::ResourceError::kOk;
        }
        return core::ResourceError::kOutOfMemory;
    }

    const std::uint64_t requested = limits.vram_bytes.value_or(available);
    out.pool_budget_bytes = std::min(requested, available);

    // Power caps are applied through NVML in a later step: the request is
    // recorded but not enforced.
    out.power_limit_mw = limits.power_mw.value_or(0);
    out.power_control = false;
    out.max_parallel = limits.max_parallel.value_or(1);
    return core::ResourceError::kOk;
}

std::unique_ptr<core::ResourceBackend> make_cuda_resource_backend() {
    return std::make_unique<CudaResourceBackend>();
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
