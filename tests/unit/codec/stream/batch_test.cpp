// BatchDecoder: mixed codecs, per-block isolation of failures, output sizes,
// workspace reuse and the noexcept contract.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "digamma/codec/detail/dglz2/streams.hpp"
#include "stream_test_support.hpp"

namespace {

using namespace stream_test;

// One prepared batch block plus the backing storage of its spans.
struct BatchCase {
    std::uint8_t codec_id = kCodecStore;
    std::vector<std::byte> params;
    std::vector<std::byte> payload;
    std::vector<std::byte> expected;
};

BatchCase make_codec_block(std::span<const std::byte> data, std::uint8_t codec_id) {
    BatchCase block;
    block.codec_id = codec_id;
    block.expected.assign(data.begin(), data.end());
    if (codec_id == kCodecStore) {
        block.payload = block.expected;
    } else if (codec_id == kCodecDglz) {
        dglz::Result compressed = dglz::compress(data);
        REQUIRE_EQ(compressed.status, Status::kOk);
        block.payload = std::move(compressed.bytes);
        REQUIRE_EQ(dglz::encode_params(dglz::params_of(dglz::Config{}), block.params), Status::kOk);
    } else {
        dglz2::Result compressed = dglz2::compress(data);
        REQUIRE_EQ(compressed.status, Status::kOk);
        block.payload = std::move(compressed.bytes);
        REQUIRE_EQ(dglz2::encode_params(dglz2::params_of(dglz2::Config{}), block.params), Status::kOk);
    }
    return block;
}

BatchBlock block_of(const BatchCase& source) {
    return {source.codec_id, source.params, source.payload,
            static_cast<std::uint32_t>(source.expected.size())};
}

// Output buffers with `slack` extra bytes, one per block.
struct BatchRun {
    std::vector<BatchCase> cases;
    std::vector<BatchBlock> blocks;
    std::vector<std::vector<std::byte>> buffers;
    std::vector<std::span<std::byte>> outputs;
    std::vector<BatchItemResult> results;

    void build() {
        blocks.clear();
        for (const BatchCase& item : cases) {
            blocks.push_back(block_of(item));
        }
        buffers.assign(cases.size(), {});
        outputs.clear();
        for (std::size_t index = 0; index < cases.size(); ++index) {
            buffers[index].assign(cases[index].expected.size(), std::byte{0});
            outputs.push_back(buffers[index]);
        }
        results.assign(cases.size(), BatchItemResult{});
    }
};

}  // namespace

TEST(batch_mixed_codecs) {
    const std::vector<std::byte> data = mixed_bytes(1000, 1000);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecStore));
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.cases.push_back(make_codec_block(data, kCodecDglz2));
    run.build();

    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kOk);
    for (std::size_t index = 0; index < run.cases.size(); ++index) {
        REQUIRE_EQ(run.results[index].status, Status::kOk);
        REQUIRE_EQ(run.results[index].written, run.cases[index].expected.size());
        REQUIRE(std::equal(run.cases[index].expected.begin(), run.cases[index].expected.end(),
                           run.buffers[index].begin()));
    }
}

TEST(batch_outputs_with_slack) {
    const std::vector<std::byte> data = text_bytes(300);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz2));
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.build();
    for (std::size_t index = 0; index < run.buffers.size(); ++index) {
        run.buffers[index].resize(run.cases[index].expected.size() + 7, std::byte{0xEE});
        run.outputs[index] = run.buffers[index];
    }
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kOk);
    for (std::size_t index = 0; index < run.cases.size(); ++index) {
        REQUIRE_EQ(run.results[index].written, run.cases[index].expected.size());
        REQUIRE(std::equal(run.cases[index].expected.begin(), run.cases[index].expected.end(),
                           run.buffers[index].begin()));
        // The slack after the block stays untouched.
        for (std::size_t tail = run.cases[index].expected.size(); tail < run.buffers[index].size(); ++tail) {
            REQUIRE_EQ(run.buffers[index][tail], std::byte{0xEE});
        }
    }
}

