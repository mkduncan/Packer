// Corruption handling (Phase 11): one flipped bit at every byte of an
// archive, and the archive cut short at many lengths. Each damaged copy is
// refused or reported by verification, or restores bit-exactly; extraction
// never restores different content under a final name. Damage to the index
// copy is reported too (it was not before this test: D-0051).
#include "engine/verify.hpp"
#include "fault_support.hpp"

#include <cstdint>
#include <format>

using namespace packer;
using namespace packer::engine;
using namespace packer::fault_support;

namespace {

std::uint64_t u64_at(const std::string& b, std::size_t o) {
    std::uint64_t v = 0;
    for (std::size_t k = 8; k-- > 0;)
        v = (v << 8) | static_cast<unsigned char>(b[o + k]);
    return v;
}

} // namespace

TEST(Corruption, EveryFlippedBitAndTruncationIsDetectedOrHarmless) {
    TempDir t;
    put(t / "in/a.txt", std::string(3000, 'a') + "end of a");
    put(t / "in/sub/b.bin", noise(700, 5));
    put(t / "in/sub/c.txt", "the third file\n");
    ASSERT_TRUE(create(t / "in", t / "x.pkra"));
    const std::string good = get(t / "x.pkra");
    ASSERT_GT(good.size(), 500u);
    // Trailer (docs/format/format-v1.md): primary and secondary index offsets, record size.
    const std::size_t trailer = good.size() - 64;
    const std::uint64_t copy = u64_at(good, trailer + 16), record = u64_at(good, trailer + 24);
    ASSERT_NE(copy, 0u);

    std::size_t detected = 0, harmless = 0;
    auto check = [&](const std::string& damaged, const std::string& what, std::size_t byte) {
        const auto p = t.path() / "d.pkra";
        {
            std::ofstream(p, std::ios::binary | std::ios::trunc) << damaged;
        }
        Progress vp;
        auto v = verify_archive(p, {}, vp);
        const bool reported = !v || !v->ok() || !v->index_warning.empty();
        const auto out = t.path() / "out";
        std::error_code ec;
        stdfs::remove_all(out, ec);
        auto x = extract(p, out, true);
        if (x) {
            EXPECT_EQ(complete_files(t.path(), out), x->files) << what;
        }
        if (reported) {
            ++detected;
            return;
        }
        // Unreported damage must be harmless: everything restores exactly.
        ++harmless;
        EXPECT_FALSE(byte >= copy && byte < copy + record)
            << what << ": damage to the index copy not reported";
        ASSERT_TRUE(x) << what << ": verified but did not extract: " << x.error().message;
        EXPECT_TRUE(x->ok()) << what;
        EXPECT_EQ(x->files, 3u) << what;
    };
    for (std::size_t i = 0; i < good.size(); ++i) {
        std::string d = good;
        d[i] = static_cast<char>(d[i] ^ (1 << (i % 8)));
        check(d, std::format("bit {} of byte {} flipped", i % 8, i), i);
    }
    for (std::size_t n = 0; n < good.size(); n += 13)
        check(good.substr(0, n), std::format("cut to {} bytes", n), good.size());
    RecordProperty("archive_bytes", static_cast<int>(good.size()));
    RecordProperty("detected", static_cast<int>(detected));
    RecordProperty("harmless", static_cast<int>(harmless));
    // A flip inside the compressed index can leave the decoded index, which
    // its checksum covers, unchanged; nothing else may go unreported.
    EXPECT_LE(harmless, 8u);
}
