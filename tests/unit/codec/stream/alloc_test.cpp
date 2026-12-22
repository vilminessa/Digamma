// The stream and batch constructors must not allocate: they run here while the
// global allocation functions fail every request of 64 bytes or more. A
// constructor that allocates would throw inside noexcept and terminate the
// test binary. A positive control proves the replacement is active, and the
// threshold is restored by RAII.

#include <cstddef>
#include <cstdlib>
#include <new>
#include <span>
#include <vector>

#include "stream_test_support.hpp"
#include "workspace.hpp"  // src/codec/dglz2/workspace.hpp (internal)

namespace {

constexpr std::size_t kNeverFail = static_cast<std::size_t>(-1);
std::size_t g_fail_threshold = kNeverFail;

// Fails every allocation of at least `threshold` bytes while it lives and
// restores the previous threshold on destruction (also when a REQUIRE throws).
class FailWindow {
public:
    explicit FailWindow(std::size_t threshold) noexcept : previous_(g_fail_threshold) {
        g_fail_threshold = threshold;
    }
    ~FailWindow() {
        g_fail_threshold = previous_;
    }
    FailWindow(const FailWindow&) = delete;
    FailWindow& operator=(const FailWindow&) = delete;

private:
    std::size_t previous_;
};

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
    bool no_block = false;
    bool empty_store = false;
    bool canary_threw = false;
    {
        // The MSVC debug STL allocates small internal container proxies while a
        // container is constructed, so only real (>= 64 byte) allocations fail
        // here: a block buffer of any codec is far above that.
        FailWindow window(64);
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
            no_block = !v1.next(block);
            empty_store = store.pending_size() == 0 && !store.has_pending();
        }
        // Positive control: the failing allocator is actually in effect.
        try {
            void* pointer = ::operator new(128);
            ::operator delete(pointer);
        } catch (const std::bad_alloc&) {
            canary_threw = true;
        }
    }
    REQUIRE(no_block);
    REQUIRE(empty_store);
    REQUIRE(canary_threw);
    // The threshold is back to normal.
    void* pointer = ::operator new(128);
    ::operator delete(pointer);
}

TEST(workspace_reuse_does_not_allocate) {
    // Prime every buffer of the workspace and of the per-thread entropy
    // backend with one full decode...
    const std::vector<std::byte> input = text_bytes(16384);
    const dglz2::CodecParams params = dglz2::params_of(dglz2::Config{});
    const dglz2::Result payload = dglz2::compress(input);
    REQUIRE_EQ(payload.status, Status::kOk);
    dglz2::DecodeWorkspace workspace;
    std::vector<std::byte> out(input.size());
    REQUIRE_EQ(dglz2::decompress_into(payload.bytes, out, params, 16u << 20, workspace),
               Status::kOk);
    REQUIRE(out == input);

    // ... then the same block again while every allocation of 64 bytes or
    // more fails: a workspace that really reuses its buffers needs none.
    bool decoded_ok = false;
    {
        FailWindow window(64);
        decoded_ok =
            dglz2::decompress_into(payload.bytes, out, params, 16u << 20, workspace) == Status::kOk;
    }
    REQUIRE(decoded_ok);
    REQUIRE(out == input);
}
