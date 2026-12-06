// BCJ2 x86 branch conversion (D-0056): a real executable and the
// known-answer input are split into the four BCJ2 streams and rebuilt
// exactly; branches whose targets lie outside the stream stay in MAIN;
// inputs without branches are left alone; malformed streams fail cleanly;
// the Maximum profile applies it to executables and Balanced does not.
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/selftest.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <string>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::bcj2_x86();
}

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file(const stdfs::path& p, ByteSpan b) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Result<Bytes> inverse(std::span<const Bytes> parts, std::uint64_t size, ByteSpan params = {}) {
    std::vector<ByteSpan> spans(parts.begin(), parts.end());
    return tf().inverse(spans, params, size, {});
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-bcj2-" + std::to_string(rd()) + std::to_string(rd()));
        stdfs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(path_, ec);
    }
    stdfs::path operator/(const char* s) const { return path_ / s; }

private:
    stdfs::path path_;
};

} // namespace

TEST(Bcj2, IsRegisteredAsAStableTransform) {
    const MethodEntry* e = Registry::instance().find("bcj2-x86");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->transform, &tf());
    EXPECT_EQ(e->info.id, method_id::bcj2_x86);
    EXPECT_EQ(e->info.id, 0x0087);
    EXPECT_EQ(e->info.version, 1);
    EXPECT_EQ(e->info.kind, MethodKind::transform);
    EXPECT_FALSE(e->info.pinned_encoder);
    EXPECT_TRUE(e->info.safe_for_untrusted);
    EXPECT_TRUE(e->info.stable_public_format);
}

TEST(Bcj2, ExecutableIsSplitIntoFourStreamsAndRebuiltExactly) {
    const Bytes exe = read_file(PACKER_TEST_EXE);
    ASSERT_GT(exe.size(), 1u << 20);
    auto out = tf().forward(exe, {});
    ASSERT_TRUE(out) << out.error().message;
    ASSERT_TRUE(*out);
    const TransformOutput& o = **out;
    EXPECT_TRUE(o.params.empty());
    ASSERT_EQ(o.parts.size(), 4u);
    EXPECT_EQ(o.parts[0].size() + o.parts[1].size() + o.parts[2].size(), exe.size());
    EXPECT_EQ(o.parts[1].size() % 4, 0u);
    EXPECT_EQ(o.parts[2].size() % 4, 0u);
    // A compiled executable has thousands of calls.
    EXPECT_GT(o.parts[1].size() / 4, 1000u);
    EXPECT_NE(o.note.find("calls"), std::string::npos);
    auto back = inverse(o.parts, exe.size());
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, exe);
    // The recorded size is binding.
    EXPECT_FALSE(inverse(o.parts, exe.size() - 1));
    EXPECT_FALSE(inverse(o.parts, exe.size() + 1));
    // The output does not depend on anything but the input.
    auto again = tf().forward(exe, {});
    ASSERT_TRUE(again && *again);
    EXPECT_EQ((*again)->parts, o.parts);
}

TEST(Bcj2, TargetsInsideTheStreamAreConvertedAndOthersKept) {
    const Bytes in = engine::bcj2_kat_input();
    ASSERT_EQ(in.size(), 1024u);
    std::size_t calls = 0, jumps = 0;
    for (std::size_t k = 0; k * 16 + 6 <= in.size(); ++k) {
        if (k % 7 == 6)
            continue; // target outside the buffer
        (k % 3 == 0 ? calls : jumps) += 1;
    }
    auto out = tf().forward(in, {});
    ASSERT_TRUE(out && *out);
    const auto& parts = (*out)->parts;
    EXPECT_EQ(parts[1].size(), 4 * calls);
    EXPECT_EQ(parts[2].size(), 4 * jumps);
    auto back = inverse(parts, in.size());
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, in);
}

TEST(Bcj2, InputsWithoutBranchesAreLeftAlone) {
    const std::string text(100000, 'a');
    auto out = tf().forward(as_bytes(text), {});
    ASSERT_TRUE(out);
    EXPECT_FALSE(*out);
    auto empty = tf().forward({}, {});
    ASSERT_TRUE(empty);
    EXPECT_FALSE(*empty);
}

