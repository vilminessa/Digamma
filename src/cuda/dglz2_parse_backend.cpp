// CUDA adapter for the DGLZ2 LZ parse backend seam: the decision kernel of the
// GPU parser (parallel match finder, then the sequential decisions) behind the
// ParseBackend contract. Token and ParseOptions come through the seam header.

#include "digamma/cuda/dglz2_backend.hpp"

#if DIGAMMA_HAS_CUDA

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "cuda_util.hpp"
#include "digamma/codec/detail/dglz2/match_finder.hpp"
#include "digamma/cuda/lz_parse.hpp"
#include "lz_internal.hpp"
#include "token_arena.hpp"

namespace digamma::cuda {
namespace {

using codec::dglz2::BackendError;
using codec::dglz2::ParseJob;
using codec::dglz2::ParseMetrics;
using codec::dglz2::ParseOutcome;
using codec::dglz2::Status;
using codec::dglz2::Token;
using detail::DeviceGuard;

// Conservative peak of one parse. The stages do not overlap, so their peak -
// not the sum - bounds the call:
//  - match finder: build_match_finder stages data plus four u32 arrays per
//    position (hash, sorted, temp, prev) and three bucket arrays
//    (offsets, cursor, head): 17 * size + 12 * buckets; find_best_all stages
//    data plus three u32 arrays: 13 * size;
//  - decision: data + chain matches (8 bytes/pos) + prev (4 bytes/pos for
//    cost-aware blocks) + the token arena. The arena no longer reserves the
//    worst case (size + 2 tokens = 20 * size bytes); it starts from
//    detail::initial_token_capacity() (size / 4 + 16, ...
//    token_arena.hpp) and only doubles for a block whose parse overflows it,
//    up to the old worst case. The estimate uses the initial arena, plus a
//    constant for the 256-byte region alignment and the descriptors.
//  - optimal: one DpNode[optimal_window+1] scratch buffer per block.
[[nodiscard]] std::uint64_t parse_estimate(std::size_t size, std::uint32_t hash_bits,
                                          bool optimal, std::uint32_t optimal_window) noexcept {
    const std::uint64_t positions = size;
    const std::uint64_t buckets = std::uint64_t{1} << hash_bits;
    // match finder: data+hash+sorted+temp+prev+prev4 (6*u32/pos) + offsets/cursor/head buckets
    // plus lengths+distances during find_best: 21 * positions + 12 * buckets.
    const std::uint64_t match_finder = 21 * positions + 12 * buckets;
    // decision: data + chain matches + prev + prev4 (cost-aware) + token arena.
    const std::uint64_t decide_staging = 17 * positions;
    const std::uint64_t token_arena =
        detail::token_arena_bytes(detail::initial_token_capacity(size));
    const std::uint64_t dp =
        optimal ? static_cast<std::uint64_t>(detail::lz_optimal_scratch_bytes(optimal_window)) : 0;
    return std::max(match_finder, decide_staging + token_arena + dp) + 65536;
}

class CudaParseBackend final : public codec::dglz2::ParseBackend {
public:
    CudaParseBackend(std::uint64_t vram_budget, int device)
        : vram_budget_(vram_budget), device_(device) {}

    [[nodiscard]] const char* name() const noexcept override { return "cuda"; }

