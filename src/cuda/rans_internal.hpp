#pragma once

// Internal bridge between the host-side rANS orchestration (rans.cpp) and the
// kernel launcher (kernels/rans_decode.cu).

#include <cstdint>

#include <cuda_runtime.h>

namespace digamma::cuda::detail {

// 16 bytes per frame, matching the device layout.
struct RansFrameDesc {
    std::uint32_t header_offset;   // byte offset into the header arena
    std::uint32_t payload_offset;  // byte offset into the payload arena
    std::uint32_t out_offset;      // byte offset into the output buffer
    std::uint32_t raw_size;        // symbols to decode for this frame
};

struct RansLaunchArgs {
    const std::uint16_t* freq = nullptr;          // 256 frequencies, sum = 4096
    std::uint32_t lanes = 0;                      // 1..32
    const RansFrameDesc* frames = nullptr;        // device
    std::uint32_t frame_count = 0;
    const std::uint32_t* header_arena = nullptr;  // device, u32 aligned
    const std::uint8_t* payload_arena = nullptr;  // device
    std::uint8_t* output = nullptr;               // device
    std::uint8_t* statuses = nullptr;             // device, one byte per frame
    cudaStream_t stream = nullptr;
    int block_size = 256;                        // threads per CTA: 128/256/512
};

// Launches the decode kernel. Returns the CUDA status of the launch.
[[nodiscard]] cudaError_t rans_decode_launch(const RansLaunchArgs& args);

// 16 bytes per frame, matching the device layout.
struct RansEncodeDesc {
    std::uint32_t symbol_offset;  // byte offset into the symbol arena
    std::uint32_t out_offset;     // byte offset of the serialised frame
    std::uint32_t raw_size;       // symbols to encode for this frame
    std::uint32_t reserved;
};

struct RansEncodeLaunchArgs {
    const std::uint16_t* freq = nullptr;    // 256 frequencies, sum = 4096
    const std::uint32_t* magic = nullptr;   // 256 reciprocals (0 when unused)
    std::uint32_t lanes = 0;                // 1..32
    const RansEncodeDesc* frames = nullptr; // device
    std::uint32_t frame_count = 0;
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

}  // namespace digamma::cuda::detail
