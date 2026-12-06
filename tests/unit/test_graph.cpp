#include "archive/graph.hpp"

#include <gtest/gtest.h>
#include <limits>

using namespace packer;
using namespace packer::archive;

namespace {

StreamDesc stored(std::uint64_t size) {
    StreamDesc s;
    s.size = size;
    return s;
}

StreamDesc derived(std::uint64_t size, std::vector<std::uint64_t> inputs) {
    StreamDesc s;
    s.kind = StreamKind::derived;
    s.size = size;
    s.method = {0x0080, 1};
    s.inputs = std::move(inputs);
    return s;
}

} // namespace

TEST(StreamGraph, DepthOrderAndAccountingFollowTheInputs) {
    Index x;
    x.streams = {stored(100), stored(50), derived(400, {0, 1}), stored(10), derived(1000, {2, 3})};
    auto g = StreamGraph::build(x);
    ASSERT_TRUE(g) << g.error().message;
    EXPECT_EQ(g->depth(0), 0u);
    EXPECT_EQ(g->depth(2), 1u);
    EXPECT_EQ(g->depth(4), 2u);
    // Stream 2: inputs 150 bytes, then 150 + 400 output.
    EXPECT_EQ(g->peak_memory(2), 550u);
    // Stream 4: rebuilding input 2 peaks at 550; then 400 + 10 inputs + 1000 output.
    EXPECT_EQ(g->peak_memory(4), 1410u);
    EXPECT_EQ(g->peak_memory(1), 50u);
    EXPECT_EQ(g->expanded_bytes(4), 1400u);
    EXPECT_EQ(g->expanded_bytes(0), 0u);
    EXPECT_EQ(StreamGraph::reconstruction_order(x, 4), (std::vector<std::uint64_t>{0, 1, 2, 3, 4}));
    EXPECT_EQ(StreamGraph::reconstruction_order(x, 1), (std::vector<std::uint64_t>{1}));
}

TEST(StreamGraph, PeakIsTheLargestStepNotTheSum) {
    // A large input rebuilt from small data for a small output: the peak is
    // reached while that input is rebuilt, with the earlier input held.
    Index x;
    x.streams = {stored(10), derived(5000, {0}), stored(20), derived(5, {2, 1})};
    auto g = StreamGraph::build(x);
    ASSERT_TRUE(g) << g.error().message;
    EXPECT_EQ(g->peak_memory(1), 5010u);
    EXPECT_EQ(g->peak_memory(3), 20u + 5010u);
}

TEST(StreamGraph, SharedInputsAreCountedPerUseWithoutOverflow) {
    // Each level uses the one below twice: the output volume doubles per
    // level and saturates instead of wrapping.
    Index x;
    x.streams = {stored(1ull << 40)};
    for (std::uint64_t i = 1; i <= 30; ++i)
        x.streams.push_back(derived(1ull << 40, {i - 1, i - 1}));
    auto g = StreamGraph::build(x);
    ASSERT_TRUE(g) << g.error().message;
    EXPECT_EQ(g->depth(30), 30u);
    EXPECT_EQ(g->expanded_bytes(30), std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(g->expanded_bytes(2), 3ull << 40);
    EXPECT_EQ(StreamGraph::reconstruction_order(x, 30).size(), 31u); // each stream once
}

TEST(StreamGraph, CyclesMissingInputsAndDeepNestingAreRejected) {
    {
        Index x; // 0 -> 1 -> 0, whatever the identifier order
        x.streams = {derived(10, {1}), derived(10, {0})};
        auto g = StreamGraph::build(x);
        ASSERT_FALSE(g);
        EXPECT_EQ(g.error().code, ErrorCode::corrupt);
        EXPECT_NE(g.error().message.find("cycle"), std::string::npos) << g.error().message;
    }
    {
        Index x; // a stream that needs itself
        x.streams = {stored(5), derived(10, {0, 1})};
        auto g = StreamGraph::build(x);
        ASSERT_FALSE(g);
        EXPECT_NE(g.error().message.find("cycle"), std::string::npos) << g.error().message;
    }
    {
        Index x;
        x.streams = {stored(5), derived(10, {0, 7})};
        auto g = StreamGraph::build(x);
        ASSERT_FALSE(g);
        EXPECT_NE(g.error().message.find("does not exist"), std::string::npos) << g.error().message;
    }
    {
        Index x;
        x.streams = {stored(5), derived(10, {})};
        auto g = StreamGraph::build(x);
        ASSERT_FALSE(g);
        EXPECT_NE(g.error().message.find("without inputs"), std::string::npos) << g.error().message;
    }
    {
        Index x;
        x.streams = {stored(5)};
        for (std::uint64_t i = 1; i <= 5; ++i)
            x.streams.push_back(derived(5, {i - 1}));
        EXPECT_TRUE(StreamGraph::build(x, 5));
        auto g = StreamGraph::build(x, 4);
        ASSERT_FALSE(g);
        EXPECT_NE(g.error().message.find("nesting depth"), std::string::npos) << g.error().message;
    }
}
