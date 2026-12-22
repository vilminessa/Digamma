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
    std::uint32_t* const prev = block.prev;

    const auto hash5 = [&](std::uint32_t position) {
        std::uint32_t low = 0;
        for (int index = 0; index < 4; ++index) {
            low |= static_cast<std::uint32_t>(data[position + index]) << (8 * index);
        }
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
    };
    const auto chain_head = [&](std::uint32_t position) { return head[hash5(position)]; };
    const auto next_link = [&](std::uint32_t candidate) { return prev[candidate]; };
    const auto prepare = [&](std::uint32_t position) {
        const std::uint32_t limit = position > total ? total : position;
        while (inserted < limit) {
            const std::uint32_t current = inserted++;
            if (static_cast<std::size_t>(current) + 5 > total) {
                continue;  // no full 5-byte hash near the end, but still inserted
            }
            const std::uint32_t hash = hash5(current);
            prev[current] = head[hash];
            head[hash] = current;
        }
    };

    PassParams params;
    params.data = data;
    params.total = total;
    params.max_chain = block.max_chain;
    params.nice_len = block.nice_len;
    params.lazy = block.lazy;
    params.max_window = block.max_window;
    params.max_match = block.max_match;
    params.rep = block.rep != 0;
    params.search_all_reps = block.search_all_reps != 0;

    const PassResult result = lzpass::parse_with_prices(
        params, block.tokens, block.token_capacity, prices, histograms, reset, chain_head,
        next_link, prepare);
    block.token_count[0] = result.failed ? 0u : result.count;
    block.error[0] = result.failed ? 1u : 0u;
}

__global__ void lz_parse_kernel(const LzParseBlock* __restrict__ blocks) {
    // Shared memory holds the price model and its histograms: one thread per
    // block means the whole block's shared memory is free.
    __shared__ lzpass::PriceModel prices;
    __shared__ lzpass::Histograms histograms;
    if (threadIdx.x != 0) {
        return;  // phase 1: one thread per block
    }
    parse_block(blocks[blockIdx.x], prices, histograms);
}

}  // namespace

cudaError_t lz_parse_launch(const LzParseLaunchArgs& args) {
    if (args.block_count == 0) {
        return cudaSuccess;  // nothing to launch; the host already handles this
    }
    lz_parse_kernel<<<args.block_count, 1, 0, args.stream>>>(args.blocks);
    return cudaGetLastError();
}

}  // namespace digamma::cuda::detail
