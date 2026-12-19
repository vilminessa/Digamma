#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "digamma/format/constants.hpp"
#include "digamma/format/errors.hpp"

namespace digamma::format {

// ---------------------------------------------------------------------------
// PATHX (ancillary): advisory paths parallel to TOC entries.
// ---------------------------------------------------------------------------

struct PathxEntry {
    uint64_t entry_index = 0;
    std::vector<std::byte> path;  // relative, '/' separated, UTF-8
};

struct Pathx {
    std::vector<PathxEntry> entries;
};

[[nodiscard]] std::vector<std::byte> encode_pathx(const Pathx& pathx);

// Records whose entry_index is >= entry_count are dropped (but still consumed).
[[nodiscard]] Result<Pathx> decode_pathx(std::span<const std::byte> payload, uint64_t entry_count) noexcept;

// ---------------------------------------------------------------------------
// META (optional chunk right after the FileHeader when HDRF_META is set).
// ---------------------------------------------------------------------------

struct SourceRoot {
    uint8_t encoding = 0;  // 0 UTF-8, 1 raw
    std::vector<std::byte> bytes;
};

struct MetaField {
    uint64_t key = 0;
    std::vector<std::byte> value;
};

struct MetaInfo {
    std::optional<std::vector<std::byte>> creator_name;
    std::optional<std::vector<std::byte>> creator_version;
    std::optional<int64_t> created_ns;
    std::optional<uint8_t> os;
    std::optional<std::vector<std::byte>> comment;
    std::optional<SourceRoot> source_root;
    std::optional<std::vector<std::byte>> compression_mode;
    std::vector<MetaField> unknown;  // unknown keys preserved verbatim
};

[[nodiscard]] std::vector<std::byte> encode_meta(const MetaInfo& meta);
[[nodiscard]] Result<MetaInfo> decode_meta(std::span<const std::byte> payload) noexcept;

}  // namespace digamma::format
