#pragma once

// Internal, writer-facing PNG segment planning and MEDIA v2 recipe-1 support.
// The caller must pass a stable source snapshot to plan_png_file().

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

#include "digamma/codec/media/media.hpp"

namespace digamma::codec::media::detail {

struct PngSegment {
    std::uint64_t file_offset = 0;
    std::uint64_t source_length = 0;
    // Opaque per-source-block context. It is also embedded in the MEDIA v2
    // payload, so decode never consults a sibling segment or the source file.
    std::vector<std::byte> context;
    // Optional additive M2PN schema-2 candidate for eligible RGB16 PNGs.
    std::vector<std::byte> alternate_context;
};

struct PngPlan {
    bool transformable = false;
    std::vector<PngSegment> segments;
};

// Returns kOk with transformable=false for malformed PNGs, APNG, unsupported
// DEFLATE, or plans that exceed a bounded limit. I/O and allocation errors are
// reported normally. The plan partitions the source exactly when transformable.
// If `cancel` is observed, returns kInvalid with an empty plan; the writer maps
// that result to its operation-level interrupted status.
[[nodiscard]] Status plan_png_file(const std::filesystem::path& snapshot,
                                   std::uint64_t file_size, PngPlan& out,
                                   std::uint64_t max_segment_size = 256ULL * 1024 * 1024,
                                   const std::atomic_bool* cancel = nullptr) noexcept;

// Encodes one source range with its own context. If the PNG transform is not
// beneficial, returns the ordinary recipe-0 v2 payload instead.
[[nodiscard]] Result compress_png_segment(std::span<const std::byte> source,
                                           std::span<const std::byte> context,
                                           const Config& config = {}) noexcept;
[[nodiscard]] Result compress_png_segment_candidates(
    std::span<const std::byte> source, std::span<const std::byte> schema1_context,
    std::span<const std::byte> schema2_context, const Config& config = {}) noexcept;
// MEDIA max-only experiment: select the complete-payload winner using the fast
// preset, then encode only that recipe with the max parser and a shallower
// match-finder chain.
[[nodiscard]] Result compress_png_segment_candidates_staged_max(
    std::span<const std::byte> source, std::span<const std::byte> schema1_context,
    std::span<const std::byte> schema2_context, const Config& config) noexcept;

// Applies/reverses the PNG row transform on a same-size source segment.
[[nodiscard]] Status transform_png_segment(std::span<const std::byte> source,
                                           std::span<const std::byte> context,
                                           std::vector<std::byte>& transformed) noexcept;
[[nodiscard]] Status restore_png_segment(std::span<const std::byte> transformed,
                                         std::span<const std::byte> context,
                                         std::vector<std::byte>& source) noexcept;
[[nodiscard]] Status validate_png_segment_context(
    std::span<const std::byte> context) noexcept;

}  // namespace digamma::codec::media::detail