TEST(batch_empty) {
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode({}, {}, {}), Status::kOk);
}

TEST(batch_one_error_does_not_stop_the_others) {
    const std::vector<std::byte> data = text_bytes(500);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecStore));
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.cases.push_back(make_codec_block(data, kCodecDglz2));
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    // Break the third block's header (bad format version).
    run.cases[2].payload[0] = std::byte{0xFF};
    run.build();

    BatchDecoder decoder;
    const Status overall = decoder.decode(run.blocks, run.outputs, run.results);
    REQUIRE(overall != Status::kOk);
    REQUIRE_EQ(run.results[2].status, overall);
    for (const std::size_t index : {std::size_t{0}, std::size_t{1}, std::size_t{3}}) {
        REQUIRE_EQ(run.results[index].status, Status::kOk);
        REQUIRE_EQ(run.results[index].written, run.cases[index].expected.size());
        REQUIRE(run.buffers[index] == run.cases[index].expected);
    }
}

TEST(batch_expected_size_mismatches) {
    const std::vector<std::byte> data = text_bytes(400);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.build();
    // The block header records the real size: a different expected_size fails.
    run.blocks[0].expected_size += 1;
    run.buffers[0].assign(run.blocks[0].expected_size, std::byte{0});
    run.outputs[0] = run.buffers[0];
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kInvalid);
    REQUIRE_EQ(run.results[0].status, Status::kInvalid);

    // STORE requires payload.size() == expected_size.
    BatchRun store;
    store.cases.push_back(make_codec_block(data, kCodecStore));
    store.build();
    store.blocks[0].expected_size += 1;
    store.buffers[0].assign(store.blocks[0].expected_size, std::byte{0});
    store.outputs[0] = store.buffers[0];
    REQUIRE_EQ(decoder.decode(store.blocks, store.outputs, store.results), Status::kInvalid);
}

TEST(batch_output_too_small) {
    const std::vector<std::byte> data = text_bytes(400);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz2));
    run.build();
    run.buffers[0].resize(run.cases[0].expected.size() - 1);
    run.outputs[0] = run.buffers[0];
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kInvalid);
    REQUIRE_EQ(run.results[0].written, run.cases[0].expected.size());  // the required size
}

TEST(batch_outputs_shorter_than_blocks) {
    const std::vector<std::byte> data = text_bytes(100);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.build();
    run.outputs.pop_back();
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kInvalid);
    REQUIRE_EQ(run.results[0].status, Status::kOk);
    REQUIRE_EQ(run.results[1].status, Status::kInvalid);
}

TEST(batch_results_too_short) {
    const std::vector<std::byte> data = text_bytes(100);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.build();
    run.results.resize(0);
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kInvalid);
}

TEST(batch_workspace_is_reusable) {
    const std::vector<std::byte> data = mixed_bytes(500, 500);
    BatchDecoder decoder;
    for (int round = 0; round < 3; ++round) {
        BatchRun run;
        run.cases.push_back(make_codec_block(data, kCodecStore));
        run.cases.push_back(make_codec_block(data, kCodecDglz2));
        run.build();
        REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kOk);
        for (std::size_t index = 0; index < run.cases.size(); ++index) {
            REQUIRE_EQ(run.results[index].status, Status::kOk);
            REQUIRE(run.buffers[index] == run.cases[index].expected);
        }
        // A failing call in between does not poison the workspace.
        run.blocks[1].payload = std::span<const std::byte>();
        REQUIRE(decoder.decode(run.blocks, run.outputs, run.results) != Status::kOk);
        REQUIRE_EQ(run.results[0].status, Status::kOk);
    }
}

TEST(batch_default_params_when_empty) {
    const std::vector<std::byte> data = text_bytes(300);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.cases.push_back(make_codec_block(data, kCodecDglz2));
    run.build();
    run.blocks[0].params = {};
    run.blocks[1].params = {};
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kOk);
    REQUIRE(run.buffers[0] == run.cases[0].expected);
    REQUIRE(run.buffers[1] == run.cases[1].expected);
}

