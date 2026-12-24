// DecodeWorkspace: the workspace-aware batch decode gives the same results as
// the plain one, reuses its heap buffers across blocks and calls, and grows
// only when a bigger block needs it.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "stream_test_support.hpp"
#include "workspace.hpp"  // src/codec/dglz2/workspace.hpp (internal)

namespace {

using namespace stream_test;

// One DGLZ2 batch plus the backing storage of its spans.
class PreparedBatch {
public:
    void build(std::span<const std::vector<std::byte>> inputs) {
        payloads_.clear();
        params_.clear();
        expected_.clear();
        for (const std::vector<std::byte>& input : inputs) {
            dglz2::Result compressed = dglz2::compress(input);
            REQUIRE_EQ(compressed.status, Status::kOk);
            payloads_.push_back(std::move(compressed.bytes));
            std::vector<std::byte> params;
            REQUIRE_EQ(dglz2::encode_params(dglz2::params_of(dglz2::Config{}), params), Status::kOk);
            params_.push_back(std::move(params));
            expected_.push_back(input);
        }
        blocks_.clear();
        buffers_.assign(payloads_.size(), {});
        outputs_.clear();
        for (std::size_t index = 0; index < payloads_.size(); ++index) {
            blocks_.push_back(BatchBlock{kCodecDglz2, params_[index], payloads_[index],
                                         static_cast<std::uint32_t>(expected_[index].size())});
            buffers_[index].assign(expected_[index].size(), std::byte{0});
            outputs_.push_back(buffers_[index]);
        }
        results_.assign(payloads_.size(), BatchItemResult{});
    }

    [[nodiscard]] std::span<const BatchBlock> blocks() const { return blocks_; }
    [[nodiscard]] std::span<std::span<std::byte>> outputs() { return outputs_; }
    [[nodiscard]] std::span<BatchItemResult> results() { return results_; }
    [[nodiscard]] const std::vector<std::vector<std::byte>>& expected() const { return expected_; }
    [[nodiscard]] const std::vector<std::vector<std::byte>>& buffers() const { return buffers_; }

    void reset_outputs() {
        for (std::vector<std::byte>& buffer : buffers_) {
            std::fill(buffer.begin(), buffer.end(), std::byte{0});
        }
    }

private:
    std::vector<std::vector<std::byte>> payloads_;
    std::vector<std::vector<std::byte>> params_;
    std::vector<std::vector<std::byte>> expected_;
    std::vector<BatchBlock> blocks_;
    std::vector<std::vector<std::byte>> buffers_;
    std::vector<std::span<std::byte>> outputs_;
    std::vector<BatchItemResult> results_;
};

std::vector<std::vector<std::byte>> sample_inputs() {
    return {text_bytes(5000), mixed_bytes(2000, 2000), rep_bytes(3000), random_bytes(1500, 7)};
}

}  // namespace

TEST(batch_workspace_matches_the_plain_decode) {
    const std::vector<std::vector<std::byte>> inputs = sample_inputs();
    PreparedBatch plain;
    plain.build(inputs);
    PreparedBatch reused;
    reused.build(inputs);

    BatchDecoder decoder;
    dglz2::DecodeWorkspace workspace;
    REQUIRE_EQ(decoder.decode(reused.blocks(), reused.outputs(), reused.results(), workspace),
               Status::kOk);
    REQUIRE_EQ(decoder.decode(plain.blocks(), plain.outputs(), plain.results()), Status::kOk);
    for (std::size_t index = 0; index < inputs.size(); ++index) {
        REQUIRE_EQ(reused.results()[index].status, plain.results()[index].status);
        REQUIRE_EQ(reused.results()[index].written, plain.results()[index].written);
        REQUIRE(reused.buffers()[index] == reused.expected()[index]);
    }
}

