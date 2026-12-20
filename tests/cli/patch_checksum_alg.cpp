// Patches the checksum algorithm of the first BLKX record to a reserved value
// and refreshes the BLKX chunk CRC. This simulates an archive written by a
// newer build whose checksum algorithm this one does not implement; the CLI
// integration test uses it to exercise --strict-checksums.
//
// Usage: dgm_patch_checksum_alg <archive> [algorithm]

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include "digamma/format/chunk.hpp"
#include "digamma/format/constants.hpp"
#include "digamma/format/footer.hpp"
#include "digamma/util/byte_io.hpp"
#include "digamma/util/crc32c.hpp"

namespace {

std::vector<std::byte> read_file(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return {};
    }
    const std::streamoff size = stream.tellg();
    if (size <= 0) {
        return {};
    }
    std::vector<std::byte> data(static_cast<std::size_t>(size));
    stream.seekg(0, std::ios::beg);
    stream.read(reinterpret_cast<char*>(data.data()), size);
    return stream ? data : std::vector<std::byte>{};
}

bool write_file(const std::filesystem::path& path, std::span<const std::byte> data) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) {
        return false;
    }
    stream.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(stream);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        return 2;
    }
    const std::filesystem::path path = argv[1];
    const std::uint32_t algorithm =
        argc > 2 ? static_cast<std::uint32_t>(std::stoul(argv[2])) : 2u;

    std::vector<std::byte> bytes = read_file(path);
    if (bytes.empty()) {
        return 1;
    }

    const auto footer = digamma::format::find_footer(bytes);
    if (!footer.ok() || footer.value().footer.blkx_offset == digamma::format::kNoOffset) {
        return 1;
    }

    const std::uint64_t blkx_offset = footer.value().footer.blkx_offset;
    const auto chunk = digamma::format::read_chunk(bytes, blkx_offset, false);
    if (!chunk.ok() || chunk.value().payload.size() < digamma::format::kBlockIndexEntrySize) {
        return 1;
    }

    const std::size_t payload_offset =
        static_cast<std::size_t>(blkx_offset) + digamma::format::kChunkHeaderSize;
    const std::size_t payload_size = chunk.value().payload.size();

    // checksum_alg sits at 0x14 of a BlockIndexEntry.
    digamma::util::store_u32_le(bytes.data() + payload_offset + 0x14, algorithm);

    const std::uint32_t crc =
        digamma::util::crc32c(std::span<const std::byte>(bytes).subspan(payload_offset, payload_size));
    // The BLKX chunk CRC is stored right after the FourCC/class/size/flags
    // fields of the chunk header.
    digamma::util::store_u32_le(bytes.data() + static_cast<std::size_t>(blkx_offset) + 0x18, crc);

    return write_file(path, bytes) ? 0 : 1;
}