TEST(batch_bad_params_are_per_block) {
    const std::vector<std::byte> data = text_bytes(300);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.build();
    run.blocks[0].params = std::span<const std::byte>(run.cases[0].params).first(4);
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kTruncated);
    REQUIRE_EQ(run.results[1].status, Status::kOk);
}

TEST(batch_empty_store_block) {
    BatchRun run;
    run.cases.push_back(BatchCase{kCodecStore, {}, {}, {}});
    run.build();
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kOk);
    REQUIRE_EQ(run.results[0].status, Status::kOk);
    REQUIRE_EQ(run.results[0].written, std::size_t{0});
}

TEST(batch_unknown_codec) {
    const std::vector<std::byte> data = text_bytes(50);
    BatchRun run;
    run.cases.push_back(BatchCase{0x12, {}, data, data});
    run.build();
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kUnsupported);
    REQUIRE_EQ(run.results[0].status, Status::kUnsupported);
}

TEST(batch_limits) {
    const std::vector<std::byte> data = text_bytes(400);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.build();
    // max_block_size bounds the expected size...
    {
        StreamLimits limits;
        limits.max_block_size = static_cast<std::uint32_t>(data.size()) - 1;
        BatchDecoder decoder(limits);
        REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kInvalid);
    }
    // ... and max_block_payload the payload of one block.
    {
        StreamLimits limits;
        limits.max_block_payload = run.cases[0].payload.size() - 1;
        BatchDecoder decoder(limits);
        REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kInvalid);
    }
    // The aggregate stream limits do not apply to a batch (see stream.hpp).
    {
        StreamLimits limits;
        limits.max_total_in = 0;
        limits.max_total_out = 0;
        limits.expected_total_out = 0;
        BatchDecoder decoder(limits);
        REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kOk);
        REQUIRE_EQ(run.results[0].status, Status::kOk);
    }
}

TEST(batch_expected_size_shorter_than_the_block) {
    const std::vector<std::byte> data = text_bytes(400);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.build();
    run.blocks[0].expected_size -= 1;  // the header records the real size
    run.buffers[0].resize(run.blocks[0].expected_size);
    run.outputs[0] = run.buffers[0];
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kInvalid);
}

TEST(batch_two_failures_report_the_first) {
    const std::vector<std::byte> data = text_bytes(200);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.cases.push_back(BatchCase{0x12, {}, data, data});            // unsupported codec
    run.cases.push_back(make_codec_block(data, kCodecDglz2));        // invalid header
    run.cases[2].payload[0] = std::byte{0xFF};
    run.build();
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kUnsupported);
    REQUIRE_EQ(run.results[0].status, Status::kOk);
    REQUIRE_EQ(run.results[1].status, Status::kUnsupported);
    REQUIRE_EQ(run.results[2].status, Status::kInvalid);
}

TEST(batch_error_in_first_and_last_block) {
    const std::vector<std::byte> data = text_bytes(150);
    for (const std::size_t bad : {std::size_t{0}, std::size_t{2}}) {
        BatchRun run;
        run.cases.push_back(make_codec_block(data, kCodecDglz));
        run.cases.push_back(make_codec_block(data, kCodecDglz2));
        run.cases.push_back(make_codec_block(data, kCodecStore));
        run.cases[bad].codec_id = 0x12;  // unknown codec
        run.build();
        BatchDecoder decoder;
        REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kUnsupported);
        for (std::size_t index = 0; index < run.cases.size(); ++index) {
            if (index == bad) {
                REQUIRE_EQ(run.results[index].status, Status::kUnsupported);
            } else {
                REQUIRE_EQ(run.results[index].status, Status::kOk);
                REQUIRE(run.buffers[index] == run.cases[index].expected);
            }
        }
    }
}

