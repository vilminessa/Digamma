// Round-trip tests for the archiving core: create -> list -> extract -> test.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "digamma/codec/dglz/dglz.hpp"
#include "digamma/codec/dglz/params.hpp"
#include "digamma/core/reader.hpp"
#include "digamma/core/writer.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/reader.hpp"
#include "digamma/format/toc.hpp"
#include "digamma/version.hpp"
#include "test.hpp"
#include "test_util.hpp"

using namespace digamma::core;
using namespace roundtrip_test;

namespace {

std::map<std::string, EntryInfo> entries_by_path(const std::vector<EntryInfo>& entries) {
    std::map<std::string, EntryInfo> map;
    for (const EntryInfo& entry : entries) {
        map.emplace(entry.path, entry);
    }
    return map;
}

}  // namespace

TEST(mixed_tree_roundtrip) {
    TempTree tree;
    const std::vector<std::byte> big = pattern_bytes(10u * 1024 * 1024);
    tree.write_text("src/hello.txt", "hello digamma\n");
    tree.write_bytes("src/random.bin", random_bytes(300 * 1024, 11));
    tree.write_text("src/empty.dat", "");
    tree.write_text("src/sub/deeper/inner.txt", "inner\n");
    tree.make_dirs("src/empty_dir");
    tree.write_text("src/кириллица/файл.txt", "привет\n");
    tree.write_bytes("src/big.bin", big);

    const std::filesystem::path source = tree.root() / "src";
    const std::filesystem::path archive = tree.root() / "mixed.v6";
    AddOptions options;
    options.block_size = 1u << 20;
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, options).ok());

    const Result<std::vector<EntryInfo>> listed = list_archive(archive);
    REQUIRE(listed.ok());
    const std::map<std::string, EntryInfo> entries = entries_by_path(listed.value());
    REQUIRE_EQ(entries.size(), std::size_t{11});
    REQUIRE(entries.count("src") == 1);
    REQUIRE(entries.count("src/hello.txt") == 1);
    REQUIRE(entries.count("src/random.bin") == 1);
    REQUIRE(entries.count("src/empty.dat") == 1);
    REQUIRE(entries.count("src/sub") == 1);
    REQUIRE(entries.count("src/sub/deeper") == 1);
    REQUIRE(entries.count("src/sub/deeper/inner.txt") == 1);
    REQUIRE(entries.count("src/empty_dir") == 1);
    REQUIRE(entries.count("src/кириллица") == 1);
    REQUIRE(entries.count("src/кириллица/файл.txt") == 1);
    REQUIRE(entries.count("src/big.bin") == 1);

    REQUIRE_EQ(entries.at("src").type, std::uint8_t{1});
    REQUIRE_EQ(entries.at("src/empty_dir").type, std::uint8_t{1});
    REQUIRE_EQ(entries.at("src/hello.txt").type, std::uint8_t{0});
    REQUIRE_EQ(entries.at("src/hello.txt").size, std::uint64_t{14});
    REQUIRE_EQ(entries.at("src/empty.dat").size, std::uint64_t{0});
    REQUIRE_EQ(entries.at("src/big.bin").size, static_cast<std::uint64_t>(big.size()));
    REQUIRE(entries.at("src/big.bin").compressed > 0);

    const InspectedArchive inspected = inspect_container(archive);
    const digamma::format::TocEntry* big_entry = find_entry(inspected.toc, "big.bin");
    REQUIRE(big_entry != nullptr);
    REQUIRE(big_entry->extents.has_value());
    REQUIRE(big_entry->extents->size() >= 10);  // 10 MiB across 1 MiB blocks
    REQUIRE(inspected.footer.blkx_offset != digamma::format::kNoOffset);
    REQUIRE((inspected.header.flags_optional & digamma::format::kHdrfFileHashes) == 0);
    REQUIRE((inspected.header.flags_optional & digamma::format::kHdrfPathx) == 0);
    REQUIRE((inspected.header.flags_optional & digamma::format::kHdrfMeta) != 0);

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    require_same_tree(source, extract.out_dir / "src");
    REQUIRE(std::filesystem::is_directory(extract.out_dir / "src/empty_dir"));

    // mtime survives the round trip (Windows FILETIME has 100 ns resolution).
    const auto expected_time = std::filesystem::last_write_time(source / "hello.txt");
    const auto actual_time = std::filesystem::last_write_time(extract.out_dir / "src/hello.txt");
    const auto delta = expected_time > actual_time ? expected_time - actual_time : actual_time - expected_time;
    REQUIRE(delta < std::filesystem::file_time_type::duration(std::chrono::seconds(1)));

    REQUIRE(test_archive(archive).ok());
}

