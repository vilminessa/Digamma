// End-to-end registry tests: an archive whose block uses codec 0x11 is decoded
// through digamma_core, which dispatches to the DGLZ2 registry entry.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "dglz2_test_support.hpp"
#include "digamma/codec/dglz2/params.hpp"
#include "digamma/core/errors.hpp"
#include "digamma/core/reader.hpp"
#include "digamma/core/writer.hpp"
#include "test.hpp"
#include "test_util.hpp"

using namespace digamma::core;
using namespace roundtrip_test;

namespace {

using dglz2_test::compress_ok;
using dglz2_test::Config;
using dglz2_test::params_of;
using digamma::codec::dglz2::encode_params;

constexpr std::uint16_t kDglz2Id = 0x11;

}  // namespace

TEST(registry_dglz2_archive_roundtrip) {
    TempTree tree;
    const std::vector<std::byte> data = pattern_bytes(200 * 1024);
    const Config config;
    const std::vector<std::byte> payload = compress_ok(data, config);
    const std::vector<std::byte> params = encode_params(params_of(config));
    const std::vector<ManualCodecEntry> codecs{ManualCodecEntry{kDglz2Id, "dglz2", params}};

    const std::filesystem::path archive = tree.root() / "dglz2.v6";
    write_file(archive, build_manual_archive(data, kDglz2Id, payload, codecs));

    const Result<ArchiveInfo> info = inspect_archive(archive);
    REQUIRE(info.ok());
    REQUIRE_EQ(info.value().codecs.size(), std::size_t{1});
    REQUIRE_EQ(info.value().codecs[0].codec_id, kDglz2Id);
    REQUIRE_EQ(info.value().codecs[0].name, std::string("dglz2"));
    REQUIRE_EQ(info.value().codecs[0].version, std::uint8_t{2});

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    REQUIRE(extract_archive(archive, extract).ok());
    REQUIRE(read_file(extract.out_dir / "data.bin") == data);
    REQUIRE(test_archive(archive).ok());
}

TEST(registry_dglz2_requires_codec_table_entry) {
    TempTree tree;
    const std::vector<std::byte> data = pattern_bytes(64 * 1024);
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    const std::filesystem::path archive = tree.root() / "no-params.v6";
    write_file(archive, build_manual_archive(data, kDglz2Id, payload, {}));

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    const Result<void> extracted = extract_archive(archive, extract);
    REQUIRE(!extracted.ok());
    REQUIRE_EQ(extracted.error(), CoreError::kUnsupportedEntry);
}

TEST(registry_dglz2_bad_params_are_a_codec_error) {
    TempTree tree;
    const std::vector<std::byte> data = pattern_bytes(64 * 1024);
    const std::vector<std::byte> payload = compress_ok(data, Config{});
    // Version 1 belongs to DGLZ; DGLZ2 must reject it as unsupported.
    std::vector<std::byte> params = encode_params(params_of(Config{}));
    params[0] = std::byte{1};
    const std::vector<ManualCodecEntry> codecs{ManualCodecEntry{kDglz2Id, "dglz2", params}};
    const std::filesystem::path archive = tree.root() / "bad-params.v6";
    write_file(archive, build_manual_archive(data, kDglz2Id, payload, codecs));

    ExtractOptions extract;
    extract.out_dir = tree.root() / "out";
    const Result<void> extracted = extract_archive(archive, extract);
    REQUIRE(!extracted.ok());
    REQUIRE_EQ(extracted.error(), CoreError::kCodecError);
}