TEST(Bcj2, InverseRejectsMalformedInput) {
    const Bytes in = engine::bcj2_kat_input();
    auto out = tf().forward(in, {});
    ASSERT_TRUE(out && *out);
    const std::vector<Bytes> good = (*out)->parts;
    ASSERT_TRUE(inverse(good, in.size()));
    auto fails = [&](std::vector<Bytes> parts, std::uint64_t size, ByteSpan params = {}) {
        auto r = inverse(parts, size, params);
        return !r && r.error().code == ErrorCode::corrupt;
    };
    // Part count, parameters, and recorded size.
    EXPECT_TRUE(fails({good[0], good[1], good[2]}, in.size()));
    EXPECT_TRUE(fails({good[0], good[1], good[2], good[3], good[3]}, in.size()));
    const Bytes params{1};
    EXPECT_TRUE(fails(good, in.size(), params));
    EXPECT_TRUE(fails(good, 512ull << 20));
    // Stream sizes: CALL or JUMP not a multiple of 4, sizes not adding up,
    // range-coder stream too short, unused bytes after the CALL, JUMP, or RC
    // stream (extra MAIN bytes are data).
    {
        auto p = good;
        p[1].pop_back();
        EXPECT_TRUE(fails(p, in.size() - 1));
    }
    {
        auto p = good;
        p[0].pop_back();
        EXPECT_TRUE(fails(p, in.size()));
    }
    EXPECT_TRUE(fails({good[0], good[1], good[2], Bytes(4, 0)}, in.size()));
    for (std::size_t k : {1u, 2u, 3u}) {
        auto p = good;
        p[k].insert(p[k].end(), 4, 0);
        EXPECT_TRUE(fails(p, in.size() + (k < 3 ? 4 : 0))) << "stream " << k + 1;
    }
    // An empty stream set is rejected without reading anything.
    EXPECT_TRUE(fails({{}, {}, {}, {}}, 0));
    // Mutations fail cleanly or rebuild a stream of the recorded size; the
    // archive's digest catches the latter.
    std::mt19937 g(11);
    for (int i = 0; i < 600; ++i) {
        auto p = good;
        Bytes& m = p[g() % 4];
        if (m.empty())
            continue;
        switch (i % 3) {
        case 0:
            m[g() % m.size()] ^= static_cast<std::uint8_t>(1u << (g() % 8));
            break;
        case 1:
            m.resize(g() % m.size());
            break;
        default:
            m.insert(m.begin() + static_cast<std::ptrdiff_t>(g() % m.size()), static_cast<std::uint8_t>(g()));
            break;
        }
        auto r = inverse(p, in.size());
        if (r) {
            EXPECT_EQ(r->size(), in.size());
        } else {
            EXPECT_EQ(r.error().code, ErrorCode::corrupt);
        }
    }
}

TEST(Bcj2, MaximumAppliesItToExecutablesAndBalancedDoesNot) {
    for (const char* name : {"Maximum", "Extreme"})
        EXPECT_TRUE(config::method_enabled(*config::find_builtin(name), "bcj2-x86")) << name;
    for (const char* name : {"Quick", "Balanced", "Archive Preservation", "Fast Extraction", "Custom"})
        EXPECT_FALSE(config::method_enabled(*config::find_builtin(name), "bcj2-x86")) << name;

    TempDir t;
    stdfs::create_directories(t / "in");
    // The first 512 KiB of an executable keep its PE header.
    const Bytes exe = read_file(PACKER_TEST_EXE);
    ASSERT_GT(exe.size(), 512u << 10);
    write_file(t / "in/prog.exe", ByteSpan(exe).first(512u << 10));
    for (const char* name : {"Maximum", "Balanced"}) {
        engine::CreateOptions o;
        o.inputs = {t / "in"};
        o.output = t / "x.pkra";
        o.profile = *config::find_builtin(name);
        // Whether BCJ2 pays on this slice is the guard's decision (D-0061);
        // this checks which profiles try it.
        o.profile.optimization.transform_guard = false;
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        auto c = engine::create_archive(o, pr);
        ASSERT_TRUE(c) << name << ": " << c.error().message;
        bool applied = false;
        for (const auto& r : c->transforms)
            if (r.method == "bcj2-x86" && r.applied)
                applied = true;
        EXPECT_EQ(applied, std::string_view(name) == "Maximum") << name;
        stdfs::remove_all(t / "out");
        engine::ExtractOptions eo;
        eo.archive = t / "x.pkra";
        eo.destination = t / "out";
        auto x = engine::extract_archive(eo, pr);
        ASSERT_TRUE(x) << name << ": " << x.error().message;
        EXPECT_EQ(read_file(t / "out/in/prog.exe"), read_file(t / "in/prog.exe")) << name;
    }
}