TEST(store_blocks_roundtrip) {
    TempTree tree;
    tree.write_bytes("random/data.bin", random_bytes(1024 * 1024, 42));
    const std::filesystem::path source = tree.root() / "random";
    const std::filesystem::path archive = tree.root() / "store.v6";
    AddOptions options;
    options.block_size = 256u * 1024u;
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, options).ok());

    const InspectedArchive inspected = inspect_container(archive);
    REQUIRE_EQ(inspected.blocks.size(), std::size_t{4});
    for (const digamma::format::BlockIndexEntry& block : inspected.blocks) {
        REQUIRE_EQ(block.codec_id, digamma::format::kCodecStore);
        REQUIRE((block.flags & digamma::format::kBlkfChecksum) != 0);
        REQUIRE_EQ(block.checksum_alg, std::uint32_t{1});
    }
    // The high-level format reader accepts the archive: STORE blocks only.
    REQUIRE(digamma::format::ArchiveReader::open_file(archive).ok());

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    require_same_tree(source, extract.out_dir / "random");
    REQUIRE(test_archive(archive).ok());
}

TEST(default_codec_blocks_roundtrip_fast_and_max) {
    for (const bool fast : {true, false}) {
        TempTree tree;
        tree.write_bytes("text/data.txt", pattern_bytes(200 * 1024));
        const std::filesystem::path source = tree.root() / "text";
        const std::filesystem::path archive = tree.root() / (fast ? "fast.v6" : "max.v6");
        AddOptions options;
        options.block_size = 256u * 1024u;
        options.compression = fast ? Compression::kFast : Compression::kMax;
        const std::array<std::filesystem::path, 1> items{source};
        REQUIRE(create_archive(archive, items, options).ok());

        const InspectedArchive inspected = inspect_container(archive);
        REQUIRE(!inspected.blocks.empty());
        bool any_dglz2 = false;
        for (const digamma::format::BlockIndexEntry& block : inspected.blocks) {
            any_dglz2 = any_dglz2 || block.codec_id == digamma::format::kCodecDglz2;
        }
        REQUIRE(any_dglz2);

        // The writer made the archive self-describing: DGLZ2 parameters are
        // in the TOC codec table and inspect_archive surfaces them.
        const Result<ArchiveInfo> info = inspect_archive(archive);
        REQUIRE(info.ok());
        REQUIRE(!info.value().codecs.empty());
        REQUIRE_EQ(info.value().codecs[0].codec_id, digamma::format::kCodecDglz2);
        REQUIRE_EQ(info.value().codecs[0].name, std::string("dglz2"));
        REQUIRE_EQ(info.value().codecs[0].version, std::uint8_t{3});
        REQUIRE_EQ(info.value().compression_mode, std::optional<std::string>(fast ? "fast" : "max"));

        ExtractOptions extract;
        extract.out_dir = tree.root() / "out";
        REQUIRE(extract_archive(archive, extract).ok());
        require_same_tree(source, extract.out_dir / "text");
        REQUIRE(test_archive(archive).ok());
    }
}

TEST(explicit_dglz_v1_codec_roundtrip) {
    TempTree tree;
    tree.write_bytes("text/data.txt", pattern_bytes(200 * 1024));
    const std::filesystem::path source = tree.root() / "text";
    const std::filesystem::path archive = tree.root() / "dglz.v6";
    AddOptions options;
    options.block_size = 256u * 1024u;
    options.codec = digamma::format::kCodecDglz;
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, options).ok());

    const InspectedArchive inspected = inspect_container(archive);
    REQUIRE(!inspected.blocks.empty());
    for (const digamma::format::BlockIndexEntry& block : inspected.blocks) {
        REQUIRE_EQ(block.codec_id, digamma::format::kCodecDglz);
    }

    const Result<ArchiveInfo> info = inspect_archive(archive);
    REQUIRE(info.ok());
    REQUIRE_EQ(info.value().codecs.size(), std::size_t{1});
    REQUIRE_EQ(info.value().codecs[0].codec_id, digamma::format::kCodecDglz);
    REQUIRE_EQ(info.value().codecs[0].name, std::string("dglz"));
    REQUIRE_EQ(info.value().codecs[0].version, std::uint8_t{1});

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    require_same_tree(source, extract.out_dir / "text");
    REQUIRE(test_archive(archive).ok());
}

