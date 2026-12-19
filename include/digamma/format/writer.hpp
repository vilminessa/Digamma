#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "digamma/format/constants.hpp"
#include "digamma/format/errors.hpp"
#include "digamma/format/toc.hpp"

namespace digamma::format {

// Builds the golden empty archive byte for byte: 128-byte header, zero padding
// to block_alignment, an empty STORE TOC chunk and the 64-byte footer.
[[nodiscard]] std::vector<std::byte> build_empty_archive();

// Generalizes the empty archive: a header, zero padding, one STORE TOC chunk
// and a footer, with no blocks, BLKX or PATHX.
[[nodiscard]] Result<std::vector<std::byte>> build_archive_no_blocks(
    const Toc& toc, uint32_t block_alignment = kDefaultBlockAlignment);

}  // namespace digamma::format
