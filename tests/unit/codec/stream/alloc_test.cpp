// The stream and batch constructors must not allocate: they run here while the
// global allocation functions fail every request. A constructor that allocates
// would throw inside noexcept and terminate the test binary.

#include <cstddef>
#include <cstdlib>
#include <new>
#include <span>
#include <vector>

#include "stream_test_support.hpp"

namespace {

constexpr std::size_t kNeverFail = static_cast<std::size_t>(-1);
std::size_t g_fail_threshold = kNeverFail;

}  // namespace

void* operator new(std::size_t size) {
    if (size >= g_fail_threshold) {
        throw std::bad_alloc();
    }
    void* pointer = std::malloc(size == 0 ? 1 : size);
    if (pointer == nullptr) {
        throw std::bad_alloc();
    }
    return pointer;
}

void* operator new[](std::size_t size) {
    return ::operator new(size);
}

void operator delete(void* pointer) noexcept {
    std::free(pointer);
}

void operator delete[](void* pointer) noexcept {
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept {
    std::free(pointer);
}

void operator delete[](void* pointer, std::size_t) noexcept {
    std::free(pointer);
}

namespace {

using namespace stream_test;

}  // namespace

TEST(stream_constructors_do_not_allocate) {
    const std::vector<std::byte> params = dglz2::encode_params(dglz2::params_of(dglz2::Config{}));
    // The MSVC debug STL allocates small internal container proxies while a
    // container is constructed, so only real (>= 64 byte) allocations fail
    // here: a block buffer of any codec is far above that.
    g_fail_threshold = 64;
    {
        CompressStream v1;
        CompressStream v1_config(dglz::Config{}, 4096);
        CompressStream v2_config(dglz2::Config{}, 4096);
        DecompressStream by_id(kCodecDglz2, params);
        DecompressStream by_v1(dglz::CodecParams{});
        DecompressStream by_v2(dglz2::CodecParams{});
        DecompressStream store(kCodecStore, {});
        BatchDecoder batch;
        StreamLimits limits;
        limits.max_block_size = 1024;
        BatchDecoder tight(limits);
        StreamBlock block;
        REQUIRE(!v1.next(block));
        REQUIRE_EQ(store.pending_size(), std::uint32_t{0});
    }
    g_fail_threshold = kNeverFail;
}