TEST(corrupt_block_payload_is_detected) {
    TempTree tree;
    tree.write_bytes("random/data.bin", random_bytes(512 * 1024, 7));
    const std::filesystem::path source = tree.root() / "random";
    const std::filesystem::path archive = tree.root() / "corrupt.v6";
    AddOptions options;
    options.block_size = 256u * 1024u;
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, options).ok());

    const InspectedArchive inspected = inspect_container(archive);
    REQUIRE(!inspected.blocks.empty());
    const std::uint64_t payload =
        inspected.blocks.front().offset + digamma::format::kBlockHeaderSize;
    {
        std::fstream stream(archive, std::ios::binary | std::ios::in | std::ios::out);
        REQUIRE(static_cast<bool>(stream));
        stream.seekg(static_cast<std::streamoff>(payload + 64));
        char byte = 0;
        stream.read(&byte, 1);
        REQUIRE(static_cast<bool>(stream));
        byte = static_cast<char>(byte ^ 0x5A);
        stream.seekp(static_cast<std::streamoff>(payload + 64));
        stream.write(&byte, 1);
        REQUIRE(static_cast<bool>(stream));
    }

    const Result<void> tested = test_archive(archive);
    REQUIRE(!tested.ok());
    REQUIRE_EQ(tested.error(), CoreError::kChecksumMismatch);

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    const Result<void> extracted = extract_archive(archive, extract);
    REQUIRE(!extracted.ok());
    REQUIRE_EQ(extracted.error(), CoreError::kChecksumMismatch);
}

TEST(empty_archive_roundtrip) {
    TempTree tree;
    const std::filesystem::path archive = tree.root() / "empty.v6";
    REQUIRE(create_archive(archive, std::span<const std::filesystem::path>(), AddOptions{}).ok());

    const Result<std::vector<EntryInfo>> listed = list_archive(archive);
    REQUIRE(listed.ok());
    REQUIRE(listed.value().empty());

    const InspectedArchive inspected = inspect_container(archive);
    REQUIRE(inspected.toc.entries.empty());
    REQUIRE(inspected.blocks.empty());
    REQUIRE_EQ(inspected.footer.blkx_offset, digamma::format::kNoOffset);
    REQUIRE(digamma::format::ArchiveReader::open_file(archive).ok());
    REQUIRE(test_archive(archive).ok());

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    REQUIRE(std::filesystem::is_directory(extract.out_dir));
}

TEST(empty_files_only_archive) {
    TempTree tree;
    tree.write_text("only/empty.txt", "");
    const std::filesystem::path source = tree.root() / "only";
    const std::filesystem::path archive = tree.root() / "only.v6";
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, AddOptions{}).ok());

    const InspectedArchive inspected = inspect_container(archive);
    REQUIRE(inspected.blocks.empty());

    const Result<std::vector<EntryInfo>> listed = list_archive(archive);
    REQUIRE(listed.ok());
    REQUIRE_EQ(listed.value().size(), std::size_t{2});  // directory + empty file

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    REQUIRE(std::filesystem::exists(extract.out_dir / "only" / "empty.txt"));
    REQUIRE_EQ(std::filesystem::file_size(extract.out_dir / "only" / "empty.txt"), std::uintmax_t{0});
    REQUIRE(test_archive(archive).ok());
}

TEST(many_files_one_solid_block) {
    TempTree tree;
    for (int index = 0; index < 100; ++index) {
        tree.write_text("files/f" + std::to_string(index) + ".txt",
                        "payload " + std::to_string(index) + "\n");
    }
    const std::filesystem::path source = tree.root() / "files";
    const std::filesystem::path archive = tree.root() / "many.v6";
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, AddOptions{}).ok());

    const InspectedArchive inspected = inspect_container(archive);
    REQUIRE_EQ(inspected.blocks.size(), std::size_t{1});

    const Result<std::vector<EntryInfo>> listed = list_archive(archive);
    REQUIRE(listed.ok());
    REQUIRE_EQ(listed.value().size(), std::size_t{101});  // directory + 100 files

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    require_same_tree(source, extract.out_dir / "files");
    REQUIRE(test_archive(archive).ok());
}

TEST(single_file_item_and_exact_block) {
    TempTree tree;
    const std::vector<std::byte> data = pattern_bytes(1u << 20);
    const std::filesystem::path file = tree.write_bytes("exact.bin", data);
    const std::filesystem::path archive = tree.root() / "exact.v6";
    AddOptions options;
    options.block_size = 1u << 20;
    const std::array<std::filesystem::path, 1> items{file};
    REQUIRE(create_archive(archive, items, options).ok());

    const InspectedArchive inspected = inspect_container(archive);
    REQUIRE_EQ(inspected.blocks.size(), std::size_t{1});

    const Result<std::vector<EntryInfo>> listed = list_archive(archive);
    REQUIRE(listed.ok());
    REQUIRE_EQ(listed.value().size(), std::size_t{1});
    REQUIRE_EQ(listed.value()[0].path, std::string("exact.bin"));

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    REQUIRE(read_file(extract.out_dir / "exact.bin") == data);
}

