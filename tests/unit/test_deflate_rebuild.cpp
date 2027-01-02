// DEFLATE reconstruction (D-0027): the pinned encoder
// matches independently computed zlib 1.3.1 output, every container kind is
// found and rebuilt bit-exactly, foreign encoders and damaged streams are
// left alone, and the inverse rejects malformed parameters. Archives store
// transformed files as derived streams that extract and verify bit-exactly,
// under the control of profiles and format rules, deterministically.
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "core/serialize.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/inspect.hpp"
#include "engine/optimizer.hpp"
#include "engine/verify.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <libdeflate.h>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <zlib.h>

using namespace packer;
using namespace packer::testdata;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::deflate_rebuild();
}

// Same generator as the Python script that produced the reference values.
Bytes kat_input() {
    static const char* words[] = {"alpha ",   "beta ", "gamma ", "delta ",
                                  "epsilon ", "zeta ", "eta ",   "theta "};
    Bytes out;
    std::uint32_t s = 12345;
    for (int i = 0; i < 40000; ++i) {
        s = (s * 1103515245u + 12345u) & 0x7fffffffu;
        const std::string_view w = words[(s >> 16) & 7];
        out.insert(out.end(), w.begin(), w.end());
        if (((s >> 8) & 15) == 0)
            out.push_back('\n');
    }
    return out;
}

void chunk(Bytes& png, const char* type, const Bytes& data) {
    be32(png, static_cast<std::uint32_t>(data.size()));
    Bytes td(type, type + 4);
    td.insert(td.end(), data.begin(), data.end());
    png.insert(png.end(), td.begin(), td.end());
    be32(png, crc(td));
}

// A filtered RGB image whose zlib stream is split over IDAT chunks of `split` bytes.
Bytes png_file(std::size_t split, int level = 6, int strategy = 1) {
    const std::uint32_t w = 200, h = 150;
    Bytes raw;
    for (std::uint32_t y = 0; y < h; ++y) {
        raw.push_back(1); // Sub filter
        for (std::uint32_t x = 0; x < w * 3; ++x)
            raw.push_back(static_cast<std::uint8_t>((x * 7 + y * 3) % 251 < 9 ? 5 : 1));
    }
    Bytes png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    Bytes ihdr;
    be32(ihdr, w);
    be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk(png, "IHDR", ihdr);
    Bytes text{'C', 'o', 'm', 'm', 'e', 'n', 't', 0, 0};
    const Bytes comment = zlib_stream(kat_input(), 9);
    text.insert(text.end(), comment.begin(), comment.end());
    chunk(png, "zTXt", text);
    const Bytes z = zlib_stream(raw, level, 15, 8, strategy);
    for (std::size_t i = 0; i < z.size(); i += split)
        chunk(png, "IDAT",
              Bytes(z.begin() + static_cast<std::ptrdiff_t>(i),
                    z.begin() + static_cast<std::ptrdiff_t>(std::min(z.size(), i + split))));
    chunk(png, "IEND", {});
    return png;
}

struct Applied {
    TransformOutput out;
    Bytes back;
};

// forward, then inverse; the inverse must reproduce the input exactly.
std::optional<Applied> round_trip(const Bytes& in, std::uint64_t max_expansion = 0) {
    TransformContext ctx;
    ctx.max_expansion = max_expansion;
    auto f = tf().forward(in, ctx);
    EXPECT_TRUE(f) << f.error().message;
    if (!f || !*f)
        return std::nullopt;
    const std::vector<ByteSpan> parts((*f)->parts.begin(), (*f)->parts.end());
    auto back = tf().inverse(parts, (*f)->params, in.size(), ctx);
    EXPECT_TRUE(back) << back.error().message;
    if (!back)
        return std::nullopt;
    EXPECT_EQ(*back, in);
    return Applied{std::move(**f), std::move(*back)};
}

std::size_t rebuilt(const TransformOutput& o) {
    return static_cast<std::size_t>(std::stoul(o.note));
}

// Streams and what the inverse makes them from, without a residual.
struct Encoded {
    Bytes params, inflated, file;
};
struct Setting {
    int level, mem, wbits, strategy; // strategy 0x10: libdeflate
};

Encoded encode(const std::vector<std::pair<Setting, Bytes>>& streams) {
    Encoded e;
    Writer w;
    w.varint(streams.size());
    for (const auto& [set, data] : streams) {
        Bytes body;
        if (set.strategy == 0x10) {
            libdeflate_compressor* c = libdeflate_alloc_compressor(set.level);
            body.resize(libdeflate_deflate_compress_bound(c, data.size()));
            body.resize(libdeflate_deflate_compress(c, data.data(), data.size(), body.data(), body.size()));
            libdeflate_free_compressor(c);
        } else {
            auto z = transforms::pinned_deflate(data, set.level, set.mem, set.wbits, set.strategy);
            EXPECT_TRUE(z) << z.error().message;
            body = std::move(*z);
        }
        for (const int v : {set.level, set.mem, set.wbits, set.strategy})
            w.u8(static_cast<std::uint8_t>(v));
        w.varint(data.size());
        w.varint(1); // one segment, right after the last
        w.varint(0);
        w.varint(body.size());
        e.inflated.insert(e.inflated.end(), data.begin(), data.end());
        e.file.insert(e.file.end(), body.begin(), body.end());
    }
    e.params = w.take();
    return e;
}

// The inflated data in blocks that are made when they are read and are gone
// when nothing views them, like the decoded blocks of an archive. The first one
// is `shorter` bytes shorter than the others.
struct BlockParts final : PartSource {
    const Bytes& inflated;
    std::uint64_t block, shorter;
    std::uint64_t fail_from = ~std::uint64_t{0};
    std::function<void()> on_load;
    std::size_t most = 0; // blocks in memory at once

    BlockParts(const Bytes& data, std::uint64_t block_size, std::uint64_t first_shorter = 0)
        : inflated(data), block(block_size), shorter(first_shorter) {}
    std::size_t count() const override { return 2; }
    std::uint64_t size(std::size_t part) const override { return part == 1 ? inflated.size() : 0; }
    Result<PartView> read(std::size_t part, std::uint64_t offset, std::uint64_t length) override {
        PartView v;
        for (std::uint64_t done = 0; part == 1 && done < length;) {
            const std::uint64_t at = offset + done;
            if (at >= fail_from)
                return make_error(ErrorCode::verification_failed, "part is damaged");
            load(index(at));
            const ByteSpan rest = ByteSpan(*held_).subspan(static_cast<std::size_t>(at - start(*at_)));
            const ByteSpan piece =
                rest.first(static_cast<std::size_t>(std::min<std::uint64_t>(rest.size(), length - done)));
            if (piece.size() == length) {
                v.owner = held_;
                v.bytes = piece;
                return v;
            }
            v.copy.insert(v.copy.end(), piece.begin(), piece.end());
            v.bytes = v.copy;
            done += piece.size();
        }
        return v;
    }
    PartRun run(std::size_t part, std::uint64_t offset, std::uint64_t limit) override {
        if (part != 1 || limit == 0)
            return {limit, false};
        return {std::min(limit, start(index(offset) + 1) - offset), at_ != index(offset)};
    }

private:
    std::uint64_t index(std::uint64_t offset) const { return (offset + shorter) / block; }
    std::uint64_t start(std::uint64_t i) const { return i == 0 ? 0 : i * block - shorter; }
    void load(std::uint64_t i) {
        if (at_ == i)
            return;
        held_.reset(); // the reader keeps nothing of a block it is done with
        const auto in_memory = std::ranges::count_if(made_, [](const auto& b) { return !b.expired(); });
        most = std::max(most, static_cast<std::size_t>(in_memory) + 1);
        if (on_load)
            on_load();
        const auto from = inflated.begin() + static_cast<std::ptrdiff_t>(start(i));
        const auto to = inflated.begin() +
                        static_cast<std::ptrdiff_t>(std::min<std::uint64_t>(start(i + 1), inflated.size()));
        held_ = std::make_shared<const Bytes>(from, to);
        made_.emplace_back(held_);
        at_ = i;
    }

    std::shared_ptr<const Bytes> held_;
    std::optional<std::uint64_t> at_;
    std::vector<std::weak_ptr<const Bytes>> made_;
};

} // namespace

TEST(DeflateRebuild, IsRegisteredAsAPinnedTransform) {
    const MethodEntry* e = Registry::instance().find("deflate-rebuild");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->transform, &tf());
    EXPECT_EQ(e->info.id, method_id::deflate_rebuild);
    EXPECT_EQ(e->info.version, 2); // v1: zlib 1.3.1; v2 adds libdeflate 1.24 and Zopfli 1.0.3
    EXPECT_TRUE(Registry::instance().can_decode(method_id::deflate_rebuild, 1));
    EXPECT_TRUE(Registry::instance().can_decode(method_id::deflate_rebuild, 2));
    EXPECT_EQ(e->info.library_version, "1.3.1");
    EXPECT_TRUE(e->info.pinned_encoder && e->info.safe_for_untrusted && e->info.whole_buffer);
    EXPECT_EQ(std::string(zlibVersion()), "1.3.1");
}