TEST(batch_extra_outputs_and_results_are_ignored) {
    const std::vector<std::byte> data = text_bytes(100);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz));
    run.build();
    run.outputs.push_back({});
    run.results.push_back(BatchItemResult{Status::kCorrupt, 99});
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kOk);
    REQUIRE_EQ(run.results[0].status, Status::kOk);
    REQUIRE_EQ(run.results[1].status, Status::kCorrupt);  // untouched
    REQUIRE_EQ(run.results[1].written, std::size_t{99});
}

TEST(batch_store_edge_cases) {
    BatchDecoder decoder;
    // expected_size is mandatory for STORE: 0 with a non-empty payload fails.
    {
        BatchRun run;
        run.cases.push_back(BatchCase{kCodecStore, {}, text_bytes(10), {}});
        run.build();
        REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kInvalid);
    }
    // STORE carries no parameters (same rule as DecompressStream).
    {
        BatchRun run;
        run.cases.push_back(BatchCase{kCodecStore, {}, text_bytes(10), text_bytes(10)});
        run.cases[0].params = dglz::encode_params(dglz::params_of(dglz::Config{}));
        run.build();
        REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kInvalid);
    }
    // An empty STORE block is fine.
    {
        BatchRun run;
        run.cases.push_back(BatchCase{kCodecStore, {}, {}, {}});
        run.build();
        REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kOk);
        REQUIRE_EQ(run.results[0].written, std::size_t{0});
    }
}

TEST(batch_forced_rep_and_lit_ctx) {
    // A block whose payload was produced with both optional features forced on
    // (adaptive = false): the per-block params must describe it and the batch
    // decoder must honour REP and LIT contexts.
    const std::vector<std::byte> data = mixed_bytes(1000, 1000);
    dglz2::Config config;
    config.adaptive = false;
    config.rep = true;
    config.lit_ctx_bits = 3;
    dglz2::Result compressed = dglz2::compress(data, config);
    REQUIRE_EQ(compressed.status, Status::kOk);

    BatchCase block;
    block.codec_id = kCodecDglz2;
    block.expected = data;
    block.payload = std::move(compressed.bytes);
    REQUIRE_EQ(dglz2::encode_params(dglz2::params_of(config), block.params), Status::kOk);

    // The forced features really are in the payload header.
    const auto header = dglz2::decode_block_header(block.payload);
    REQUIRE(header.has_value());
    REQUIRE((header->flags & dglz2::kHdrFlagRep) != 0);
    REQUIRE((header->flags & dglz2::kHdrFlagLitCtx) != 0);

    BatchRun run;
    run.cases.push_back(std::move(block));
    run.build();
    BatchDecoder decoder;
    REQUIRE_EQ(decoder.decode(run.blocks, run.outputs, run.results), Status::kOk);
    REQUIRE_EQ(run.results[0].status, Status::kOk);
    REQUIRE(run.buffers[0] == data);
}

TEST(batch_free_function) {
    const std::vector<std::byte> data = text_bytes(200);
    BatchRun run;
    run.cases.push_back(make_codec_block(data, kCodecDglz2));
    run.build();
    REQUIRE_EQ(decode_batch(run.blocks, run.outputs, run.results), Status::kOk);
    REQUIRE(run.buffers[0] == run.cases[0].expected);
}

TEST(batch_is_noexcept) {
    using blocks = std::span<const BatchBlock>;
    using outputs = std::span<std::span<std::byte>>;
    using results = std::span<BatchItemResult>;
    static_assert(noexcept(BatchDecoder()));
    static_assert(noexcept(std::declval<BatchDecoder&>().decode(std::declval<blocks>(),
                                                               std::declval<outputs>(),
                                                               std::declval<results>())));
    static_assert(noexcept(decode_batch(std::declval<blocks>(), std::declval<outputs>(),
                                       std::declval<results>())));
    static_assert(std::is_nothrow_move_constructible_v<BatchDecoder>);
}