TEST(duplicate_item_names_are_rejected) {
    TempTree tree;
    tree.write_text("a/same.txt", "a");
    tree.write_text("b/same.txt", "b");
    const std::filesystem::path archive = tree.root() / "dup.v6";
    const std::array<std::filesystem::path, 2> items{tree.root() / "a" / "same.txt",
                                                    tree.root() / "b" / "same.txt"};
    const Result<void> created = create_archive(archive, items, AddOptions{});
    REQUIRE(!created.ok());
    REQUIRE_EQ(created.error(), CoreError::kDuplicateEntry);
    REQUIRE(!std::filesystem::exists(archive));

    // The temporary file next to the destination was cleaned up.
    std::size_t children = 0;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(tree.root())) {
        (void)entry;
        ++children;
    }
    REQUIRE_EQ(children, std::size_t{2});
}

TEST(bad_block_size_is_rejected) {
    TempTree tree;
    tree.write_text("f.txt", "x");
    const std::filesystem::path archive = tree.root() / "bad.v6";
    const std::array<std::filesystem::path, 1> items{tree.root() / "f.txt"};

    AddOptions options;
    options.block_size = 1000;  // not a multiple of 4096
    REQUIRE_EQ(create_archive(archive, items, options).error(), CoreError::kInvalidArgument);

    options.block_size = 128u * 1024u;  // below 256 KiB
    REQUIRE_EQ(create_archive(archive, items, options).error(), CoreError::kInvalidArgument);
    REQUIRE(!std::filesystem::exists(archive));
}

TEST(compression_modes) {
    for (const Compression mode :
         {Compression::kStore, Compression::kAuto, Compression::kFast, Compression::kMax}) {
        TempTree tree;
        tree.write_bytes("text/data.txt", pattern_bytes(200 * 1024));
        const std::filesystem::path source = tree.root() / "text";
        const std::filesystem::path archive = tree.root() / "mode.v6";
        AddOptions options;
        options.block_size = 256u * 1024u;
        options.compression = mode;
        const std::array<std::filesystem::path, 1> items{source};
        REQUIRE(create_archive(archive, items, options).ok());

        const InspectedArchive inspected = inspect_container(archive);
        REQUIRE(!inspected.blocks.empty());
        bool any_dglz2 = false;
        bool any_store = false;
        for (const digamma::format::BlockIndexEntry& block : inspected.blocks) {
            any_dglz2 = any_dglz2 || block.codec_id == digamma::format::kCodecDglz2;
            any_store = any_store || block.codec_id == digamma::format::kCodecStore;
        }
        if (mode == Compression::kStore) {
            REQUIRE(!any_dglz2);
            REQUIRE(any_store);
            REQUIRE(inspected.toc.codecs.empty());
        } else {
            REQUIRE(any_dglz2);
        }

        ExtractOptions extract;
        extract.out_dir = tree.root() / "out";
        REQUIRE(extract_archive(archive, extract).ok());
        require_same_tree(source, extract.out_dir / "text");
        REQUIRE(test_archive(archive).ok());
    }
}

TEST(threads_option_is_validated) {
    TempTree tree;
    tree.write_text("f.txt", "x");
    const std::array<std::filesystem::path, 1> items{tree.root() / "f.txt"};
    const std::filesystem::path archive = tree.root() / "a.v6";

    AddOptions options;
    options.threads = 0;
    const Result<void> created = create_archive(archive, items, options);
    REQUIRE(!created.ok());
    REQUIRE_EQ(created.error(), CoreError::kInvalidArgument);

    options.threads = 4;  // accepted, packing stays single-threaded
    REQUIRE(create_archive(archive, items, options).ok());
}

TEST(inspect_archive_reports_metadata) {
    TempTree tree;
    tree.write_text("data/a.txt", "hello");
    tree.write_text("data/b.txt", "world!");
    tree.make_dirs("data/empty");
    const std::filesystem::path source = tree.root() / "data";
    const std::filesystem::path archive = tree.root() / "info.v6";
    AddOptions options;
    options.block_size = 256u * 1024u;
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, options).ok());

    const Result<ArchiveInfo> info = inspect_archive(archive);
    REQUIRE(info.ok());
    const ArchiveInfo& value = info.value();
    REQUIRE_EQ(value.format_version, std::uint16_t{6});
    REQUIRE_EQ(value.min_reader_version, std::uint16_t{6});
    REQUIRE_EQ(value.creator_name, std::optional<std::string>("Digamma"));
    REQUIRE_EQ(value.creator_version, std::optional<std::string>(digamma::kVersion));
    REQUIRE_EQ(value.compression_mode, std::optional<std::string>("fast"));
    REQUIRE(value.os.has_value());