// The engine sets the limit for documents: a stream that inflates further
// saves little for the work and memory its inflated data costs.
TEST(DeflateRebuild, StreamsAboveTheInflationLimitStayCompressed) {
    const Bytes plain = zlib_stream(kat_input(), 9), sparse = zlib_stream(Bytes(200000, 0), 9);
    Bytes in{'a', 'b', 'c'};
    in.insert(in.end(), plain.begin(), plain.end());
    in.insert(in.end(), sparse.begin(), sparse.end());
    in.push_back('z');
    TransformContext ctx;
    auto all = tf().forward(in, ctx);
    ASSERT_TRUE(all && *all);
    EXPECT_EQ(rebuilt(**all), 2u);
    ctx.max_stream_inflation = 24;
    auto some = tf().forward(in, ctx);
    ASSERT_TRUE(some && *some);
    EXPECT_EQ(rebuilt(**some), 1u);
    EXPECT_NE((*some)->note.find("; 1 stream inflating 24 times or more kept as is"), std::string::npos)
        << (*some)->note;
    EXPECT_EQ((*some)->parts[1], kat_input());
    EXPECT_NE(std::search((*some)->parts[0].begin(), (*some)->parts[0].end(), sparse.begin(), sparse.end()),
              (*some)->parts[0].end());
    const std::vector<ByteSpan> parts((*some)->parts.begin(), (*some)->parts.end());
    auto back = tf().inverse(parts, (*some)->params, in.size(), {});
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, in);

    ctx.max_stream_inflation = 2; // nothing left to rebuild
    auto none = tf().forward(in, ctx);
    ASSERT_TRUE(none);
    EXPECT_FALSE(*none);
}

// The inverse asks for the inflated data one stream at a time, and passes on
// the error of a part that cannot be read.
TEST(DeflateRebuild, InverseReadsOneStreamAtATime) {
    struct Copies final : PartSource {
        const std::vector<Bytes>& parts;
        std::uint64_t longest = 0, read_bytes = 0;
        std::optional<std::uint64_t> fail_from;
        explicit Copies(const std::vector<Bytes>& p) : parts(p) {}
        std::size_t count() const override { return parts.size(); }
        std::uint64_t size(std::size_t i) const override { return parts[i].size(); }
        Result<PartView> read(std::size_t i, std::uint64_t offset, std::uint64_t length) override {
            if (i == 1) {
                longest = std::max(longest, length);
                read_bytes += length;
                if (fail_from && offset >= *fail_from)
                    return make_error(ErrorCode::verification_failed, "part is damaged");
            }
            const auto from = parts[i].begin() + static_cast<std::ptrdiff_t>(offset);
            PartView v;
            v.copy.assign(from, from + static_cast<std::ptrdiff_t>(length));
            v.bytes = v.copy;
            return v;
        }
    };
    Bytes in;
    std::size_t total = 0, longest = 0;
    for (int i = 1; i <= 5; ++i) {
        Bytes data = kat_input();
        data.resize(data.size() / 5 * static_cast<std::size_t>(i));
        total += data.size();
        longest = std::max(longest, data.size());
        const Bytes z = zlib_stream(data, 6);
        in.push_back(static_cast<std::uint8_t>(i));
        in.insert(in.end(), z.begin(), z.end());
    }
    const auto a = round_trip(in);
    ASSERT_TRUE(a);
    ASSERT_EQ(rebuilt(a->out), 5u);
    Copies source(a->out.parts);
    auto back = tf().inverse_from(source, a->out.params, in.size(), {});
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, in);
    EXPECT_EQ(source.longest, longest);
    EXPECT_EQ(source.read_bytes, total);
    source.fail_from = 1;
    auto damaged = tf().inverse_from(source, a->out.params, in.size(), {});
    ASSERT_FALSE(damaged);
    EXPECT_EQ(damaged.error().code, ErrorCode::verification_failed);
    EXPECT_EQ(damaged.error().message, "part is damaged");
}

// zlib gets its input in pieces where a stream crosses blocks, and must write
// the same bytes as from one buffer. When a piece ends less than 262 bytes before
// a multiple of the window size, as the blocks of two layouts do, the window
// slides earlier, and a match over the largest distance that starts 262 bytes
// before the multiple is lost. The data repeats at that distance, with a break in
// front of each of these places so that a match starts there.
TEST(DeflateRebuild, InputInPiecesGivesTheSameStreams) {
    std::vector<std::pair<Setting, Bytes>> streams;
    std::mt19937 g(20261226);
    for (int wbits = 9; wbits <= 15; ++wbits) {
        Bytes data(3u << 15);
        const std::size_t window = std::size_t{1} << wbits, distance = window - 262;
        for (std::size_t i = 0; i < data.size(); ++i)
            data[i] = i < distance                 ? static_cast<std::uint8_t>(g())
                      : i % window == distance - 1 ? static_cast<std::uint8_t>(~data[i - distance])
                                                   : data[i - distance];
        for (int strategy = 0; strategy <= 4; ++strategy)
            for (const int level : {1, 4, 6, 9})
                streams.push_back({{level, 1 + static_cast<int>(streams.size()) % 9, wbits, strategy}, data});
        streams.push_back({{6, 15, 15, 0x10}, data});
    }
    const Encoded e = encode(streams);
    for (const auto& [block, shorter] :
         {std::pair{1u << 15, 1u}, std::pair{1u << 16, 1u}, std::pair{99991u, 0u}})
        for (const unsigned threads : {1u, 4u}) {
            BlockParts parts(e.inflated, block, shorter);
            TransformContext ctx;
            ctx.threads = threads;
            const auto back = tf().inverse_from(parts, e.params, e.file.size(), ctx);
            ASSERT_TRUE(back) << back.error().message << ", blocks of " << block << ", " << threads
                              << " threads";
            EXPECT_TRUE(*back == e.file) << "blocks of " << block << ", " << threads << " threads";
        }
}

// However many threads encode, the next block is read only when the views of
// all but one are gone. Errors and cancelling end the threads.
TEST(DeflateRebuild, InverseHoldsTwoBlocksAtMost) {
    std::vector<std::pair<Setting, Bytes>> streams;
    std::mt19937 g(1);
    for (std::size_t i = 0; i < 60; ++i) { // some of several blocks, some of a few bytes, one empty
        Bytes data(i == 7 ? 0 : i % 10 == 3 ? 700000 : 1 + g() % 60000);
        for (std::size_t k = 0; k < data.size(); ++k)
            data[k] = static_cast<std::uint8_t>(k % 1000 < 990 ? i : g());
        streams.push_back({{i % 3 == 0 ? 9 : 1, 8, 15, 0}, std::move(data)});
    }
    const Encoded e = encode(streams);
    for (const unsigned threads : {1u, 2u, 3u, 8u}) {
        TransformContext ctx;
        ctx.threads = threads;
        BlockParts parts(e.inflated, 256u << 10);
        const auto back = tf().inverse_from(parts, e.params, e.file.size(), ctx);
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_TRUE(*back == e.file) << threads << " threads";
        EXPECT_LE(parts.most, threads == 1 ? 1u : 2u) << threads << " threads";

        BlockParts damaged(e.inflated, 256u << 10);
        damaged.fail_from = e.inflated.size() / 2;
        const auto failed = tf().inverse_from(damaged, e.params, e.file.size(), ctx);
        ASSERT_FALSE(failed);
        EXPECT_EQ(failed.error().message, "part is damaged") << threads << " threads";

        BlockParts stopped(e.inflated, 256u << 10);
        std::stop_source stop;
        stopped.on_load = [&, loads = 0]() mutable {
            if (++loads == 3)
                stop.request_stop();
        };
        ctx.stop = stop.get_token();
        const auto cancelled = tf().inverse_from(stopped, e.params, e.file.size(), ctx);
        ASSERT_FALSE(cancelled);
        EXPECT_EQ(cancelled.error().code, ErrorCode::cancelled) << threads << " threads";
    }
}