    [[nodiscard]] ParseOutcome parse(const ParseJob& job,
                                     std::vector<Token>& tokens) override {
        ++metrics_.calls;
        const std::uint32_t hash_bits = codec::dglz2::hash_bits_for_size(job.data.size());
        if (job.data.empty() ||
            job.data.size() > std::numeric_limits<std::uint32_t>::max() - 2) {
            return {BackendError::kOk, Status::kInvalid};
        }
        // The decision kernel mirrors the CPU's greedy parse bit for bit,
        // including the cost-aware priced pass (it rebuilds the Pareto front
        // from the hash chain), but it cannot tell the cost modes apart: it is
        // cost-aware exactly when search_all_reps is set. So the backend only
        // declines what it would not reproduce: a cost_mode that disagrees with
        // that mirror. Optimal mode (windowed DP) is supported when cost-aware.
        // The codec then falls back to the CPU parser and the payload stays
        // identical whichever backend is used.
        const bool cpu_cost_aware =
            job.options.cost_mode == codec::dglz2::CostMode::kOn ||
            (job.options.cost_mode == codec::dglz2::CostMode::kAuto &&
             job.options.search_all_reps);
        const bool kernel_cost_aware = job.options.search_all_reps;
        if (cpu_cost_aware != kernel_cost_aware) {
            return {BackendError::kDeclined, Status::kOk};
        }
        const bool optimal = job.options.parse_mode == codec::dglz2::ParseMode::kOptimal &&
                             cpu_cost_aware;
        // Only optimal/greedy are representable; unknown modes decline.
        if (job.options.parse_mode != codec::dglz2::ParseMode::kAuto &&
            job.options.parse_mode != codec::dglz2::ParseMode::kGreedy &&
            job.options.parse_mode != codec::dglz2::ParseMode::kOptimal) {
            return {BackendError::kDeclined, Status::kOk};
        }
        // Optimal without cost-aware is not a max-config case we support;
        // CPU would return the greedy pass anyway, but keep behavior explicit.
        if (job.options.parse_mode == codec::dglz2::ParseMode::kOptimal && !cpu_cost_aware) {
            return {BackendError::kDeclined, Status::kOk};
        }
        if (!budget_allows(parse_estimate(job.data.size(), hash_bits, optimal,
                                          job.options.optimal_window))) {
            return {BackendError::kDeclined, Status::kOk};
        }

        const DeviceGuard guard(device_);
        ParseParams params;
        params.hash_bits = hash_bits;
        params.max_chain = job.options.match_finder.max_chain;
        params.nice_len = job.options.match_finder.nice_len;
        params.lazy = job.options.match_finder.lazy;
        params.max_window = job.options.max_window;
        params.max_match = job.options.max_match;
        params.rep = job.options.rep;
        params.search_all_reps = job.options.search_all_reps;
        params.parse_mode = optimal ? 1 : 0;
        params.optimal_window = job.options.optimal_window;

        params.lit_ctx_bits = job.options.lit_ctx_bits;

        const ParseBlock block{job.data, params};
        auto parsed = lz_decide_blocks(std::span<const ParseBlock>(&block, 1), stream_);
        if (!parsed) {
            return {parsed.error() == core::ResourceError::kOutOfMemory
                        ? BackendError::kOutOfMemory
                        : BackendError::kDeviceError,
                    Status::kOk};
        }
        const std::vector<ParseToken>& gpu = parsed.value()[0];
        tokens.clear();
        tokens.reserve(gpu.size());
        for (const ParseToken& token : gpu) {
            Token out;
            out.kind = token.kind == 0 ? Token::Kind::kLiteralRun : Token::Kind::kMatch;
            out.position = token.position;
            out.length = token.length;
            out.distance = token.distance;
            out.rep_index = static_cast<std::int8_t>(token.rep_index);
            tokens.push_back(out);
        }
        metrics_.bytes += job.data.size();
        metrics_.tokens += tokens.size();
        ++metrics_.accelerated_calls;
        return {BackendError::kOk, Status::kOk};
    }

    [[nodiscard]] ParseMetrics take_metrics() noexcept override {
        const ParseMetrics result = metrics_;
        metrics_ = ParseMetrics{};
        return result;
    }

private:
    [[nodiscard]] bool budget_allows(std::uint64_t bytes) const noexcept {
        if (vram_budget_ == kUnlimitedVramBytes) {
            return true;
        }
        if (vram_budget_ == 0) {
            return false;  // zero is "no VRAM", never "unlimited"
        }
        return bytes <= vram_budget_;
    }

    std::uint64_t vram_budget_ = kUnlimitedVramBytes;
    int device_ = -1;
    Stream stream_;  // null stream by default: a valid handle
    ParseMetrics metrics_{};
};

}  // namespace

std::unique_ptr<codec::dglz2::ParseBackend> make_cuda_parse_backend(
    std::uint64_t vram_budget_bytes, int device_index) {
    return std::make_unique<CudaParseBackend>(vram_budget_bytes, device_index);
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