#ifdef _WIN32
    REQUIRE_EQ(*value.os, std::uint8_t{1});
#endif
    REQUIRE(value.created_ns.has_value());
    REQUIRE(*value.created_ns > 0);
    REQUIRE_EQ(value.block_count, std::uint64_t{1});
    REQUIRE_EQ(value.entry_count, std::uint64_t{4});  // dir + 2 files + empty dir
    REQUIRE_EQ(value.file_count, std::uint64_t{2});
    REQUIRE_EQ(value.dir_count, std::uint64_t{2});
    REQUIRE_EQ(value.other_count, std::uint64_t{0});
    REQUIRE_EQ(value.total_size_original, std::uint64_t{11});
    REQUIRE(value.total_size_payload > 0);
    REQUIRE(value.solid);
    REQUIRE(!value.streamed);
    REQUIRE_EQ(value.block_alignment, std::uint32_t{4096});
    REQUIRE_EQ(value.default_block_size, std::uint32_t{256u * 1024u});
}

TEST(progress_events_cover_blocks) {
    TempTree tree;
    tree.write_bytes("data/random.bin", random_bytes(1024 * 1024, 5));
    const std::filesystem::path source = tree.root() / "data";
    const std::filesystem::path archive = tree.root() / "progress.v6";

    std::vector<ProgressEvent> pack_events;
    AddOptions options;
    options.block_size = 256u * 1024u;
    options.progress = [&](const ProgressEvent& event) { pack_events.push_back(event); };
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, options).ok());

    const InspectedArchive inspected = inspect_container(archive);
    REQUIRE_EQ(inspected.blocks.size(), std::size_t{4});
    REQUIRE(!pack_events.empty());
    for (std::size_t index = 1; index < pack_events.size(); ++index) {
        REQUIRE(pack_events[index].entries_done >= pack_events[index - 1].entries_done);
        REQUIRE(pack_events[index].bytes_done >= pack_events[index - 1].bytes_done);
        REQUIRE(pack_events[index].block_index >= pack_events[index - 1].block_index);
    }
    std::vector<bool> pack_seen(inspected.blocks.size(), false);
    for (const ProgressEvent& event : pack_events) {
        if (event.block_index < pack_seen.size()) {
            pack_seen[event.block_index] = true;
        }
    }
    for (const bool flag : pack_seen) {
        REQUIRE(flag);
    }
    REQUIRE_EQ(pack_events.back().bytes_done, std::uint64_t{1024 * 1024});
    REQUIRE_EQ(pack_events.back().entries_done, std::uint64_t{1});

    std::vector<ProgressEvent> extract_events;
    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    extract.progress = [&](const ProgressEvent& event) { extract_events.push_back(event); };
    REQUIRE(extract_archive(archive, extract).ok());
    REQUIRE(!extract_events.empty());
    for (std::size_t index = 1; index < extract_events.size(); ++index) {
        REQUIRE(extract_events[index].bytes_done >= extract_events[index - 1].bytes_done);
        REQUIRE(extract_events[index].block_index >= extract_events[index - 1].block_index);
    }
    std::vector<bool> extract_seen(inspected.blocks.size(), false);
    for (const ProgressEvent& event : extract_events) {
        if (event.block_index < extract_seen.size()) {
            extract_seen[event.block_index] = true;
        }
    }
    for (const bool flag : extract_seen) {
        REQUIRE(flag);
    }
    REQUIRE_EQ(extract_events.back().entries_done, extract_events.back().entries_total);
    REQUIRE_EQ(extract_events.back().bytes_done, std::uint64_t{1024 * 1024});

    std::vector<ProgressEvent> verify_events;
    TestOptions test_options;
    test_options.progress = [&](const ProgressEvent& event) { verify_events.push_back(event); };
    REQUIRE(test_archive(archive, test_options).ok());
    REQUIRE_EQ(verify_events.size(), std::size_t{4});
    for (std::size_t index = 0; index < verify_events.size(); ++index) {
        REQUIRE_EQ(verify_events[index].block_index, static_cast<std::uint64_t>(index));
        if (index > 0) {
            REQUIRE(verify_events[index].bytes_done >= verify_events[index - 1].bytes_done);
        }
    }
    REQUIRE_EQ(verify_events.back().bytes_done, verify_events.back().bytes_total);
}

