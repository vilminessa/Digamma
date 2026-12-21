#pragma once

// Neutral resource-limit layer: types shared by the CLI, the archiving core
// and (future) GPU backends. No CUDA, NVML or OS API is referenced here; a
// backend implements the platform-specific parts behind ResourceBackend.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "digamma/core/errors.hpp"

namespace digamma::core {

// Canonical units: bytes, milliwatts, counts. nullopt means auto / no limit.
struct ResourceLimits {
    std::optional<int> device;               // GPU index; nullopt = auto; -1 = force CPU
    std::optional<std::string> device_uuid;  // reserved for a UUID selector
    std::optional<std::uint64_t> vram_bytes;
    std::optional<std::uint32_t> power_mw;
    std::optional<std::uint32_t> max_parallel;
    bool enforce_power = false;
    bool allow_cpu_fallback = true;
};

enum class ResourceError : std::uint8_t {
    kOk = 0,
    kInvalidArgument = 1,
    kNotAvailable = 2,
    kOutOfMemory = 3,
    kDeviceError = 4,
    kPermissionDenied = 5,
    kUnsupported = 6,
};

[[nodiscard]] const char* to_string(ResourceError error) noexcept;

// Checks a limit set before it reaches a backend. Rejected: zero vram /
// power / max_parallel values, an empty UUID, an explicit device index below
// -1, and a UUID combined with an explicit device index.
[[nodiscard]] ResourceError validate(const ResourceLimits& limits) noexcept;

// One enumerable accelerator (or a CPU pseudo-device).
struct DeviceResources {
    int index = -1;
    std::string name;
    std::uint64_t total_memory_bytes = 0;
    std::uint64_t free_memory_bytes = 0;
    std::uint32_t power_min_mw = 0;
    std::uint32_t power_max_mw = 0;
    bool nvml = false;  // true when the numbers come from NVML
};

// The limits a backend resolved for one operation.
struct ResourceSnapshot {
    ResourceLimits requested;
    DeviceResources device;
    bool gpu = false;
    // VRAM available to this scope. 0 means none is available, never
    // "unlimited": backends must decline allocations in that case.
    std::uint64_t pool_budget_bytes = 0;
    std::uint32_t power_limit_mw = 0;
    std::uint32_t max_parallel = 1;
    bool power_control = false;
};

// Counters collected by a backend while a scope is active.
struct ResourceStats {
    bool gpu = false;
    std::string device_name;
    std::uint64_t pool_budget_bytes = 0;
    std::uint64_t peak_used_bytes = 0;
    std::uint64_t allocations = 0;
    std::uint64_t allocation_failures = 0;
    std::uint32_t power_limit_mw = 0;
    std::uint32_t peak_power_mw = 0;
    std::uint32_t avg_power_mw = 0;
    std::uint64_t energy_mj = 0;  // millijoules
};

// Platform-specific half of the resource layer. Implementations exist for the
// CPU (NullResourceBackend) and, in a later task, for CUDA / NVML.
class ResourceBackend {
public:
    ResourceBackend() = default;
    virtual ~ResourceBackend() = default;

    ResourceBackend(const ResourceBackend&) = delete;
    ResourceBackend& operator=(const ResourceBackend&) = delete;

    // Fills `out` with the accelerators the backend can see.
    [[nodiscard]] virtual ResourceError enumerate(std::vector<DeviceResources>& out) = 0;
    // Turns the requested limits into a concrete snapshot (device, budget,
    // power cap, parallelism). Does not change any state.
    [[nodiscard]] virtual ResourceError resolve(const ResourceLimits& limits, ResourceSnapshot& out) = 0;
    // Applies a resolved snapshot (power cap, ...).
    [[nodiscard]] virtual ResourceError apply(const ResourceSnapshot& snapshot) = 0;
    // Undoes apply(). Must not throw and must be safe after a failed apply().
    virtual void restore() noexcept = 0;
    [[nodiscard]] virtual std::uint32_t power_draw_mw() const noexcept = 0;
    [[nodiscard]] virtual ResourceStats stats() const = 0;
};

// Creates the backend for this build: the CPU stub until the CUDA backend
// lands (DIGAMMA_HAS_CUDA selects it).
[[nodiscard]] std::unique_ptr<ResourceBackend> make_resource_backend();

// RAII handle: apply() on begin, restore() exactly once on destruction.
// Move-only; a moved-from scope is inert.
class ResourceScope {
public:
    // Validates the limits, resolves them and applies the snapshot. On a
    // failed apply the backend is restored before the error is returned.
    [[nodiscard]] static Result<ResourceScope, ResourceError> begin(const ResourceLimits& limits,
                                                                    ResourceBackend& backend);

    ~ResourceScope();

    ResourceScope(ResourceScope&& other) noexcept;
    ResourceScope& operator=(ResourceScope&& other) noexcept;
    ResourceScope(const ResourceScope&) = delete;
    ResourceScope& operator=(const ResourceScope&) = delete;

    [[nodiscard]] const ResourceSnapshot& snapshot() const noexcept { return snapshot_; }
    [[nodiscard]] ResourceStats stats() const;

private:
    explicit ResourceScope(ResourceBackend& backend) : backend_(&backend) {}

    void release() noexcept;

    ResourceBackend* backend_ = nullptr;
    ResourceSnapshot snapshot_;
    bool active_ = false;
};

}  // namespace digamma::core
