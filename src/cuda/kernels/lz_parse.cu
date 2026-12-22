// GPU port of the DGLZ2 MatchFinder + parse(), one thread per block (phase-1
// oracle). The sequential CPU algorithm is reproduced exactly; the parity test
// compares every token field against the CPU parser.

#include <cstdint>

#include <cuda_runtime.h>

#include "lz_internal.hpp"

namespace digamma::cuda::detail {
namespace {

constexpr std::uint32_t kNil = 0xFFFFFFFFu;
constexpr std::uint32_t kMinMatch = 3;     // shortest accepted match (a REP one)
constexpr std::uint32_t kMinMatchEnc = 4;  // shortest chain match

struct Candidate {
    std::uint32_t length = 0;
    std::uint32_t distance = 0;
    int rep_index = -1;
};

// The CPU's rule: longer wins; on equal length a REP match beats a chain match,
// and a REP candidate never replaces another REP (the earlier index stays).
__device__ bool better(const Candidate& candidate, const Candidate& current) {
    if (candidate.length != current.length) {
        return candidate.length > current.length;
    }
    return candidate.rep_index >= 0 && current.rep_index < 0;
}

// Exact port of MatchFinder + parse() from src/codec/dglz2/{match_finder,
// parser}.cpp for one block.
__device__ void parse_block(const LzParseBlock& block) {
    const std::uint8_t* const data = block.data;
    const std::uint32_t total = block.size;
    std::uint32_t* const head = block.head;
    std::uint32_t* const prev = block.prev;
    LzParseToken* const tokens = block.tokens;
    const std::uint32_t capacity = block.token_capacity;

    const auto hash5 = [&](std::uint32_t position) {
        std::uint32_t low = 0;
        for (int index = 0; index < 4; ++index) {
            low |= static_cast<std::uint32_t>(data[position + index]) << (8 * index);
        }
        const std::uint32_t high = data[position + 4];
        const std::uint32_t mixed = (low * 0x9E3779B1u) ^ (high * 0x85EBCA77u);
        return mixed >> (32 - block.hash_bits);
    };

    const auto match_length = [&](std::uint32_t candidate, std::uint32_t position,
                                  std::uint32_t max_len) {
        std::uint32_t length = 0;
        // Naive byte comparison, no early reject: exactly the CPU version.
        while (length < max_len && data[candidate + length] == data[position + length]) {
            ++length;
        }
        return length;
    };

    std::uint32_t inserted = 0;
    const auto insert_upto = [&](std::uint32_t position) {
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

    const auto find_best = [&](std::uint32_t position, std::uint32_t max_len,
                               std::uint32_t& out_length, std::uint32_t& out_distance) {
        if (static_cast<std::size_t>(position) + 5 > total) {
            return false;
        }
        const std::uint32_t max_length =
            min(total - position, max_len);
        std::uint32_t best_length = kMinMatchEnc - 1;
        std::uint32_t best_distance = 0;
        std::uint32_t depth = 0;
        std::uint32_t candidate = head[hash5(position)];
        while (candidate != kNil && depth < block.max_chain) {
            const std::uint32_t distance = position - candidate;
            if (distance > block.max_window) {
                break;  // the chain only gets older: every later distance is larger
            }
            ++depth;
            const std::uint32_t length = match_length(candidate, position, max_length);
            if (length > best_length) {
                best_length = length;
                best_distance = distance;
                if (length >= block.nice_len) {
                    break;
                }
            }
            candidate = prev[candidate];
        }
        if (best_distance == 0) {
            return false;
        }
        out_length = best_length;
        out_distance = best_distance;
        return true;
    };

    const auto best_at = [&](const std::uint32_t* reps, std::uint32_t position,
                             Candidate& best) {
        bool have = false;
        std::uint32_t chain_length = 0;
        std::uint32_t chain_distance = 0;
        if (find_best(position, block.max_match, chain_length, chain_distance)) {
            best = Candidate{chain_length, chain_distance, -1};
            have = true;
        }
        if (block.rep == 0) {
            return have;
        }
        const std::uint32_t max_length = min(total - position, block.max_match);
        const std::uint32_t rep_limit = block.search_all_reps != 0 ? 4u : 1u;
        for (std::uint32_t index = 0; index < rep_limit; ++index) {
            const std::uint32_t distance = reps[index];
            if (distance == 0 || distance > position || distance > block.max_window) {
                continue;
            }
            const std::uint32_t length = match_length(position - distance, position, max_length);
            if (length < kMinMatch) {
                continue;
            }
            const Candidate candidate{length, distance, static_cast<int>(index)};
            if (!have || better(candidate, best)) {
                best = candidate;
                have = true;
            }
        }
        return have;
    };

    const auto rep_use = [](std::uint32_t* reps, std::uint32_t index) {
        const std::uint32_t chosen = reps[index];
        for (std::uint32_t slot = index; slot > 0; --slot) {
            reps[slot] = reps[slot - 1];
        }
        reps[0] = chosen;
    };
    const auto rep_insert = [](std::uint32_t* reps, std::uint32_t distance) {
        for (std::uint32_t slot = 3; slot > 0; --slot) {
            reps[slot] = reps[slot - 1];
        }
        reps[0] = distance;
    };

    std::uint32_t reps[4] = {1, 1, 1, 1};
    std::uint32_t position = 0;
    std::uint32_t literal_start = 0;
    std::uint32_t count = 0;
    bool failed = false;
    while (position < total) {
        insert_upto(position);
        Candidate match;
        bool have_match = best_at(reps, position, match);

        std::uint32_t budget = block.lazy;
        while (have_match && match.length < block.nice_len && budget > 0 &&
               position + 1 < total) {
            --budget;
            insert_upto(position + 1);
            Candidate next;
            if (best_at(reps, position + 1, next) && next.length > match.length) {
                ++position;
                match = next;
            } else {
                break;
            }
        }

        if (have_match) {
            if (count + 2 > capacity) {
                failed = true;
                break;
            }
            tokens[count++] = LzParseToken{0, literal_start, position - literal_start, 0, -1};
            tokens[count++] = LzParseToken{1, position, match.length, match.distance,
                                           match.rep_index};
            if (match.rep_index >= 0) {
                rep_use(reps, static_cast<std::uint32_t>(match.rep_index));
            } else {
                rep_insert(reps, match.distance);
            }
            position += match.length;
            literal_start = position;
        } else {
            ++position;
        }
    }
    if (!failed && literal_start < total) {
        if (count + 1 > capacity) {
            failed = true;
        } else {
            tokens[count++] = LzParseToken{0, literal_start, total - literal_start, 0, -1};
        }
    }
    block.token_count[0] = failed ? 0u : count;
    block.error[0] = failed ? 1u : 0u;
}

__global__ void lz_parse_kernel(const LzParseBlock* __restrict__ blocks) {
    if (threadIdx.x != 0) {
        return;  // phase 1: one thread per block
    }
    parse_block(blocks[blockIdx.x]);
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
