#include "accel.hpp"

namespace digamma::core::detail {

std::unique_ptr<codec::dglz::RansBackend> make_rans_backend(const ResourceSnapshot& resources) {
    // CUDA hook: in a DIGAMMA_HAS_CUDA build with resources.gpu, create the
    // CUDA adapter (digamma::cuda::make_cuda_rans_backend with the VRAM budget
    // and device index) here. The neutral layer is wired first, so the CPU
    // backend is always used for now.
    (void)resources;
    return codec::dglz::make_cpu_rans_backend();
}

}  // namespace digamma::core::detail
