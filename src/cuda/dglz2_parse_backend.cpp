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

// Conservative peak of one parse (detail::parse_peak_estimate in
// token_arena.hpp): the peak of the match finder and of the decision stage,
// where the decision stage includes the WORST-CASE token arena (size + 2
// tokens). The arena usually stays at its initial guess (size / 4 + 16), but
// it can double up to that worst case, so budgeting for the worst case is what
// keeps --gpu-max-memory a hard limit and avoids admitting a job that would
// fail with cudaMalloc OOM. The stages do not overlap, so their peak - not the
// sum - bounds the call.
[[nodiscard]] std::uint64_t parse_estimate(std::size_t size, std::uint32_t hash_bits) noexcept {
    return detail::parse_peak_estimate(size, hash_bits);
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
        // that mirror and the optimal DP. The codec then falls back to the CPU
        // parser and the payload stays identical whichever backend is used.
        const bool cpu_cost_aware =
            job.options.cost_mode == codec::dglz2::CostMode::kOn ||
            (job.options.cost_mode == codec::dglz2::CostMode::kAuto &&
             job.options.search_all_reps);
        const bool kernel_cost_aware = job.options.search_all_reps;
        if (cpu_cost_aware != kernel_cost_aware ||
            job.options.parse_mode == codec::dglz2::ParseMode::kOptimal) {
            return {BackendError::kDeclined, Status::kOk};
        }
        if (!budget_allows(parse_estimate(job.data.size(), hash_bits))) {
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
