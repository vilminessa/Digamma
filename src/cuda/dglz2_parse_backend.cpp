// CUDA adapter for the DGLZ2 LZ parse backend seam: the decision kernel of the
// GPU parser (parallel match finder, then the sequential decisions) behind the
// ParseBackend contract. Token and ParseOptions come through the seam header.

#include "digamma/cuda/dglz2_backend.hpp"

#if DIGAMMA_HAS_CUDA

#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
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

// Conservative peak of one parse for the VRAM budget gate. It starts from
// detail::parse_peak_estimate (token_arena.hpp), which already budgets the
// WORST-CASE token arena (size + 2 tokens) and the full match-finder / decision
// staging, so --gpu-max-memory stays a hard limit and a job that would fail with
// cudaMalloc OOM is declined up front. On top of that shared peak it adds the
// dev-b cost-aware scratch the master estimate does not model:
//  - prev4: one u32 per position for the 4-byte head/prev probe;
//  - optimal mode: the windowed-DP scratch (DP nodes + backtrack steps + two
//    price Models + one Histograms, see lz_optimal_scratch_bytes);
//  - priced mode: one price Model + Histograms (lz_priced_scratch_bytes).
// The extra scratch is added conservatively to the shared peak; the result is
// an upper bound, never an under-estimate.
[[nodiscard]] std::uint64_t parse_estimate(std::size_t size, std::uint32_t hash_bits,
                                          bool cost_aware, bool optimal,
                                          std::uint32_t optimal_window) noexcept {
    std::uint64_t bytes = detail::parse_peak_estimate(size, hash_bits);
    if (cost_aware) {
        bytes += static_cast<std::uint64_t>(size) * sizeof(std::uint32_t);  // prev4
        if (optimal) {
            bytes += static_cast<std::uint64_t>(
                detail::lz_optimal_scratch_bytes(optimal_window));
        } else {
            bytes += static_cast<std::uint64_t>(detail::lz_priced_scratch_bytes());
        }
    }
    return bytes;
}

class CudaParseBackend final : public codec::dglz2::ParseBackend {
public:
    CudaParseBackend(std::uint64_t vram_budget, int device)
        : vram_budget_(vram_budget), device_(device) {}

    [[nodiscard]] const char* name() const noexcept override { return "cuda"; }

    [[nodiscard]] ParseOutcome parse(const ParseJob& job,
                                     std::vector<Token>& tokens) override {
        // The parse backend may be shared by parallel compression workers;
        // serialize access to the shared stream and metrics.
        const std::lock_guard<std::mutex> lock(mutex_);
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
        if (!budget_allows(parse_estimate(job.data.size(), hash_bits, cpu_cost_aware, optimal,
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
        const std::lock_guard<std::mutex> lock(mutex_);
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
    mutable std::mutex mutex_;  // serializes parse/take_metrics on a shared instance
    ParseMetrics metrics_{};
};

}  // namespace

std::unique_ptr<codec::dglz2::ParseBackend> make_cuda_parse_backend(
    std::uint64_t vram_budget_bytes, int device_index) {
    return std::make_unique<CudaParseBackend>(vram_budget_bytes, device_index);
}

}  // namespace digamma::cuda

#endif  // DIGAMMA_HAS_CUDA
