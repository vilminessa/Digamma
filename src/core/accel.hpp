#pragma once

// Resource-aware factory for the accelerator backends used by the codec
// registry. The neutral resource layer decides what the machine can offer;
// this file picks the matching backend implementation.

#include <memory>

#include "digamma/codec/dglz/backend.hpp"
#include "digamma/codec/dglz2/backend.hpp"
#include "digamma/core/resources.hpp"

namespace digamma::core::detail {

// Creates the rANS backend of the DGLZ v1 entropy stage that fits the resolved
// resources. The CPU backend is always available; a CUDA adapter is selected
// when this build has CUDA and the snapshot resolved to a GPU.
[[nodiscard]] std::unique_ptr<codec::dglz::RansBackend> make_rans_backend(
    const ResourceSnapshot& resources);

// Creates the DGLZ2 block backend (entropy plus LZ reconstruction) with the
// same selection rule.
[[nodiscard]] std::unique_ptr<codec::dglz2::BlockBackend> make_dglz2_backend(
    const ResourceSnapshot& resources);

}  // namespace digamma::core::detail
