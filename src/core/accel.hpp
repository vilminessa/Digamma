#pragma once

// Resource-aware factory for the rANS backend used by DGLZ decoding. The
// neutral resource layer decides what the machine can offer; this file picks
// the matching backend implementation.

#include <memory>

#include "digamma/codec/dglz/backend.hpp"
#include "digamma/core/resources.hpp"

namespace digamma::core::detail {

// Creates the rANS backend that fits the resolved resources. The CPU backend
// is always available; a CUDA adapter is selected here once it is wired in
// (DIGAMMA_HAS_CUDA build and resources.gpu).
[[nodiscard]] std::unique_ptr<codec::dglz::RansBackend> make_rans_backend(
    const ResourceSnapshot& resources);

}  // namespace digamma::core::detail
