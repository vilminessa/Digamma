// GPU port of the DGLZ2 MatchFinder + parse(), one thread per block (phase-1
// oracle). The sequential CPU algorithm is reproduced exactly - including the
// cost-aware second pass of the max preset - and the parity tests compare every
// token field against the CPU parser. The pass itself and the price model live
// in lz_pass.cuh, shared with the decision kernel.
//
// Not ported: the optimal DP (ParseMode::kOptimal). ParseParams carries no
// cost/parse mode, so the kernel mirrors the only combination production uses:
// CostMode::kAuto (the priced pass exactly when search_all_reps is set) with
// ParseMode::kGreedy.

#include <cstdint>

#include <cuda_runtime.h>

#include "lz_internal.hpp"
#include "lz_pass.cuh"

namespace digamma::cuda::detail {
namespace {

using lzpass::kNil;
using lzpass::PassParams;
using lzpass::PassResult;

// Exact port of MatchFinder + parse() from src/codec/dglz2/{match_finder,
// parser}.cpp for one block: the hash-chain insert is the only thing the
// shared pass cannot provide by itself.
__device__ void parse_block(const LzParseBlock& block, lzpass::PriceModel& prices,
                            lzpass::Histograms& histograms) {
    const std::uint8_t* const data = block.data;
    const std::uint32_t total = block.size;
    std::uint32_t* const head = block.head;
    std::uint32_t* const head4 = block.head4;
    std::uint32_t* const prev = block.prev;
    const std::uint32_t hash4_bits = block.hash_bits - 2;

    const auto load_u32 = [&](std::uint32_t position) {
        std::uint32_t low = 0;
        for (int index = 0; index < 4; ++index) {
            low |= static_cast<std::uint32_t>(data[position + index]) << (8 * index);
        }
        return low;
    };
    const auto hash5 = [&](std::uint32_t position, std::uint32_t low) {
        const std::uint32_t high = data[position + 4];
        const std::uint32_t mixed = (low * 0x9E3779B1u) ^ (high * 0x85EBCA77u);
        return mixed >> (32 - block.hash_bits);
    };

    std::uint32_t inserted = 0;
    const auto reset = [&]() {
        inserted = 0;
        // A fresh head table per pass, like the CPU MatchFinder's constructor.
        // prev[] needs no reset: every position it is read at was inserted in
        // this pass and therefore overwritten.
        for (std::uint32_t bucket = 0; bucket < (1u << block.hash_bits); ++bucket) {
            head[bucket] = kNil;
        }
        if (head4 != nullptr) {
            for (std::uint32_t bucket = 0; bucket < (1u << hash4_bits); ++bucket) {
                head4[bucket] = kNil;
            }
        }
    };
    const auto chain_head = [&](std::uint32_t position) {
        return head[hash5(position, load_u32(position))];
    };
    const auto next_link = [&](std::uint32_t candidate) { return prev[candidate]; };
    const auto prepare = [&](std::uint32_t position) {
        const std::uint32_t limit = position > total ? total : position;
        while (inserted < limit) {
            const std::uint32_t current = inserted++;
            if (static_cast<std::size_t>(current) + 4 > total) {
                continue;  // no full 4-byte hash near the end, but still inserted
            }
            const std::uint32_t low = load_u32(current);
            if (head4 != nullptr) {
                head4[(low * 0x9E3779B1u) >> (32 - hash4_bits)] = current;
            }
            if (static_cast<std::size_t>(current) + 5 > total) {
                continue;  // no full 5-byte hash near the end, but still inserted
            }
            const std::uint32_t hash = hash5(current, low);
            prev[current] = head[hash];
            head[hash] = current;
        }
    };

    PassParams params;
    params.data = data;
    params.total = total;
    params.head4 = block.head4;
    params.hash4_bits = hash4_bits;
    params.max_chain = block.max_chain;
    params.nice_len = block.nice_len;
    params.lazy = block.lazy;
    params.max_window = block.max_window;
    params.max_match = block.max_match;
    params.rep = block.rep != 0;
    params.search_all_reps = block.search_all_reps != 0;
    params.lit_ctx_bits = block.lit_ctx_bits;

    const PassResult result = lzpass::parse_with_prices(
        params, block.tokens, block.token_capacity, prices, histograms, reset, chain_head,
        next_link, prepare);
    block.token_count[0] = result.failed ? 0u : result.count;
    block.error[0] = result.failed ? 1u : 0u;
}

__global__ void lz_parse_kernel(const LzParseBlock* __restrict__ blocks,
                                std::uint32_t block_count) {
    const std::uint32_t index = blockIdx.x;
    if (threadIdx.x != 0 || index >= block_count) {
        return;  // phase 1: one thread per block
    }
    const LzParseBlock& block = blocks[index];
    // Only the priced pass needs model/histogram scratch.
    if (block.search_all_reps != 0) {
        if (block.scratch == nullptr || block.scratch_bytes < lz_priced_scratch_bytes()) {
            block.token_count[0] = 0;
            block.error[0] = 1;
            return;
        }
        auto* const base = static_cast<std::uint8_t*>(block.scratch);
        auto* prices = reinterpret_cast<lzpass::PriceModel*>(base);
        auto* histograms =
            reinterpret_cast<lzpass::Histograms*>(base + lz_priced_histograms_offset());
        parse_block(block, *prices, *histograms);
        return;
    }
    // Non-priced path: no model/histograms needed.
    lzpass::PriceModel* prices = nullptr;
    lzpass::Histograms* histograms = nullptr;
    // Provide dummy refs via scratch if available, else use a minimal stack path.
    // parse_with_prices will not touch them when search_all_reps is false.
    if (block.scratch != nullptr && block.scratch_bytes >= lz_priced_scratch_bytes()) {
        auto* const base = static_cast<std::uint8_t*>(block.scratch);
        prices = reinterpret_cast<lzpass::PriceModel*>(base);
        histograms =
            reinterpret_cast<lzpass::Histograms*>(base + lz_priced_histograms_offset());
    } else {
        // Should not happen (host allocates), but keep safe.
        block.token_count[0] = 0;
        block.error[0] = 1;
        return;
    }
    parse_block(block, *prices, *histograms);
}

}  // namespace

cudaError_t lz_parse_launch(const LzParseLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;  // nothing to launch; the host already handles this
    }
    lz_parse_kernel<<<args.block_count, 1, 0, args.stream>>>(args.blocks, args.block_count);
    return cudaGetLastError();
}

}  // namespace digamma::cuda::detail
