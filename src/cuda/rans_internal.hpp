#pragma once

// Internal bridge between the host-side rANS orchestration (rans.cpp) and the
// kernel launchers (kernels/rans_decode.cu, kernels/rans_encode.cu).

#include <cstdint>

#include <cuda_runtime.h>

namespace digamma::cuda::detail {

// One CTA's slice of the batch. The host groups frames by table index and
// splits every group into CTA-sized chunks, so a CTA only ever works with one
// frequency table.
struct RansBlockDesc {
    std::uint32_t frame_base;   // first frame of the slice (kernel order)
    std::uint32_t frame_count;  // frames in the slice
    std::uint32_t table_index;  // frequency table shared by those frames
    std::uint32_t reserved;
};

// Decode frame descriptor (20 bytes). `frame_index` is the caller's frame
// index, used to write statuses back in the original order.
struct RansFrameDesc {
    std::uint32_t header_offset;   // byte offset into the header arena
    std::uint32_t payload_offset;  // byte offset into the payload arena
    std::uint32_t out_offset;      // byte offset into the output buffer
    std::uint32_t raw_size;        // symbols to decode for this frame
    std::uint32_t frame_index;     // caller's index
};

struct RansLaunchArgs {
    const std::uint16_t* freq = nullptr;          // table_count * 256 entries
    const RansBlockDesc* blocks = nullptr;        // device, one per CTA
    std::uint32_t block_count = 0;
    std::uint32_t lanes = 0;                      // 1..32
    const RansFrameDesc* frames = nullptr;        // device, kernel order
    const std::uint32_t* header_arena = nullptr;  // device, u32 aligned
    const std::uint8_t* payload_arena = nullptr;  // device
    std::uint8_t* output = nullptr;               // device
    std::uint8_t* statuses = nullptr;             // device, one byte per frame
    cudaStream_t stream = nullptr;
    int block_size = 256;                        // threads per CTA: 128/256/512
};

// Launches the decode kernel. Returns the CUDA status of the launch.
[[nodiscard]] cudaError_t rans_decode_launch(const RansLaunchArgs& args);

// Encode frame descriptor (16 bytes). `frame_index` is the caller's frame
// index, used to store states and lengths in the original order.
struct RansEncodeDesc {
    std::uint32_t symbol_offset;  // byte offset into the symbol arena
    std::uint32_t out_offset;     // byte offset of the serialised frame
    std::uint32_t raw_size;       // symbols to encode for this frame
    std::uint32_t frame_index;    // caller's index
};

struct RansEncodeLaunchArgs {
    const std::uint16_t* freq = nullptr;    // table_count * 256 entries
    const std::uint32_t* magic = nullptr;   // table_count * 256 reciprocals
    std::uint32_t lanes = 0;                // 1..32
    const RansBlockDesc* blocks = nullptr;  // device, one per CTA
    std::uint32_t block_count = 0;
    const RansEncodeDesc* frames = nullptr; // device, kernel order
    const std::uint8_t* symbols = nullptr;  // device, concatenated frame symbols
    std::uint8_t* payload = nullptr;        // device, caller's output buffer
    std::uint32_t* states = nullptr;        // device, lanes per frame
    std::uint32_t* lengths = nullptr;       // device, lanes per frame
    std::uint32_t* error = nullptr;         // device, bit 1 = zero freq,
                                           //         bit 2 = pass mismatch,
                                           //         bit 4 = region mismatch
    cudaStream_t stream = nullptr;
    int block_size = 256;                  // threads per CTA: 128/256/512
};

// Launches the encode kernel. Returns the CUDA status of the launch.
[[nodiscard]] cudaError_t rans_encode_launch(const RansEncodeLaunchArgs& args);

// Context-modelled LIT variants (the DGLZ2 literal stream): the frequency
// table is chosen per symbol by the previous literal, so the model is a small
// set of tables instead of one. `freq` holds the tables of the present
// contexts only, in increasing context order, 256 u16 each.
struct RansEncodeLitLaunchArgs {
    const std::uint16_t* freq = nullptr;    // present contexts only, 256 u16 each
    std::uint8_t ctx_bits = 0;              // 0..3
    std::uint8_t presence = 0;              // bit c: context c has a table
    std::uint32_t lanes = 0;                // 1..32
    const RansBlockDesc* blocks = nullptr;  // device, one per CTA
    std::uint32_t block_count = 0;
    const RansEncodeDesc* frames = nullptr; // device, kernel order
    const std::uint8_t* symbols = nullptr;  // device, concatenated frame symbols
    std::uint8_t* payload = nullptr;        // device, caller's output slots
    std::uint32_t* states = nullptr;        // device, lanes per frame
    std::uint32_t* lengths = nullptr;       // device, lanes per frame
    std::uint32_t* error = nullptr;         // device, bit 1 = bad context/freq,
                                           //         bit 2 = pass mismatch,
                                           //         bit 4 = region mismatch
    cudaStream_t stream = nullptr;
    int block_size = 256;                  // threads per CTA: 128/256/512
};

// Launches the LIT encode kernel. Returns the CUDA status of the launch.
[[nodiscard]] cudaError_t rans_encode_lit_launch(const RansEncodeLitLaunchArgs& args);

// Entropy model building of one DGLZ2 block: per-stream and per-context
// histograms (kernel 1), then the exact CPU normalize() over them (kernel 2).
struct RansModelLaunchArgs {
    const std::uint8_t* streams[8] = {};          // device token streams
    std::uint32_t stream_sizes[8] = {};
    const std::uint32_t* lit_segments = nullptr;  // device, per-segment literal counts
    std::uint32_t lit_segment_count = 0;
    std::uint8_t ctx_bits = 0;
    std::uint64_t* stream_histogram = nullptr;    // device [8][256]
    std::uint64_t* context_histogram = nullptr;   // device [8][256]
    std::uint16_t* stream_freq = nullptr;         // device [8][256]
    std::uint16_t* context_freq = nullptr;        // device [8][256]
    std::uint32_t* error = nullptr;               // device, 1 = normalize failed
    cudaStream_t stream = nullptr;
};

// Histograms: one CTA per stream and one CTA per LIT segment. The histograms
// must be zeroed by the caller; integer atomics make the counts independent of
// the CTA order.
[[nodiscard]] cudaError_t rans_model_histogram_launch(const RansModelLaunchArgs& args);

// Normalizes the histograms into frequency tables with the CPU algorithm.
[[nodiscard]] cudaError_t rans_model_normalize_launch(const RansModelLaunchArgs& args);

struct RansDecodeLitLaunchArgs {
    const std::uint16_t* freq = nullptr;    // present contexts only, 256 u16 each
    std::uint8_t ctx_bits = 0;              // 0..3
    std::uint8_t presence = 0;              // bit c: context c has a table
    std::uint32_t lanes = 0;                // 1..32
    const RansBlockDesc* blocks = nullptr;  // device, one per CTA
    std::uint32_t block_count = 0;
    const RansFrameDesc* frames = nullptr;  // device, kernel order
    const std::uint32_t* header_arena = nullptr;  // device, u32 aligned
    const std::uint8_t* payload_arena = nullptr;  // device
    std::uint8_t* output = nullptr;         // device
    std::uint8_t* statuses = nullptr;       // device, one byte per frame
    cudaStream_t stream = nullptr;
    int block_size = 256;                  // threads per CTA: 128/256/512
};

// Launches the LIT decode kernel. Returns the CUDA status of the launch.
[[nodiscard]] cudaError_t rans_decode_lit_launch(const RansDecodeLitLaunchArgs& args);

// One block of the LZ reconstruction kernel: the eight entropy-decoded token
// streams already live on the device.
struct RansReconstructBlock {
    const std::uint8_t* streams[8] = {};  // device pointers, one per stream
    std::uint32_t stream_sizes[8] = {};
    std::uint8_t* output = nullptr;       // device, raw_size bytes
    std::uint32_t raw_size = 0;
    std::uint32_t window = 0;             // effective window
    std::uint8_t rep = 0;                 // block header REP flag
    std::uint8_t* status = nullptr;       // device, one codec::Status byte
};

struct RansReconstructLaunchArgs {
    const RansReconstructBlock* blocks = nullptr;  // device array, one per CTA
    std::uint32_t block_count = 0;
    cudaStream_t stream = nullptr;
    int block_size = 256;  // threads per CTA: 128/256/512
};

// Launches the LZ reconstruction kernel (one CTA per block). Returns the CUDA
// status of the launch.
[[nodiscard]] cudaError_t rans_reconstruct_launch(const RansReconstructLaunchArgs& args);

}  // namespace digamma::cuda::detail
