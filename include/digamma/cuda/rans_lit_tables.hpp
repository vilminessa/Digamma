#pragma once

// The compact LIT model helpers are shared with the codec:
// digamma/codec/detail/dglz2/lit_tables.hpp defines them host+device, so the
// CUDA kernels run exactly the CPU code. This header only re-exports them under
// the namespace the kernels use.

#include "digamma/codec/detail/dglz2/lit_tables.hpp"

namespace digamma::cuda::detail {

using codec::dglz2::detail::kLitCoarseBuckets;
using codec::dglz2::detail::kLitCoarseShift;
using codec::dglz2::detail::kLitSymbols;
using codec::dglz2::detail::lit_build_coarse;
using codec::dglz2::detail::lit_build_cum;
using codec::dglz2::detail::lit_symbol;

}  // namespace digamma::cuda::detail