// Reference values computed with Python 3.12's zlib 1.3.1 (an independent
// build of the same library): compressobj(level, DEFLATED, -wbits, mem,
// strategy) over kat_input(). Any encoder change breaks reconstruction of
// existing archives and must get a new method version instead.
TEST(DeflateRebuild, PinnedEncoderMatchesReferenceZlib) {
    const Bytes in = kat_input();
    ASSERT_EQ(in.size(), 232539u);
    ASSERT_EQ(crc(in), 0xcb856ce3u);
    struct Kat {
        int level, mem, wbits, strategy;
        std::size_t size;
        std::uint32_t crc;
    } kats[] = {{1, 8, 15, 0, 44388, 0x29ad826bu},  {6, 8, 15, 0, 29758, 0x3729b674u},
                {9, 8, 15, 0, 26944, 0x270ad922u},  {9, 9, 15, 0, 26944, 0x270ad922u},
                {6, 8, 15, 1, 29773, 0x1ffc04b9u},  {4, 8, 15, 1, 34805, 0xa734c7c0u},
                {6, 8, 10, 0, 32777, 0x08e86bf8u},  {3, 9, 12, 0, 35981, 0x807808c8u},
                {9, 9, 15, 2, 104177, 0x8f6227c5u}, {6, 8, 15, 3, 104330, 0xc7553b15u},
                {6, 8, 15, 4, 38432, 0xd2b15439u}};
    for (const auto& k : kats) {
        SCOPED_TRACE(
            std::format("level {} mem {} wbits {} strategy {}", k.level, k.mem, k.wbits, k.strategy));
        const Bytes z = body(in, k.level, k.mem, k.wbits, k.strategy);
        EXPECT_EQ(z.size(), k.size);
        EXPECT_EQ(crc(z), k.crc);
    }
    EXPECT_FALSE(transforms::pinned_deflate(in, 0, 8, 15, 0));
    EXPECT_FALSE(transforms::pinned_deflate(in, 6, 8, 8, 0));
}

TEST(DeflateRebuild, EverySearchedSettingIsFoundInZlibStreams) {
    const Bytes all = kat_input();
    const Bytes in(all.begin(), all.begin() + 60000);
    for (int level = 1; level <= 9; ++level)
        for (int mem : {8, 9})
            for (int strategy : {0, 1})
                for (int wbits : {15, 11}) {
                    SCOPED_TRACE(
                        std::format("level {} mem {} strategy {} wbits {}", level, mem, strategy, wbits));
                    Bytes file{'h', 'd', 'r'};
                    const Bytes z = zlib_stream(in, level, wbits, mem, strategy);
                    file.insert(file.end(), z.begin(), z.end());
                    file.insert(file.end(), {'t', 'a', 'i', 'l'});
                    auto r = round_trip(file);
                    ASSERT_TRUE(r);
                    EXPECT_EQ(rebuilt(r->out), 1u) << r->out.note;
                    ASSERT_EQ(r->out.parts.size(), 2u);
                    EXPECT_EQ(r->out.parts[1], in);                    // the inflated data
                    EXPECT_EQ(r->out.parts[0].size(), 3 + 2 + 4 + 4u); // prefix, zlib header, adler, tail
                }
}

TEST(DeflateRebuild, SearchingOnSeveralThreadsChoosesTheSameSettings) {
    // Streams whose settings come late in the search order, each followed by
    // a short one that several settings reproduce (the first in the order
    // is the one recorded).
    const Bytes all = kat_input();
    Bytes file{'h', 'd', 'r'};
    for (const auto& [level, mem, strategy] :
         {std::array{4, 9, 1}, std::array{2, 9, 0}, std::array{8, 8, 1}, std::array{6, 8, 0}}) {
        for (const std::size_t n : {50000u, 600u}) {
            const Bytes z = zlib_stream(Bytes(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(n)),
                                        level, 15, mem, strategy);
            file.insert(file.end(), z.begin(), z.end());
            file.insert(file.end(), {'-', '-'});
        }
    }
    TransformContext one, eight;
    one.threads = 1;
    eight.threads = 8;
    auto a = tf().forward(file, one);
    auto b = tf().forward(file, eight);
    ASSERT_TRUE(a && *a && b && *b);
    EXPECT_EQ(rebuilt(**a), 8u) << (*a)->note;
    EXPECT_EQ((*a)->params, (*b)->params);
    EXPECT_EQ((*a)->parts, (*b)->parts);
    EXPECT_EQ((*a)->note, (*b)->note);
}

TEST(DeflateRebuild, GzipMembersAreRebuilt) {
    const Bytes a = kat_input();
    const Bytes b(a.begin() + 1000, a.begin() + 90000);
    Bytes file = gzip_member(a, 9);
    const Bytes second = gzip_member(b, 1, "");
    file.insert(file.end(), second.begin(), second.end());
    auto r = round_trip(file);
    ASSERT_TRUE(r);
    EXPECT_EQ(rebuilt(r->out), 2u) << r->out.note;
    Bytes both = a;
    both.insert(both.end(), b.begin(), b.end());
    EXPECT_EQ(r->out.parts[1], both);
}

TEST(DeflateRebuild, ZipDeflateEntriesAreRebuiltAndOthersKept) {
    const Bytes a = kat_input();
    const Bytes file = zip_file({{"a.txt", a, true, 6},
                                 {"b.bin", Bytes(a.rbegin(), a.rend()), true, 9},
                                 {"c.txt", Bytes(a.begin(), a.begin() + 5000), false},
                                 {"tiny", {'x'}, true}});
    auto r = round_trip(file);
    ASSERT_TRUE(r);
    EXPECT_EQ(rebuilt(r->out), 2u) << r->out.note; // the stored and the tiny entry stay in the residual
}

TEST(DeflateRebuild, PngImageDataSplitAcrossChunksIsRebuilt) {
    for (std::size_t split : {std::size_t{1} << 20, std::size_t{8192}, std::size_t{1000}, std::size_t{3}}) {
        SCOPED_TRACE(split);
        auto r = round_trip(png_file(split));
        ASSERT_TRUE(r);
        EXPECT_EQ(rebuilt(r->out), 2u) << r->out.note; // IDAT and the zTXt comment
    }
}

