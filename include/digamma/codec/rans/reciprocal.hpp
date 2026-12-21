#pragma once

// Compatibility forward for the CUDA module, which still includes this path.
// The header now lives in the codec detail tree; remove this file once
// src/cuda is migrated to the detail include path.

#include "digamma/codec/detail/rans/reciprocal.hpp"
