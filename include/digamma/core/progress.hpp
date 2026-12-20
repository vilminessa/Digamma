#pragma once

#include <cstdint>

namespace digamma::core {

// Stage a ProgressEvent belongs to.
enum class ProgressPhase : std::uint8_t {
    kPack,     // create_archive: a block was compressed and written
    kExtract,  // extract_archive: a block was decoded or a TOC entry was handled
    kVerify,   // test_archive: a block was decoded and checksummed
};

// Snapshot passed to a progress callback. The counters are monotonic within
// one operation; a callback must not throw.
//
// entries_* count TOC entries for kExtract and files for kPack; for kVerify
// they count blocks. bytes_* count input bytes for kPack, extracted bytes for
// kExtract and verified uncompressed bytes for kVerify. block_index is the
// block the event refers to (the last completed one for kPack, the one just
// decoded for kExtract/kVerify).
struct ProgressEvent {
    ProgressPhase phase = ProgressPhase::kPack;
    std::uint64_t entries_done = 0;
    std::uint64_t entries_total = 0;
    std::uint64_t bytes_done = 0;
    std::uint64_t bytes_total = 0;
    std::uint64_t block_index = 0;
};

}  // namespace digamma::core