TEST(DeflateRebuild, LibdeflateZopfliAndRleStreamsAreRebuiltInVersion2) {
    const Bytes full = kat_input();
    const Bytes small(full.begin(), full.begin() + 24000);
    // libdeflate (raw DEFLATE via codecs::deflate) wrapped in gzip.
    const BlockMethod& def = *Registry::instance().find("deflate")->block;
    auto ld = def.encode(small, default_params(def.info()), {});
    ASSERT_TRUE(ld);
    Bytes gz_ld{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
    gz_ld.insert(gz_ld.end(), ld->begin(), ld->end());
    le32(gz_ld, crc(small));
    le32(gz_ld, static_cast<std::uint32_t>(small.size()));
    auto r_ld = round_trip(gz_ld);
    ASSERT_TRUE(r_ld);
    EXPECT_EQ(rebuilt(r_ld->out), 1u);
    EXPECT_EQ(r_ld->out.parts[1], small);

    // Version 1 decoder refuses version 2 libdeflate parameters.
    TransformContext v1_ctx;
    v1_ctx.method_version = 1;
    const std::vector<ByteSpan> ld_parts(r_ld->out.parts.begin(), r_ld->out.parts.end());
    EXPECT_FALSE(tf().inverse(ld_parts, r_ld->out.params, gz_ld.size(), v1_ctx));

    // Zopfli (<= 64 KiB) wrapped in gzip.
    const BlockMethod& zop = *Registry::instance().find("zopfli")->block;
    auto zp = zop.encode(small, default_params(zop.info()), {});
    ASSERT_TRUE(zp);
    Bytes gz_zp{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 2, 3};
    gz_zp.insert(gz_zp.end(), zp->begin(), zp->end());
    le32(gz_zp, crc(small));
    le32(gz_zp, static_cast<std::uint32_t>(small.size()));
    auto r_zp = round_trip(gz_zp);
    ASSERT_TRUE(r_zp);
    EXPECT_EQ(rebuilt(r_zp->out), 1u);
    EXPECT_EQ(r_zp->out.parts[1], small);

    // zlib Z_RLE strategy stream.
    const Bytes rle_z = zlib_stream(small, 6, 15, 8, Z_RLE);
    auto r_rle = round_trip(rle_z);
    ASSERT_TRUE(r_rle);
    EXPECT_EQ(rebuilt(r_rle->out), 1u);
}

// A cancelled search does not wait for the Zopfli encoding it is in. Only the
// time shows that, so one try in five has to end early.
TEST(DeflateRebuild, StopsWithinAZopfliEncoding) {
    using clock = std::chrono::steady_clock;
    const Bytes full = kat_input();
    const Bytes in(full.begin(), full.begin() + 48000);
    auto zp = Registry::instance().find("zopfli")->block->encode(in, {14}, {});
    ASSERT_TRUE(zp);
    Bytes gz{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 2, 3};
    gz.insert(gz.end(), zp->begin(), zp->end());
    le32(gz, crc(in));
    le32(gz, static_cast<std::uint32_t>(in.size()));
    bool early = false;
    for (int attempt = 0; attempt < 5 && !early; ++attempt) {
        const auto start = clock::now();
        ASSERT_TRUE(tf().forward(gz, {}));
        const auto whole = clock::now() - start;
        std::stop_source stop;
        TransformContext ctx;
        ctx.stop = stop.get_token();
        const std::jthread later([&] {
            std::this_thread::sleep_for(whole / 4);
            stop.request_stop();
        });
        const auto again = clock::now();
        const auto r = tf().forward(gz, ctx);
        early = !r && clock::now() - again < whole / 2;
        if (!r) {
            EXPECT_EQ(r.error().code, ErrorCode::cancelled);
        }
    }
    EXPECT_TRUE(early);
}

namespace {

// `data` as raw DEFLATE that no single pass of an encoder gives: flushed in the middle.
Bytes flushed_deflate(const Bytes& data, int level) {
    z_stream z{};
    EXPECT_EQ(deflateInit2(&z, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY), Z_OK);
    Bytes out(data.size() + 1024);
    z.next_in = const_cast<Bytef*>(data.data());
    z.avail_in = static_cast<uInt>(data.size() / 2);
    z.next_out = out.data();
    z.avail_out = static_cast<uInt>(out.size());
    EXPECT_EQ(deflate(&z, Z_SYNC_FLUSH), Z_OK);
    z.avail_in = static_cast<uInt>(data.size() - data.size() / 2);
    EXPECT_EQ(deflate(&z, Z_FINISH), Z_STREAM_END);
    out.resize(out.size() - z.avail_out);
    deflateEnd(&z);
    return out;
}

Bytes as_gzip(const Bytes& raw, const Bytes& data) {
    Bytes g{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
    g.insert(g.end(), raw.begin(), raw.end());
    le32(g, crc(data));
    le32(g, static_cast<std::uint32_t>(data.size()));
    return g;
}

Bytes zopfli(const Bytes& data, std::int64_t iterations) {
    auto z = Registry::instance().find("zopfli")->block->encode(data, {iterations}, {});
    EXPECT_TRUE(z);
    return z ? *z : Bytes{};
}

// A ZIP file with `n` members of 300 bytes each.
Bytes zip_of_small_members(std::size_t n) {
    const Bytes text = kat_input();
    std::vector<ZipEntry> members;
    for (std::size_t i = 0; i < n; ++i) {
        const auto from = text.begin() + static_cast<std::ptrdiff_t>(i * 37 % (text.size() - 300));
        members.push_back({std::format("m{:05}.txt", i), Bytes(from, from + 300)});
    }
    return zip_file(members);
}

} // namespace

// Office files hold many small streams of other encoders. Zopfli's settings take
// a hundred times as long as all others together, and a stream that is larger than
// Zopfli would make it is none of its own. Only the time shows that it was not asked.
TEST(DeflateRebuild, AStreamTooLargeForZopfliDoesNotWaitForItsSettings) {
    using clock = std::chrono::steady_clock;
    const Bytes full = kat_input();
    const Bytes in(full.begin(), full.begin() + 48000);
    const Bytes other = as_gzip(flushed_deflate(in, 1), in);
    bool quick = false;
    for (int attempt = 0; attempt < 5 && !quick; ++attempt) {
        auto start = clock::now();
        ASSERT_FALSE(zopfli(in, 15).empty());
        const auto encoding = clock::now() - start;
        start = clock::now();
        auto r = tf().forward(other, {});
        ASSERT_TRUE(r);
        EXPECT_FALSE(*r);
        quick = clock::now() - start < encoding / 2;
    }
    EXPECT_TRUE(quick);
}

// Two settings are tried on each stream that could be Zopfli's. After eight
// misses without a hit, the rest of the file is not asked.
TEST(DeflateRebuild, EightZopfliMissesEndItsSearchInAFile) {
    const Bytes full = kat_input();
    std::vector<Bytes> near; // gzip members that Zopfli made with a setting that is not searched
    for (std::size_t at = 16000; near.size() < 4 && at + 16000 <= full.size(); at += 16000) {
        const Bytes in(full.begin() + static_cast<std::ptrdiff_t>(at),
                       full.begin() + static_cast<std::ptrdiff_t>(at + 16000));
        const Bytes five = zopfli(in, 5), fifteen = zopfli(in, 15);
        for (const std::int64_t iterations : {4, 6, 7, 8, 10, 12}) {
            const Bytes other = zopfli(in, iterations);
            if (other == five || other == fifteen)
                continue;
            near.push_back(as_gzip(other, in));
            break;
        }
    }
    ASSERT_EQ(near.size(), 4u);
    const Bytes in(full.begin(), full.begin() + 16000);
    const Bytes last = as_gzip(zopfli(in, 15), in);
    for (const std::size_t before : {std::size_t{3}, std::size_t{4}}) {
        SCOPED_TRACE(before);
        Bytes file;
        for (std::size_t i = 0; i < before; ++i)
            file.insert(file.end(), near[i].begin(), near[i].end());
        file.insert(file.end(), last.begin(), last.end());
        for (const unsigned threads : {1u, 4u}) {
            TransformContext ctx;
            ctx.threads = threads;
            auto r = tf().forward(file, ctx);
            ASSERT_TRUE(r);
            EXPECT_EQ(r->has_value(), before == 3);
        }
    }
}

// A stream's entry takes about 11 bytes of the 64 KiB that a stream table may
// have, so the limit of the format is its number of streams.
TEST(DeflateRebuild, AStreamTableHoldsAsManyStreamsAsTheFormatAllows) {
    const auto r = round_trip(zip_of_small_members(4000));
    ASSERT_TRUE(r);
    EXPECT_EQ(rebuilt(r->out), 4000u);
    EXPECT_LE(r->out.params.size(), 65536u);
    const auto more = round_trip(zip_of_small_members(4200));
    ASSERT_TRUE(more);
    EXPECT_EQ(rebuilt(more->out), 4096u);
}

TEST(DeflateRebuild, MoreStreamsThanATableHoldsAreCutIntoSections) {
    std::vector<transforms::DeflateSection> sections;
    const Bytes few = zip_of_small_members(4096);
    auto one = transforms::deflate_rebuild_sections(few, {}, sections);
    auto plain = tf().forward(few, {});
    ASSERT_TRUE(one && *one && plain && *plain);
    EXPECT_TRUE(sections.empty());
    EXPECT_EQ((*one)->params, (*plain)->params);
    EXPECT_EQ((*one)->parts, (*plain)->parts);
    EXPECT_EQ((*one)->note, (*plain)->note);

    const Bytes many = zip_of_small_members(9000);
    for (const unsigned threads : {1u, 4u}) {
        sections.clear();
        TransformContext ctx;
        ctx.threads = threads;
        auto none = transforms::deflate_rebuild_sections(many, ctx, sections);
        ASSERT_TRUE(none);
        EXPECT_FALSE(*none);
        ASSERT_EQ(sections.size(), 3u);
        std::uint64_t at = 0;
        std::vector<std::size_t> streams;
        for (const auto& s : sections) {
            EXPECT_EQ(s.offset, at);
            const std::vector<ByteSpan> parts(s.out.parts.begin(), s.out.parts.end());
            auto back = tf().inverse(parts, s.out.params, s.length, {});
            ASSERT_TRUE(back) << back.error().message;
            EXPECT_TRUE(
                std::ranges::equal(*back, ByteSpan(many).subspan(static_cast<std::size_t>(at),
                                                                 static_cast<std::size_t>(s.length))));
            at += s.length;
            streams.push_back(rebuilt(s.out));
        }
        EXPECT_EQ(at, many.size());
        EXPECT_EQ(streams, (std::vector<std::size_t>{4096, 4096, 808}));
    }
}

TEST(DeflateRebuild, StreamsFromOtherEncodersAreLeftAlone) {
    // A mid-stream Z_SYNC_FLUSH DEFLATE stream (as written by chunk-flushing
    // parallel encoders) is valid DEFLATE but not produced by single-pass
    // zlib, libdeflate, or Zopfli.
    const Bytes in = kat_input();
    z_stream zs{};
    ASSERT_EQ(deflateInit2(&zs, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY), Z_OK);
    Bytes flushed(in.size() + 1024);
    const std::size_t half = in.size() / 2;
    zs.next_in = const_cast<Bytef*>(in.data());
    zs.avail_in = static_cast<uInt>(half);
    zs.next_out = flushed.data();
    zs.avail_out = static_cast<uInt>(flushed.size());
    ASSERT_EQ(deflate(&zs, Z_SYNC_FLUSH), Z_OK);
    zs.next_in = const_cast<Bytef*>(in.data() + half);
    zs.avail_in = static_cast<uInt>(in.size() - half);
    ASSERT_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
    flushed.resize(flushed.size() - zs.avail_out);
    deflateEnd(&zs);

    Bytes g{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
    g.insert(g.end(), flushed.begin(), flushed.end());
    le32(g, crc(in));
    le32(g, static_cast<std::uint32_t>(in.size()));
    auto f = tf().forward(g, {});
    ASSERT_TRUE(f);
    EXPECT_FALSE(*f);

    // Mixed: the zlib member is rebuilt; the note counts the other one.
    const Bytes ok = gzip_member(in);
    g.insert(g.end(), ok.begin(), ok.end());
    auto r = round_trip(g);
    ASSERT_TRUE(r);
    EXPECT_EQ(rebuilt(r->out), 1u);
    EXPECT_NE(r->out.note.find("1 stream not reproducible"), std::string::npos) << r->out.note;
}

TEST(DeflateRebuild, DamagedTinyAndIncompressibleStreamsAreNotApplied) {
    const Bytes in = kat_input();
    Bytes cut = gzip_member(in);
    cut.resize(cut.size() / 2); // truncated stream
    auto f = tf().forward(cut, {});
    ASSERT_TRUE(f);
    EXPECT_FALSE(*f);

    auto t = tf().forward(gzip_member(Bytes{'a', 'b', 'c'}), {}); // body below the minimum
    ASSERT_TRUE(t);
    EXPECT_FALSE(*t);

    std::mt19937 g(1);
    Bytes noise(300000);
    for (auto& x : noise)
        x = static_cast<std::uint8_t>(g());
    auto n = tf().forward(noise, {}); // stray zlib-like headers in random data
    ASSERT_TRUE(n);
    EXPECT_FALSE(*n);
    auto ns = tf().forward(gzip_member(noise), {}); // zlib stores incompressible data: nothing to gain
    ASSERT_TRUE(ns);
    EXPECT_FALSE(*ns);
}

TEST(DeflateRebuild, ExpansionBudgetIsRespected) {
    const Bytes zeros(8u << 20, 0);
    const Bytes file = gzip_member(zeros); // about 8 KiB of DEFLATE for 8 MiB
    auto f = tf().forward(file, TransformContext{{}, 4u << 20});
    ASSERT_TRUE(f);
    EXPECT_FALSE(*f);
    auto r = round_trip(file, 16u << 20);
    ASSERT_TRUE(r);
    EXPECT_EQ(rebuilt(r->out), 1u);
}

TEST(DeflateRebuild, InverseRejectsMalformedInput) {
    const Bytes file = zip_file({{"a", kat_input(), true, 6}, {"b", kat_input(), true, 1}});
    auto f = tf().forward(file, {});
    ASSERT_TRUE(f && *f);
    const TransformOutput& o = **f;
    const std::vector<ByteSpan> parts(o.parts.begin(), o.parts.end());
    auto inv = [&](std::span<const ByteSpan> p, ByteSpan params, std::uint64_t size) {
        return tf().inverse(p, params, size, {});
    };
    EXPECT_TRUE(inv(parts, o.params, file.size()));
    EXPECT_FALSE(inv(parts, o.params, file.size() + 1));
    EXPECT_FALSE(inv(parts, o.params, file.size() - 1));
    EXPECT_FALSE(inv(std::span(parts).first(1), o.params, file.size()));
    const ByteSpan short_inflated = parts[1].first(parts[1].size() - 1);
    const ByteSpan swapped[] = {parts[0], short_inflated};
    EXPECT_FALSE(inv(swapped, o.params, file.size()));
    Bytes extra = o.params;
    extra.push_back(0);
    EXPECT_FALSE(inv(parts, extra, file.size()));
    Bytes bad_level = o.params;
    bad_level[1] = 0; // first stream's level
    EXPECT_FALSE(inv(parts, bad_level, file.size()));
    Bytes other_level = o.params;
    other_level[1] = other_level[1] == 6 ? 9 : 6; // valid, but a different stream comes out
    auto wrong = inv(parts, other_level, file.size());
    if (wrong) {
        EXPECT_NE(*wrong, file);
    }
    // Every truncation and many random mutations fail cleanly.
    for (std::size_t n = 0; n < o.params.size(); ++n)
        EXPECT_FALSE(inv(parts, ByteSpan(o.params).first(n), file.size()));
    std::mt19937 g(7);
    for (int i = 0; i < 300; ++i) { // the transform fuzz target covers this in depth
        Bytes p = o.params;
        p[g() % p.size()] ^= static_cast<std::uint8_t>(1u << (g() % 8));
        (void)inv(parts, p, file.size());
    }
}

namespace {

using packer::testsupport::TempDir;

void put(const stdfs::path& p, const Bytes& b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary)
        .write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// These tests check how decomposition works, on inputs too small for the
// transforms to pay; the guard (D-0061, test_transform_guard.cpp) would keep
// them as they are, so it is turned off.
config::Profile builtin(std::string_view name) {
    config::Profile p = *config::find_builtin(name);
    p.optimization.transform_guard = false;
    return p;
}

// gzip, PNG, and ZIP files, plus one file without DEFLATE data.
void deflate_corpus(const stdfs::path& dir) {
    const Bytes text = kat_input();
    Bytes gz = gzip_member(text, 9);
    const Bytes second = gzip_member(Bytes(text.begin(), text.begin() + 100000), 1, "");
    gz.insert(gz.end(), second.begin(), second.end());
    put(dir / "data.gz", gz);
    put(dir / "image.png", png_file(3000));
    put(dir / "docs.zip",
        zip_file({{"a.txt", text, true, 6}, {"b.txt", Bytes(text.begin(), text.begin() + 5000), false}}));
    put(dir / "plain.txt", Bytes(text.begin(), text.begin() + 60000));
}

Result<engine::CreateReport> create(const config::Profile& p, const stdfs::path& in, const stdfs::path& out,
                                    unsigned threads = 0) {
    engine::CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = p;
    o.threads = threads;
    o.deterministic = true;
    engine::Progress pr;
    return engine::create_archive(o, pr);
}

std::set<std::string> applied(const engine::CreateReport& r) {
    std::set<std::string> s;
    for (const auto& t : r.transforms)
        if (t.applied)
            s.insert(stdfs::path(t.item).filename().string());
    return s;
}

std::uint64_t derived_streams(const stdfs::path& archive) {
    auto r = archive::ArchiveReader::open(archive);
    return r ? engine::summarize(*r).derived_streams : ~0ull;
}

} // namespace

TEST(DeflateRebuildArchive, TransformedFilesExtractAndVerifyBitExactly) {
    TempDir t;
    deflate_corpus(t / "in");
    auto c = create(builtin("Balanced"), t / "in", t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_EQ(applied(*c), (std::set<std::string>{"data.gz", "image.png", "docs.zip"}));
    for (const auto& r : c->transforms) {
        EXPECT_FALSE(r.note.empty());
        // docs.zip is offered to container-split first; its one stored entry
        // has nothing to transform, so the split is not applied. image.png's
        // image data is offered to png-unfilter, which does not apply: its
        // Sub-filtered rows are smaller than the unfiltered pixels, so the
        // image data is not separated from the text chunk's stream either.
        const bool image = stdfs::path(r.item).filename() == "image.png";
        EXPECT_EQ(r.method, r.applied ? "deflate-rebuild"
                            : image   ? "png-unfilter"
                                      : "container-split")
            << r.item << ": " << r.note;
    }
    EXPECT_EQ(derived_streams(t / "x.pkra"), 3u);

    // With codecs that find the repeats across the inflated copies, the
    // transformed files cost far less than their DEFLATE originals. (Under
    // Balanced, zstd level 9 misses those distant repeats in this low-entropy
    // text and the transform is not smaller: docs/known-limitations.md L-014.)
    config::Profile max = builtin("Maximum");
    auto with = create(max, t / "in", t / "max.pkra");
    max.transforms["deflate-rebuild"] = false;
    auto without = create(max, t / "in", t / "plain.pkra");
    ASSERT_TRUE(with) << with.error().message;
    ASSERT_TRUE(without) << without.error().message;
    EXPECT_EQ(applied(*with).size(), 3u);
    EXPECT_TRUE(applied(*without).empty());
    EXPECT_EQ(derived_streams(t / "plain.pkra"), 0u);
    EXPECT_LT(with->archive_bytes * 2, without->archive_bytes);

    engine::Progress pr;
    auto v = engine::verify_archive(t / "x.pkra", {}, pr);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->problems.empty());
    EXPECT_TRUE(v->missing_methods.empty());
    engine::ExtractOptions eo;
    eo.archive = t / "x.pkra";
    eo.destination = t / "out";
    auto x = engine::extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (const char* f : {"data.gz", "image.png", "docs.zip", "plain.txt"})
        EXPECT_EQ(read_file(t / "out/in" / f), read_file(t / "in" / f)) << f;
}

TEST(DeflateRebuildArchive, ReconstructionIsRefusedBeforeExceedingReaderLimits) {
    TempDir t;
    put(t / "in/data.gz", gzip_member(kat_input(), 9));
    auto c = create(builtin("Balanced"), t / "in", t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    ASSERT_EQ(applied(*c).size(), 1u);
    auto find_derived = [](const archive::ArchiveReader& r) -> std::uint64_t {
        for (std::uint64_t i = 0; i < r.index().streams.size(); ++i)
            if (r.index().streams[i].kind == archive::StreamKind::derived)
                return i;
        return ~std::uint64_t{0};
    };
    auto r = archive::ArchiveReader::open(t / "x.pkra");
    ASSERT_TRUE(r) << r.error().message;
    const std::uint64_t id = find_derived(*r);
    ASSERT_NE(id, ~std::uint64_t{0});
    const auto peak = r->graph().peak_memory(id);
    const auto produced = r->graph().expanded_bytes(id);
    EXPECT_EQ(produced, r->index().streams[id].size);
    EXPECT_GT(peak, produced);
    auto whole = r->stream_bytes(id);
    ASSERT_TRUE(whole) << whole.error().message;
    EXPECT_EQ(*whole, read_file(t / "in/data.gz"));

    archive::ReadLimits tight;
    tight.max_whole_stream = peak - 1;
    auto small = archive::ArchiveReader::open(t / "x.pkra", tight);
    ASSERT_TRUE(small) << small.error().message;
    auto refused = small->stream_bytes(id);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ErrorCode::limit_exceeded);
    EXPECT_NE(refused.error().message.find("in memory"), std::string::npos) << refused.error().message;

    archive::ReadLimits no_output;
    no_output.max_reconstruction_bytes = produced - 1;
    auto capped = archive::ArchiveReader::open(t / "x.pkra", no_output);
    ASSERT_TRUE(capped) << capped.error().message;
    auto refused2 = capped->read_stream(id, [](ByteSpan) -> Status { return {}; });
    ASSERT_FALSE(refused2);
    EXPECT_EQ(refused2.error().code, ErrorCode::limit_exceeded);
    EXPECT_NE(refused2.error().message.find("produces"), std::string::npos) << refused2.error().message;
}

TEST(DeflateRebuildArchive, DecompositionLimitsBoundTheTransform) {
    TempDir t;
    put(t / "in/data.gz", gzip_member(kat_input(), 9));
    const std::uint64_t size = read_file(t / "in/data.gz").size();
    config::Profile p = builtin("Balanced");
    auto with = create(p, t / "in", t / "a.pkra");
    ASSERT_TRUE(with) << with.error().message;
    EXPECT_EQ(applied(*with).size(), 1u);
    // Depth 0: no stream transform is tried at all.
    p.resources.max_nesting_depth = 0;
    auto none = create(p, t / "in", t / "b.pkra");
    ASSERT_TRUE(none) << none.error().message;
    EXPECT_TRUE(none->transforms.empty());
    EXPECT_EQ(derived_streams(t / "b.pkra"), 0u);
    // Parts may not exceed the item's size: the inflated data does not fit.
    p.resources.max_nesting_depth = 8;
    p.resources.max_expansion_ratio = 1;
    auto tight = create(p, t / "in", t / "c.pkra");
    ASSERT_TRUE(tight) << tight.error().message;
    ASSERT_EQ(tight->transforms.size(), 1u);
    EXPECT_FALSE(tight->transforms[0].applied);
    EXPECT_EQ(derived_streams(t / "c.pkra"), 0u);
    EXPECT_EQ(engine::decomposition_budget(p, size), size);
    // The absolute cap counts the item itself.
    p.resources.max_expansion_ratio = 64;
    p.resources.max_expanded_mib = 16;
    EXPECT_EQ(engine::decomposition_budget(p, size), std::min<std::uint64_t>(64 * size, (16u << 20) - size));
}

TEST(DeflateRebuildArchive, ProfilesAndFormatRulesControlTheTransform) {
    TempDir t;
    deflate_corpus(t / "in");
    // Profiles with transforms off never try one.
    for (const char* name : {"Quick", "Archive Preservation", "Fast Extraction"}) {
        auto c = create(builtin(name), t / "in", t / (std::string(name) + ".pkra").c_str());
        ASSERT_TRUE(c) << name << ": " << c.error().message;
        EXPECT_TRUE(c->transforms.empty()) << name;
    }
    // Without a codec (--codec store) their parts would be stored expanded.
    config::Profile none = builtin("Maximum");
    ASSERT_TRUE(config::select_single_codec(none, "store"));
    auto stored = create(none, t / "in", t / "store.pkra");
    ASSERT_TRUE(stored) << stored.error().message;
    EXPECT_TRUE(stored->transforms.empty());
    // no_transforms and store rules exclude the files they match.
    config::Profile p = builtin("Maximum");
    p.format_rules.insert(p.format_rules.begin(), {{"*.gz", "no_transforms"}, {"*.png", "store"}});
    auto c = create(p, t / "in", t / "rules.pkra");
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_EQ(applied(*c), (std::set<std::string>{"docs.zip"}));
    for (const auto& r : c->transforms)
        EXPECT_EQ(stdfs::path(r.item).filename(), "docs.zip");
    EXPECT_EQ(derived_streams(t / "rules.pkra"), 1u);
    engine::ExtractOptions eo;
    eo.archive = t / "rules.pkra";
    eo.destination = t / "out";
    engine::Progress pr;
    auto x = engine::extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (const char* f : {"data.gz", "image.png", "docs.zip"})
        EXPECT_EQ(read_file(t / "out/in" / f), read_file(t / "in" / f)) << f;
}

TEST(DeflateRebuildArchive, TransformedArchivesAreDeterministic) {
    TempDir t;
    deflate_corpus(t / "in");
    auto one = create(builtin("Balanced"), t / "in", t / "one.pkra", 1);
    auto many = create(builtin("Balanced"), t / "in", t / "many.pkra", 4);
    ASSERT_TRUE(one) << one.error().message;
    ASSERT_TRUE(many) << many.error().message;
    EXPECT_EQ(applied(*one).size(), 3u);
    EXPECT_EQ(read_file(t / "one.pkra"), read_file(t / "many.pkra"));
}

// Every member of a ZIP file with more of them than one stream table holds is
// opened, and the archive reads back with the methods that there are (D-0112).
TEST(DeflateRebuildArchive, AZipFileWithManyMembersIsOpenedInSections) {
    TempDir t;
    const Bytes zip = zip_of_small_members(5000);
    put(t / "in/many.zip", zip);
    auto one = create(builtin("Balanced"), t / "in", t / "one.pkra", 1);
    auto many = create(builtin("Balanced"), t / "in", t / "many.pkra", 4);
    ASSERT_TRUE(one) << one.error().message;
    ASSERT_TRUE(many) << many.error().message;
    EXPECT_EQ(read_file(t / "one.pkra"), read_file(t / "many.pkra"));
    std::vector<std::string> steps;
    std::size_t streams = 0;
    for (const auto& r : many->transforms) {
        if (!r.applied)
            continue;
        steps.push_back(r.method);
        if (r.method == "deflate-rebuild")
            streams += static_cast<std::size_t>(std::stoul(r.note));
    }
    EXPECT_EQ(steps, (std::vector<std::string>{"container-split", "deflate-rebuild", "deflate-rebuild"}));
    EXPECT_EQ(streams, 5000u);
    engine::ExtractOptions eo;
    eo.archive = t / "many.pkra";
    eo.destination = t / "out";
    engine::Progress pr;
    auto x = engine::extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_EQ(read_file(t / "out/in/many.zip"), zip);

    // Without container-split, one table holds what it can.
    config::Profile p = builtin("Balanced");
    p.transforms["container-split"] = false;
    auto single = create(p, t / "in", t / "single.pkra");
    ASSERT_TRUE(single) << single.error().message;
    ASSERT_EQ(single->transforms.size(), 1u);
    EXPECT_TRUE(single->transforms[0].applied);
    EXPECT_TRUE(single->transforms[0].note.starts_with("4096 ")) << single->transforms[0].note;
}

TEST(DeflateRebuildArchive, DeflateShareCountsRebuiltAndPlain) {
    TransformContext ctx;
    ctx.threads = 2;
    ctx.max_expansion = 16u << 20;
    const Bytes gz = gzip_member(kat_input(), 6);
    const auto s_gz = transforms::deflate_share(gz, ctx);
    EXPECT_EQ(s_gz.deflate_streams_total, 1u);
    EXPECT_EQ(s_gz.deflate_streams_rebuilt, 1u);
    EXPECT_GT(s_gz.deflate_bytes_total, 0u);
    EXPECT_EQ(s_gz.deflate_bytes_rebuilt, s_gz.deflate_bytes_total);

    const Bytes plain(4096, std::uint8_t{'A'});
    const auto s_plain = transforms::deflate_share(plain, ctx);
    EXPECT_EQ(s_plain.deflate_streams_total, 0u);
    EXPECT_EQ(s_plain.deflate_bytes_total, 0u);
}

TEST(DeflateRebuild, TokenStreamPruningMatchesAllPinnedSettings) {
    const Bytes full = kat_input(); // 232,539 B (multi-block)
    const Bytes small(full.begin(), full.begin() + 6000);
    // 70,000 B exercises libdeflate level-1 final-block tail merge (65535 + 4465 < 70535).
    const Bytes tail_merge(full.begin(), full.begin() + 70000);
    Bytes rle_in;
    rle_in.reserve(80000);
    for (int i = 0; i < 4000; ++i)
        rle_in.insert(rle_in.end(), 20, static_cast<std::uint8_t>('A' + (i % 7)));
    const std::array<std::pair<const char*, const Bytes*>, 4> inputs = {
        {{"full", &full}, {"small", &small}, {"tail_merge", &tail_merge}, {"rle", &rle_in}}};

    auto wrap_gzip = [](ByteSpan raw, ByteSpan orig) {
        Bytes g{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
        g.insert(g.end(), raw.begin(), raw.end());
        le32(g, crc(orig));
        le32(g, static_cast<std::uint32_t>(orig.size()));
        return g;
    };

    for (const auto& [name, in_ptr] : inputs) {
        const Bytes& in = *in_ptr;
        const bool all_levels = std::string_view(name) != "full";
        // zlib Z_DEFAULT_STRATEGY (1..9 x mem 8..9) and Z_FILTERED (4..9 x mem 8..9)
        for (int s : {Z_DEFAULT_STRATEGY, Z_FILTERED}) {
            const int lmin = (s == Z_FILTERED) ? 4 : 1;
            for (int l = lmin; l <= 9; ++l) {
                if (!all_levels && l != 1 && l != 4 && l != 6 && l != 9)
                    continue;
                for (int m : {8, 9}) {
                    SCOPED_TRACE(std::format("{} zlib s={} l={} m={}", name, s, l, m));
                    const Bytes z = zlib_stream(in, l, 15, m, s);
                    auto r = round_trip(z);
                    ASSERT_TRUE(r);
                    EXPECT_EQ(rebuilt(r->out), 1u);
                }
            }
        }
        // zlib Z_RLE (deduped to level 6 in search_order; verify levels 1 and 9 match)
        for (int l : {1, 6, 9}) {
            SCOPED_TRACE(std::format("{} zlib Z_RLE l={}", name, l));
            auto r = round_trip(zlib_stream(in, l, 15, 8, Z_RLE));
            ASSERT_TRUE(r);
            EXPECT_EQ(rebuilt(r->out), 1u);
        }
        // zlib Z_HUFFMAN_ONLY (matches all levels)
        for (int l : {1, 9}) {
            SCOPED_TRACE(std::format("{} zlib Z_HUFFMAN_ONLY l={}", name, l));
            auto r = round_trip(zlib_stream(in, l, 15, 8, Z_HUFFMAN_ONLY));
            ASSERT_TRUE(r);
            EXPECT_EQ(rebuilt(r->out), 1u);
        }
        // zlib Z_FIXED (searched at levels 1, 6, 9, mem 8)
        for (int l : {1, 6, 9}) {
            SCOPED_TRACE(std::format("{} zlib Z_FIXED l={}", name, l));
            auto r = round_trip(zlib_stream(in, l, 15, 8, Z_FIXED));
            ASSERT_TRUE(r);
            EXPECT_EQ(rebuilt(r->out), 1u);
        }
        // libdeflate levels 1..12 (every algorithm tier on full; all 1..12 on smaller inputs)
        for (int l = 1; l <= 12; ++l) {
            if (!all_levels && l != 1 && l != 2 && l != 5 && l != 8 && l != 10 && l != 12)
                continue;
            SCOPED_TRACE(std::format("{} libdeflate l={}", name, l));
            libdeflate_compressor* c = libdeflate_alloc_compressor(l);
            ASSERT_NE(c, nullptr);
            Bytes raw(libdeflate_deflate_compress_bound(c, in.size()));
            const std::size_t n =
                libdeflate_deflate_compress(c, in.data(), in.size(), raw.data(), raw.size());
            libdeflate_free_compressor(c);
            ASSERT_GT(n, 0u);
            raw.resize(n);
            auto r = round_trip(wrap_gzip(raw, in));
            ASSERT_TRUE(r);
            EXPECT_EQ(rebuilt(r->out), 1u);
        }
    }
}

TEST(DeflateRebuild, ZlibHuffmanOverflowAndEdgeTreesHaveZeroFalseNegatives) {
    // Exponentially skewed byte frequencies force 15-bit Huffman length limiting
    // in both zlib 1.3.1 (gen_bitlen overflow) and libdeflate 1.24.
    Bytes skewed;
    constexpr std::array<std::size_t, 20> kFib = {1,  1,   2,   3,   5,   8,   13,   21,   34,   55,
                                                  89, 144, 233, 377, 610, 987, 1597, 2584, 4181, 6765};
    for (std::size_t i = 0; i < kFib.size(); ++i)
        skewed.insert(skewed.end(), kFib[i], static_cast<std::uint8_t>(i));
    // Two-symbol and single-symbol edge cases (sized so compressed body >= kMinBody = 64 B).
    Bytes single_sym(65536, 'Z');
    Bytes two_sym;
    for (int i = 0; i < 65536; ++i)
        two_sym.push_back(static_cast<std::uint8_t>((i & 1) ? 'A' : 'B'));

    auto wrap_gzip = [](ByteSpan raw, ByteSpan orig) {
        Bytes g{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
        g.insert(g.end(), raw.begin(), raw.end());
        le32(g, crc(orig));
        le32(g, static_cast<std::uint32_t>(orig.size()));
        return g;
    };
    const std::array<std::pair<const char*, const Bytes*>, 3> cases = {
        {{"skewed", &skewed}, {"single", &single_sym}, {"two", &two_sym}}};
    for (const auto& [name, ptr] : cases) {
        const Bytes& in = *ptr;
        for (int l : {1, 4, 6, 9}) {
            for (int m : {8, 9}) {
                SCOPED_TRACE(std::format("{} zlib l={} m={}", name, l, m));
                auto r = round_trip(zlib_stream(in, l, 15, m, Z_DEFAULT_STRATEGY));
                ASSERT_TRUE(r);
                EXPECT_EQ(rebuilt(r->out), 1u);
            }
        }
        for (int l = 1; l <= 12; ++l) {
            SCOPED_TRACE(std::format("{} libdeflate l={}", name, l));
            libdeflate_compressor* c = libdeflate_alloc_compressor(l);
            ASSERT_NE(c, nullptr);
            Bytes raw(libdeflate_deflate_compress_bound(c, in.size()));
            const std::size_t n =
                libdeflate_deflate_compress(c, in.data(), in.size(), raw.data(), raw.size());
            libdeflate_free_compressor(c);
            ASSERT_GT(n, 0u);
            raw.resize(n);
            auto r = round_trip(wrap_gzip(raw, in));
            ASSERT_TRUE(r);
            EXPECT_EQ(rebuilt(r->out), 1u);
        }
    }
}

TEST(DeflateRebuild, ZlibDeflateCacheCoversAllWindowBitsAndStrategies) {
    Bytes payload;
    static constexpr std::string_view kLine =
        "The quick brown fox jumps over the lazy dog 0123456789 abcdefghijklmnopqrstuvwxyz.\n";
    while (payload.size() < 40000)
        payload.insert(payload.end(), kLine.begin(), kLine.end());
    payload.resize(40000);
    Bytes combined;
    std::size_t expected = 0;
    for (int wb = 9; wb <= 15; ++wb) {
        for (int m : {8, 9}) {
            for (int l : {1, 6, 9}) {
                const Bytes z = zlib_stream(payload, l, wb, m, Z_DEFAULT_STRATEGY);
                combined.insert(combined.end(), z.begin(), z.end());
                ++expected;
            }
        }
    }
    auto r = round_trip(combined);
    ASSERT_TRUE(r);
    EXPECT_EQ(rebuilt(r->out), expected);
}

TEST(DeflateRebuild, ZipSpeculativeBatchIsDeterministicAcrossThreads) {
    auto raw_zlib = [](ByteSpan in, int level, int mem, int strat) {
        z_stream z{};
        EXPECT_EQ(deflateInit2(&z, level, Z_DEFLATED, -15, mem, strat), Z_OK);
        Bytes out(deflateBound(&z, static_cast<uLong>(in.size())));
        z.next_in = const_cast<Bytef*>(in.data());
        z.avail_in = static_cast<uInt>(in.size());
        z.next_out = out.data();
        z.avail_out = static_cast<uInt>(out.size());
        EXPECT_EQ(deflate(&z, Z_FINISH), Z_STREAM_END);
        out.resize(z.total_out);
        deflateEnd(&z);
        return out;
    };
    auto raw_libdef = [](ByteSpan in, int level) {
        libdeflate_compressor* c = libdeflate_alloc_compressor(level);
        Bytes out(libdeflate_deflate_compress_bound(c, in.size()));
        const std::size_t n = libdeflate_deflate_compress(c, in.data(), in.size(), out.data(), out.size());
        libdeflate_free_compressor(c);
        out.resize(n);
        return out;
    };
    auto append_zip_entry = [](Bytes& zip, std::string_view name, ByteSpan comp, ByteSpan orig) {
        le32(zip, 0x04034B50);
        le16(zip, 20);
        le16(zip, 0);
        le16(zip, 8);
        le16(zip, 0);
        le16(zip, 0);
        le32(zip, crc(orig));
        le32(zip, static_cast<std::uint32_t>(comp.size()));
        le32(zip, static_cast<std::uint32_t>(orig.size()));
        le16(zip, static_cast<std::uint16_t>(name.size()));
        le16(zip, 0);
        zip.insert(zip.end(), name.begin(), name.end());
        zip.insert(zip.end(), comp.begin(), comp.end());
    };

    Bytes zip;
    auto make_text = [](std::size_t n) {
        Bytes b;
        static constexpr std::string_view kLine =
            "Packer deflate rebuild speculative batch test line alpha beta gamma delta 0123456789.\n";
        while (b.size() < n)
            b.insert(b.end(), kLine.begin(), kLine.end());
        b.resize(n);
        return b;
    };
    for (int i = 0; i < 48; ++i) {
        Bytes data = make_text(20000 + (i % 7) * 1500);
        data[0] = static_cast<std::uint8_t>(i);
        Bytes comp;
        if (i % 6 == 0) {
            comp = raw_zlib(data, 6, 8, Z_DEFAULT_STRATEGY);
        } else if (i % 6 == 1) {
            comp = raw_zlib(data, 9, 9, Z_DEFAULT_STRATEGY);
        } else if (i % 6 == 2) {
            comp = raw_libdef(data, 6);
        } else if (i % 6 == 3) {
            comp = raw_libdef(data, 9);
        } else if (i % 6 == 4) {
            // Unmatched stream (memLevel 1 forces tiny blocks outside the memLevel 8/9 search grid).
            comp = raw_zlib(data, 6, 1, Z_DEFAULT_STRATEGY);
        } else {
            comp = raw_zlib(data, 1, 8, Z_DEFAULT_STRATEGY);
        }
        append_zip_entry(zip, std::format("e{:02d}.bin", i), comp, data);
    }

    std::optional<packer::TransformOutput> ref;
    for (unsigned th : {1u, 2u, 4u, 8u}) {
        packer::TransformContext ctx;
        ctx.threads = th;
        auto res = packer::transforms::deflate_rebuild().forward(zip, ctx);
        ASSERT_TRUE(res && *res) << "threads=" << th;
        std::vector<ByteSpan> spans;
        for (const auto& p : (*res)->parts)
            spans.push_back(p);
        auto inv = packer::transforms::deflate_rebuild().inverse(spans, (*res)->params, zip.size(), ctx);
        ASSERT_TRUE(inv) << "threads=" << th << ": " << inv.error().message;
        EXPECT_EQ(*inv, zip) << "threads=" << th;
        if (!ref) {
            ref = std::move(**res);
            EXPECT_EQ(rebuilt(*ref), 40u); // 48 - 8 unmatched (memLevel=1)
        } else {
            EXPECT_EQ((*res)->params, ref->params) << "params differ at threads=" << th;
            EXPECT_EQ((*res)->parts, ref->parts) << "parts differ at threads=" << th;
        }
    }
}

TEST(DeflateRebuild, InverseParallelMatchesSingleThreadedAndChecksCorrupt) {
    auto raw_zlib = [](ByteSpan in, int level, int mem, int strat) {
        z_stream z{};
        EXPECT_EQ(deflateInit2(&z, level, Z_DEFLATED, -15, mem, strat), Z_OK);
        Bytes out(deflateBound(&z, static_cast<uLong>(in.size())));
        z.next_in = const_cast<Bytef*>(in.data());
        z.avail_in = static_cast<uInt>(in.size());
        z.next_out = out.data();
        z.avail_out = static_cast<uInt>(out.size());
        EXPECT_EQ(deflate(&z, Z_FINISH), Z_STREAM_END);
        out.resize(z.total_out);
        deflateEnd(&z);
        return out;
    };
    auto raw_libdef = [](ByteSpan in, int level) {
        libdeflate_compressor* c = libdeflate_alloc_compressor(level);
        Bytes out(libdeflate_deflate_compress_bound(c, in.size()));
        const std::size_t n = libdeflate_deflate_compress(c, in.data(), in.size(), out.data(), out.size());
        libdeflate_free_compressor(c);
        out.resize(n);
        return out;
    };
    auto append_zip_entry = [](Bytes& zip, std::string_view name, ByteSpan comp, ByteSpan orig) {
        le32(zip, 0x04034B50);
        le16(zip, 20);
        le16(zip, 0);
        le16(zip, 8);
        le16(zip, 0);
        le16(zip, 0);
        le32(zip, crc(orig));
        le32(zip, static_cast<std::uint32_t>(comp.size()));
        le32(zip, static_cast<std::uint32_t>(orig.size()));
        le16(zip, static_cast<std::uint16_t>(name.size()));
        le16(zip, 0);
        zip.insert(zip.end(), name.begin(), name.end());
        zip.insert(zip.end(), comp.begin(), comp.end());
    };

    Bytes zip;
    static constexpr std::string_view kLine =
        "Packer parallel inverse round-trip test payload line alpha beta gamma delta 0123456789.\n";
    for (int i = 0; i < 24; ++i) {
        Bytes data;
        while (data.size() < 16384)
            data.insert(data.end(), kLine.begin(), kLine.end());
        data.resize(16384);
        data[0] = static_cast<std::uint8_t>(i);
        Bytes comp;
        switch (i % 6) {
        case 0:
            comp = raw_zlib(data, 1, 8, Z_DEFAULT_STRATEGY);
            break;
        case 1:
            comp = raw_zlib(data, 6, 8, Z_DEFAULT_STRATEGY);
            break;
        case 2:
            comp = raw_zlib(data, 9, 9, Z_DEFAULT_STRATEGY);
            break;
        case 3:
            comp = raw_libdef(data, 1);
            break;
        case 4:
            comp = raw_libdef(data, 6);
            break;
        default:
            comp = raw_libdef(data, 9);
            break;
        }
        append_zip_entry(zip, std::format("p{:02d}.bin", i), comp, data);
    }

    packer::TransformContext fctx;
    fctx.threads = 4;
    auto res = packer::transforms::deflate_rebuild().forward(zip, fctx);
    ASSERT_TRUE(res && *res);
    EXPECT_EQ(rebuilt(**res), 24u);
    std::vector<ByteSpan> spans;
    for (const auto& p : (*res)->parts)
        spans.push_back(p);

    for (unsigned th : {1u, 2u, 4u, 8u}) {
        packer::TransformContext ctx;
        ctx.threads = th;
        auto inv = packer::transforms::deflate_rebuild().inverse(spans, (*res)->params, zip.size(), ctx);
        ASSERT_TRUE(inv) << "threads=" << th << ": " << inv.error().message;
        EXPECT_EQ(*inv, zip) << "threads=" << th;
    }

    // Corrupt parameter rejection: truncated params.
    {
        packer::TransformContext ctx;
        ctx.threads = 4;
        const ByteSpan trunc(ByteSpan((*res)->params).first((*res)->params.size() - 1));
        auto bad = packer::transforms::deflate_rebuild().inverse(spans, trunc, zip.size(), ctx);
        ASSERT_FALSE(bad);
        EXPECT_EQ(bad.error().code, ErrorCode::corrupt);
    }
    // Wrong expected_size (too small and absurdly large — rejected as corrupt without OOM).
    for (std::uint64_t bad_size : {std::uint64_t{zip.size() - 1}, std::uint64_t{1} << 40}) {
        packer::TransformContext ctx;
        ctx.threads = 4;
        auto bad = packer::transforms::deflate_rebuild().inverse(spans, (*res)->params, bad_size, ctx);
        ASSERT_FALSE(bad) << "bad_size=" << bad_size;
        EXPECT_EQ(bad.error().code, ErrorCode::corrupt) << "bad_size=" << bad_size;
    }
    // Corrupted inflated byte causing re-encoded size mismatch.
    {
        Bytes bad_inf = (*res)->parts[1];
        bad_inf[100] ^= 0x55;
        std::vector<ByteSpan> bad_spans{(*res)->parts[0], bad_inf};
        packer::TransformContext ctx;
        ctx.threads = 4;
        auto bad = packer::transforms::deflate_rebuild().inverse(bad_spans, (*res)->params, zip.size(), ctx);
        ASSERT_FALSE(bad);
        EXPECT_EQ(bad.error().code, ErrorCode::corrupt);
    }
}
