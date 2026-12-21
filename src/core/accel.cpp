#include "accel.hpp"

#include "digamma/config.hpp"

#if DIGAMMA_HAS_CUDA
#include "digamma/cuda/dglz2_block_backend.hpp"
#include "digamma/cuda/rans_backend.hpp"
#endif

namespace digamma::core::detail {

std::unique_ptr<codec::dglz::RansBackend> make_rans_backend(const ResourceSnapshot& resources) {
#if DIGAMMA_HAS_CUDA
    if (resources.gpu) {
        // pool_budget_bytes is the resolved VRAM budget: free memory after the
        // driver reserve, clamped by --gpu-max-memory. A zero budget means "no
        // VRAM" and apply() rejects such a snapshot before this point.
        return cuda::make_cuda_rans_backend(resources.pool_budget_bytes,
                                           resources.device.index);
    }
#endif
    (void)resources;
    return codec::dglz::make_cpu_rans_backend();
}

std::unique_ptr<codec::dglz2::BlockBackend> make_dglz2_backend(
    const ResourceSnapshot& resources) {
#if DIGAMMA_HAS_CUDA
    if (resources.gpu) {
        return cuda::make_cuda_block_backend(resources.pool_budget_bytes,
                                            resources.device.index);
    }
#endif
    (void)resources;
    return codec::dglz2::make_cpu_block_backend();
}

}  // namespace digamma::core::detail
