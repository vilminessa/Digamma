#pragma once

// Compatibility forward: the shared little-endian helpers live in
// digamma/codec/detail/byte_io.hpp (the single codec-internal copy).
//
// The DGLZ2 sources include the detail header directly. This file only keeps
// the bench (bench/codec_bench.cpp pre-includes it before embedding
// dglz2.cpp) compiling and adds the old detail:: names for it.

#include "digamma/codec/detail/byte_io.hpp"

namespace digamma::codec::dglz2::detail {

using digamma::codec::load_u16_le;
using digamma::codec::load_u32_le;
using digamma::codec::store_u16_le;
using digamma::codec::store_u32_le;

}  // namespace digamma::codec::dglz2::detail