TEST(cancellation_writer) {
    TempTree tree;
    tree.write_bytes("data/random.bin", random_bytes(1024 * 1024, 9));
    const std::filesystem::path source = tree.root() / "data";
    const std::filesystem::path archive = tree.root() / "cancel.v6";

    std::atomic_bool cancel{false};
    std::size_t events = 0;
    AddOptions options;
    options.block_size = 256u * 1024u;
    options.progress = [&](const ProgressEvent&) {
        ++events;
        cancel = true;
    };
    options.cancel = &cancel;
    const std::array<std::filesystem::path, 1> items{source};
    const Result<void> created = create_archive(archive, items, options);
    REQUIRE(!created.ok());
    REQUIRE_EQ(created.error(), CoreError::kInterrupted);
    REQUIRE_EQ(events, std::size_t{1});
    REQUIRE(!std::filesystem::exists(archive));

    // Only the source directory is left: the temporary archive is gone.
    std::size_t children = 0;
    for (const std::filesystem::directory_entry& item :
         std::filesystem::directory_iterator(tree.root())) {
        (void)item;
        ++children;
    }
    REQUIRE_EQ(children, std::size_t{1});
}

TEST(dglz_parameters_from_codec_table) {
    struct Case {
        std::uint8_t lanes;
        std::uint8_t segment_shift;
    };
    const std::array<Case, 3> cases{Case{1, 16}, Case{32, 16}, Case{8, 0}};
    for (const Case& item : cases) {
        TempTree tree;
        const std::vector<std::byte> data = pattern_bytes(100 * 1024);

        digamma::codec::dglz::Config config;
        config.lanes = item.lanes;
        config.segment_shift = item.segment_shift;
        digamma::codec::dglz::CodecParams params;
        params.lanes = item.lanes;
        params.segment_shift = item.segment_shift;
        const std::vector<std::byte> table_params = digamma::codec::dglz::encode_params(params);

        const std::filesystem::path archive = tree.root() / "params.v6";
        write_file(archive, build_dglz_archive(data, config, table_params));

        ExtractOptions extract;
        extract.out_dir = tree.root() / "out";
        REQUIRE(extract_archive(archive, extract).ok());
        REQUIRE(read_file(extract.out_dir / "data.bin") == data);
        REQUIRE(test_archive(archive).ok());

        const Result<ArchiveInfo> info = inspect_archive(archive);
        REQUIRE(info.ok());
        REQUIRE_EQ(info.value().codecs.size(), std::size_t{1});
        REQUIRE_EQ(info.value().codecs[0].version, std::uint8_t{1});
    }
}

TEST(dglz_defaults_without_codec_table) {
    TempTree tree;
    const std::vector<std::byte> data = pattern_bytes(80 * 1024);
    const std::filesystem::path archive = tree.root() / "defaults.v6";
    write_file(archive, build_dglz_archive(data, digamma::codec::dglz::Config{}, {}));

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    REQUIRE(read_file(extract.out_dir / "data.bin") == data);
    REQUIRE(test_archive(archive).ok());
}

TEST(dglz_empty_codec_table_params_use_defaults) {
    TempTree tree;
    const std::vector<std::byte> data = pattern_bytes(80 * 1024);
    const digamma::codec::dglz::Result compressed =
        digamma::codec::dglz::compress(data, digamma::codec::dglz::Config{});
    REQUIRE(compressed.ok());

    // A DGLZ entry with an empty parameter block: the codec is listed but says
    // nothing, so the v1 defaults apply (params_required is false).
    const std::vector<ManualCodecEntry> codecs{
        ManualCodecEntry{digamma::format::kCodecDglz, "dglz", {}}};
    const std::filesystem::path archive = tree.root() / "empty-params.v6";
    write_file(archive,
               build_manual_archive(data, digamma::format::kCodecDglz, compressed.bytes, codecs));

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    REQUIRE(read_file(extract.out_dir / "data.bin") == data);
    REQUIRE(test_archive(archive).ok());
}

TEST(dglz_parameter_mismatch_is_rejected) {
    TempTree tree;
    const std::vector<std::byte> data = pattern_bytes(100 * 1024);
    digamma::codec::dglz::CodecParams params;
    params.lanes = 1;  // the payload was encoded with the default 8 lanes
    const std::filesystem::path archive = tree.root() / "mismatch.v6";
    write_file(archive, build_dglz_archive(data, digamma::codec::dglz::Config{},
                                           digamma::codec::dglz::encode_params(params)));

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    const Result<void> result = extract_archive(archive, extract);
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error(), CoreError::kCodecError);
}

