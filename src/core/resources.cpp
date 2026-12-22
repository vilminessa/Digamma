#include "digamma/core/resources.hpp"

#include <memory>
#include <utility>

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA
namespace digamma::cuda {

// Defined by the CUDA backend (src/cuda/resources.cpp). Declared here instead
// of including digamma/cuda/resources.hpp so the core objects stay free of
// CUDA headers; digamma_core links digamma_cuda, which provides the symbol.
std::unique_ptr<core::ResourceBackend> make_cuda_resource_backend();

}  // namespace digamma::cuda
#endif

namespace digamma::core {
namespace {

// CPU-only backend: no accelerator, no power control, no memory pool. It is
// what make_resource_backend() returns in a build without CUDA (with CUDA the
// backend comes from src/cuda).
class NullResourceBackend final : public ResourceBackend {
public:
    ResourceError enumerate(std::vector<DeviceResources>& out) override {
        out.clear();
        return ResourceError::kOk;  // enumeration succeeded: there are no devices
    }

    ResourceError resolve(const ResourceLimits& limits, ResourceSnapshot& out) override {
        out = ResourceSnapshot{};
        out.requested = limits;
        out.device.index = -1;
        out.gpu = false;
        out.pool_budget_bytes = 0;
        out.power_limit_mw = 0;
        out.power_control = false;
        out.max_parallel = limits.max_parallel.value_or(1);

        if (limits.device && *limits.device >= 0) {
            return ResourceError::kNotAvailable;  // an explicit GPU was requested
        }
        if (limits.device_uuid) {
            return ResourceError::kNotAvailable;
        }
        const bool forced_cpu = limits.device && *limits.device == -1;
        if (!limits.allow_cpu_fallback && !forced_cpu) {
            return ResourceError::kNotAvailable;
        }
        return ResourceError::kOk;
    }

    ResourceError apply(const ResourceSnapshot&) override { return ResourceError::kOk; }
    void restore() noexcept override {}
    std::uint32_t power_draw_mw() const noexcept override { return 0; }
    ResourceStats stats() const override { return ResourceStats{}; }
};

}  // namespace

const char* to_string(ResourceError error) noexcept {
    switch (error) {
        case ResourceError::kOk:
            return "ok";
        case ResourceError::kInvalidArgument:
            return "invalid resource limits";
        case ResourceError::kNotAvailable:
            return "resource not available";
        case ResourceError::kOutOfMemory:
            return "out of memory";
        case ResourceError::kDeviceError:
            return "device error";
        case ResourceError::kPermissionDenied:
            return "permission denied";
        case ResourceError::kUnsupported:
            return "unsupported";
    }
    return "unknown error";
}

ResourceError validate(const ResourceLimits& limits) noexcept {
    if (limits.device && *limits.device < -1) {
        return ResourceError::kInvalidArgument;
    }
    if (limits.device_uuid) {
        if (limits.device_uuid->empty()) {
            return ResourceError::kInvalidArgument;
        }
        if (limits.device) {
            return ResourceError::kInvalidArgument;  // two device selectors at once
        }
    }
    if (limits.vram_bytes && *limits.vram_bytes == 0) {
        return ResourceError::kInvalidArgument;
    }
    if (limits.power_mw && *limits.power_mw == 0) {
        return ResourceError::kInvalidArgument;
    }
    if (limits.max_parallel && *limits.max_parallel == 0) {
        return ResourceError::kInvalidArgument;
    }
    return ResourceError::kOk;
}

std::unique_ptr<ResourceBackend> make_resource_backend() {
#if DIGAMMA_HAS_CUDA
    return cuda::make_cuda_resource_backend();
#else
    return std::make_unique<NullResourceBackend>();
#endif
}

ResourceScope::~ResourceScope() {
    release();
}

ResourceScope::ResourceScope(ResourceScope&& other) noexcept
    : backend_(std::exchange(other.backend_, nullptr)),
      snapshot_(std::move(other.snapshot_)),
      active_(std::exchange(other.active_, false)) {}

ResourceScope& ResourceScope::operator=(ResourceScope&& other) noexcept {
    if (this != &other) {
        release();
        backend_ = std::exchange(other.backend_, nullptr);
        snapshot_ = std::move(other.snapshot_);
        active_ = std::exchange(other.active_, false);
    }
    return *this;
}

void ResourceScope::release() noexcept {
    if (active_ && backend_ != nullptr) {
        backend_->restore();
    }
    active_ = false;
}

ResourceStats ResourceScope::stats() const {
    return backend_ != nullptr ? backend_->stats() : ResourceStats{};
}

Result<ResourceScope, ResourceError> ResourceScope::begin(const ResourceLimits& limits,
                                                          ResourceBackend& backend) {
    if (const ResourceError validation = validate(limits); validation != ResourceError::kOk) {
        return validation;
    }
    ResourceScope scope(backend);
    if (const ResourceError resolved = backend.resolve(limits, scope.snapshot_);
        resolved != ResourceError::kOk) {
        return resolved;
    }
    if (const ResourceError applied = backend.apply(scope.snapshot_); applied != ResourceError::kOk) {
        backend.restore();  // a failed apply may still have changed state
        return applied;
    }
    scope.active_ = true;
    return Result<ResourceScope, ResourceError>(std::move(scope));
}

}  // namespace digamma::core