TEST(batch_workspace_reuses_its_buffers) {
    PreparedBatch batch;
    batch.build(sample_inputs());
    BatchDecoder decoder;
    dglz2::DecodeWorkspace workspace;
    REQUIRE_EQ(decoder.decode(batch.blocks(), batch.outputs(), batch.results(), workspace), Status::kOk);

    const std::byte* token_buffer = workspace.token_buffer.data();
    const std::size_t token_capacity = workspace.token_buffer.capacity();
    const void* directory = workspace.directory.data();
    const void* frame_jobs = workspace.frame_jobs.data();
    const void* pending = workspace.pending.data();
    const std::byte* stream_data = workspace.block.streams.data[0].data();
    const std::size_t stream_capacity = workspace.block.streams.data[0].capacity();
    const std::uint32_t* lut = workspace.luts[1].entries.data();
    REQUIRE(token_buffer != nullptr);
    REQUIRE(token_capacity > 0);
    REQUIRE(!workspace.directory.empty());
    REQUIRE(!workspace.frame_jobs.empty());
    REQUIRE(!workspace.pending.empty());
    REQUIRE(stream_data != nullptr);
    REQUIRE(lut != nullptr);

    // A second, identical batch: every buffer is the same heap block.
    batch.reset_outputs();
    REQUIRE_EQ(decoder.decode(batch.blocks(), batch.outputs(), batch.results(), workspace), Status::kOk);
    REQUIRE_EQ(workspace.token_buffer.data(), token_buffer);
    REQUIRE_EQ(workspace.token_buffer.capacity(), token_capacity);
    REQUIRE_EQ(workspace.directory.data(), directory);
    REQUIRE_EQ(workspace.frame_jobs.data(), frame_jobs);
    REQUIRE_EQ(workspace.pending.data(), pending);
    REQUIRE_EQ(workspace.block.streams.data[0].data(), stream_data);
    REQUIRE_EQ(workspace.block.streams.data[0].capacity(), stream_capacity);
    REQUIRE_EQ(workspace.luts[1].entries.data(), lut);
    for (std::size_t index = 0; index < batch.expected().size(); ++index) {
        REQUIRE(batch.buffers()[index] == batch.expected()[index]);
    }
}

TEST(batch_workspace_grows_without_shrinking) {
    BatchDecoder decoder;
    dglz2::DecodeWorkspace workspace;
    PreparedBatch small;
    const std::vector<std::vector<std::byte>> small_inputs{text_bytes(500)};
    small.build(small_inputs);
    REQUIRE_EQ(decoder.decode(small.blocks(), small.outputs(), small.results(), workspace), Status::kOk);
    const std::size_t token_capacity = workspace.token_buffer.capacity();
    const std::size_t stream_capacity = workspace.block.streams.data[0].capacity();

    PreparedBatch large;
    const std::vector<std::vector<std::byte>> large_inputs{text_bytes(20000)};
    large.build(large_inputs);
    REQUIRE_EQ(decoder.decode(large.blocks(), large.outputs(), large.results(), workspace), Status::kOk);
    REQUIRE(workspace.token_buffer.capacity() >= token_capacity);
    REQUIRE(workspace.block.streams.data[0].capacity() >= stream_capacity);
    for (std::size_t index = 0; index < large.expected().size(); ++index) {
        REQUIRE(large.buffers()[index] == large.expected()[index]);
    }
}

TEST(batch_workspace_handles_mixed_codecs_and_errors) {
    const std::vector<std::byte> data = mixed_bytes(500, 500);
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    std::vector<std::vector<std::byte>> payloads(4);
    std::vector<std::vector<std::byte>> params(4);
    payloads[0] = data;  // STORE
    {
        const dglz::Result compressed = dglz::compress(data);
        REQUIRE_EQ(compressed.status, Status::kOk);
        payloads[1] = compressed.bytes;
        REQUIRE_EQ(dglz::encode_params(dglz::params_of(dglz::Config{}), params[1]), Status::kOk);
    }
    {
        const dglz2::Result compressed = dglz2::compress(data);
        REQUIRE_EQ(compressed.status, Status::kOk);
        payloads[2] = compressed.bytes;
        REQUIRE_EQ(dglz2::encode_params(dglz2::params_of(dglz2::Config{}), params[2]), Status::kOk);
    }
    payloads[3] = payloads[2];  // corrupt header below

    const BatchBlock blocks[] = {
        {kCodecStore, {}, payloads[0], size},
        {kCodecDglz, params[1], payloads[1], size},
        {kCodecDglz2, params[2], payloads[2], size},
        {kCodecDglz2, params[3], payloads[3], size},
    };
    std::vector<std::vector<std::byte>> buffers(4, std::vector<std::byte>(data.size()));
    std::span<std::byte> outputs[] = {buffers[0], buffers[1], buffers[2], buffers[3]};
    BatchItemResult results[4];
    dglz2::DecodeWorkspace workspace;
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(blocks, outputs, results, workspace), Status::kOk);

    // Break the last block's header and decode again with the same workspace.
    payloads[3][0] = std::byte{0xFF};
    std::fill(buffers[3].begin(), buffers[3].end(), std::byte{0});
    REQUIRE(decoder.decode(blocks, outputs, results, workspace) != Status::kOk);
    REQUIRE_EQ(results[0].status, Status::kOk);
    REQUIRE_EQ(results[1].status, Status::kOk);
    REQUIRE_EQ(results[2].status, Status::kOk);
    REQUIRE(results[3].status != Status::kOk);
    for (std::size_t index = 0; index < 3; ++index) {
        REQUIRE_EQ(results[index].written, data.size());
        REQUIRE(buffers[index] == data);
    }
}