TEST(dglz_invalid_codec_table_params_are_rejected) {
    TempTree tree;
    const std::vector<std::byte> data = pattern_bytes(64 * 1024);
    const std::vector<std::byte> garbage{std::byte{1}, std::byte{2}};
    const std::filesystem::path archive = tree.root() / "garbage.v6";
    write_file(archive, build_dglz_archive(data, digamma::codec::dglz::Config{}, garbage));

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    const Result<void> result = extract_archive(archive, extract);
    REQUIRE(!result.ok());
    REQUIRE_EQ(result.error(), CoreError::kCodecError);
}

TEST(unsupported_checksum_policy) {
    TempTree tree;
    const std::vector<std::byte> data = random_bytes(512 * 1024, 13);
    tree.write_bytes("data/random.bin", data);
    const std::filesystem::path source = tree.root() / "data";
    const std::filesystem::path archive = tree.root() / "a.v6";
    AddOptions add;
    add.block_size = 256u * 1024u;
    const std::array<std::filesystem::path, 1> items{source};
    REQUIRE(create_archive(archive, items, add).ok());
    patch_block_checksum_alg(archive, 0, 4);  // reserved BLAKE3-32

    // `l`: structures only, the payload is not touched.
    REQUIRE(list_archive(archive).ok());

    // Default extract: succeeds with a warning in the status message.
    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    const Result<void> extracted = extract_archive(archive, extract);
    REQUIRE(extracted.ok());
    REQUIRE(!extracted.status().message().empty());
    REQUIRE(read_file(extract.out_dir / "data/random.bin") == data);

    // Strict extract: the unverifiable block is an error.
    ExtractOptions strict = extract;
    strict.out_dir = tree.root() / "strict";
    strict.strict_checksums = true;
    const Result<void> refused = extract_archive(archive, strict);
    REQUIRE(!refused.ok());
    REQUIRE_EQ(refused.error(), CoreError::kUnsupportedEntry);

    // `t` counts the block as unverified.
    const Result<TestReport> report = test_archive_report(archive);
    REQUIRE(report.ok());
    REQUIRE_EQ(report.value().blocks_unverified, std::uint64_t{1});
    REQUIRE_EQ(report.value().blocks_checked, std::uint64_t{1});
    REQUIRE_EQ(report.value().bytes_checked, std::uint64_t{256 * 1024});
    REQUIRE(!report.value().checksums_complete);

    // Strict `t`: error instead of a silent skip.
    TestOptions strict_test;
    strict_test.strict_checksums = true;
    const Result<void> failed = test_archive(archive, strict_test);
    REQUIRE(!failed.ok());
    REQUIRE_EQ(failed.error(), CoreError::kUnsupportedEntry);
}

TEST(unknown_block_codec_is_rejected) {
    TempTree tree;
    const std::vector<std::byte> data = pattern_bytes(64 * 1024);
    constexpr std::uint16_t kUnknownCodec = 0x12;

    // A block using an unregistered codec id, with a table entry for it.
    {
        const std::vector<ManualCodecEntry> codecs{
            ManualCodecEntry{kUnknownCodec, "unknown", {std::byte{2}, std::byte{8}, std::byte{12}}}};
        const std::filesystem::path archive = tree.root() / "with-table.v6";
        write_file(archive, build_manual_archive(data, kUnknownCodec, data, codecs));

        // Listing only reads structures, so it still works...
        REQUIRE(list_archive(archive).ok());
        const Result<ArchiveInfo> info = inspect_archive(archive);
        REQUIRE(info.ok());
        REQUIRE_EQ(info.value().codecs.size(), std::size_t{1});
        REQUIRE_EQ(info.value().codecs[0].codec_id, kUnknownCodec);
        REQUIRE_EQ(info.value().codecs[0].name, std::string("unknown"));
        REQUIRE_EQ(info.value().codecs[0].version, std::uint8_t{2});

        // ...but decoding reports the unsupported codec, not a corruption.
        ExtractOptions extract;
        extract.out_dir = tree.root() / "out1";
        const Result<void> extracted = extract_archive(archive, extract);
        REQUIRE(!extracted.ok());
        REQUIRE_EQ(extracted.error(), CoreError::kUnsupportedEntry);

        const Result<TestReport> report = test_archive_report(archive);
        REQUIRE(!report.ok());
        REQUIRE_EQ(report.error(), CoreError::kUnsupportedEntry);
    }

    // The same block without any codec table entry.
    {
        const std::filesystem::path archive = tree.root() / "without-table.v6";
        write_file(archive, build_manual_archive(data, kUnknownCodec, data, {}));
        ExtractOptions extract;
        extract.out_dir = tree.root() / "out2";
        const Result<void> extracted = extract_archive(archive, extract);
        REQUIRE(!extracted.ok());
        REQUIRE_EQ(extracted.error(), CoreError::kUnsupportedEntry);
    }
}

TEST(resources_and_rans_metrics) {
    TempTree tree;
    // Large enough for the rANS backend thresholds of the DGLZ decoder
    // (>= 512 KiB compressed payload, >= 1 MiB raw), still compressible so the
    // block is DGLZ and not STORE. The codec is explicit: this test checks the
    // DGLZ v1 rANS backend metrics; DGLZ2 reports through its own block backend.
    std::vector<std::byte> data = random_bytes(1536 * 1024, 21);
    const std::vector<std::byte> compressible = pattern_bytes(256 * 1024);
    std::copy(compressible.begin(), compressible.end(), data.begin());
    tree.write_bytes("text/data.bin", data);
    const std::filesystem::path source = tree.root() / "text";
    const std::filesystem::path archive = tree.root() / "a.v6";
    const std::array<std::filesystem::path, 1> items{source};
    AddOptions options;
    options.codec = digamma::format::kCodecDglz;
    REQUIRE(create_archive(archive, items, options).ok());

    // Forcing the CPU (device = -1) behaves exactly like the default.
    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    extract.resources.device = -1;
    REQUIRE(extract_archive(archive, extract).ok());
    require_same_tree(source, extract.out_dir / "text");

    TestOptions test_options;
    test_options.resources.device = -1;
    const Result<TestReport> report = test_archive_report(archive, test_options);
    REQUIRE(report.ok());
    // The DGLZ archive really went through the rANS backend.
    REQUIRE(report.value().rans_calls > 0);
    REQUIRE(report.value().rans_frames > 0);
    REQUIRE(report.value().rans_raw_bytes > 0);
    REQUIRE(!report.value().rans_backend.empty());

    // Device-aware: when a CUDA device is really available, index 0 must work;
    // without one, an explicit GPU request is refused. An index that cannot
    // exist is refused when the backend could enumerate. enumerate() reports
    // kNotAvailable when the build has no driver/device (e.g. CUDA CI without
    // a GPU) and other errors on a broken device: both are a skip, because the
    // error a GPU request would produce is backend-specific.
    std::vector<DeviceResources> devices;
    const std::unique_ptr<ResourceBackend> probe = make_resource_backend();
    const ResourceError enumerated = probe->enumerate(devices);

    // Invalid limits are rejected before any work is done; this check does not
    // depend on a device.
    AddOptions invalid;
    invalid.resources.vram_bytes = 0;
    REQUIRE_EQ(create_archive(tree.root() / "invalid.v6", items, invalid).error(),
               CoreError::kInvalidArgument);

    if (enumerated != ResourceError::kOk) {
        std::printf("[ SKIP ] resources_and_rans_metrics: device probe failed (%s)\n",
                    to_string(enumerated));
        return;
    }

    const bool gpu_available = !devices.empty();
    if (!gpu_available) {
        std::printf("[ SKIP ] resources_and_rans_metrics: no CUDA device available\n");
    }

    ExtractOptions gpu = extract;
    gpu.out_dir = tree.root() / "gpu";
    gpu.resources.device = 0;
    const Result<void> selected = extract_archive(archive, gpu);
    if (gpu_available) {
        REQUIRE(selected.ok());
        REQUIRE(read_file(gpu.out_dir / "text" / "data.bin") == data);
    } else {
        REQUIRE(!selected.ok());
        REQUIRE_EQ(selected.error(), CoreError::kInvalidArgument);
    }

    TestOptions gpu_test;
    gpu_test.resources.device = 0;
    const Result<TestReport> selected_test = test_archive_report(archive, gpu_test);
    if (gpu_available) {
        REQUIRE(selected_test.ok());
        REQUIRE(selected_test.value().rans_frames > 0);
    } else {
        REQUIRE(!selected_test.ok());
        REQUIRE_EQ(selected_test.error(), CoreError::kInvalidArgument);
    }

    ExtractOptions missing = extract;
    missing.out_dir = tree.root() / "gpu1000";
    missing.resources.device = 1000;  // no machine has this many devices
    const Result<void> refused = extract_archive(archive, missing);
    REQUIRE(!refused.ok());
    REQUIRE_EQ(refused.error(), CoreError::kInvalidArgument);

    // The writer is CPU-only: it resolves a CPU snapshot, so a GPU index is
    // accepted but never reserves VRAM (and never requires a GPU).
    AddOptions add;
    add.resources.device = 0;
    const Result<void> add_result = create_archive(tree.root() / "gpu.v6", items, add);
    REQUIRE(add_result.ok());
    REQUIRE(std::filesystem::exists(tree.root() / "gpu.v6"));
}
