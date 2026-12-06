// Encrypted archives (D-0067): created, verified, and extracted with the
// password; refused without it or with a wrong one; nothing of the content
// readable in the file.
#include "archive/codec.hpp"
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/verify.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>

using namespace packer;
using namespace packer::engine;
namespace stdfs = std::filesystem;

namespace {

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-enc-" + std::to_string(rd()) + std::to_string(rd()));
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

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file(const stdfs::path& p, ByteSpan b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes noise(std::size_t n, unsigned seed) {
    std::mt19937 g(seed);
    Bytes b(n);
    for (auto& c : b)
        c = static_cast<std::uint8_t>(g());
    return b;
}

bool contains(const Bytes& hay, ByteSpan needle) {
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end()) != hay.end();
}

// Argon2id at its minimum cost keeps the tests fast.
archive::EncryptOptions cheap(std::string_view password) {
    return {password, 1, 8192};
}

archive::PasswordSource give(std::string_view password) {
    return [password] { return archive::SecretBytes::copy(password); };
}

Result<CreateReport> make(const TempDir& t, const char* out, std::optional<archive::EncryptOptions> enc) {
    CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / out;
    o.profile = *config::find_builtin("Balanced");
    o.encryption = enc;
    Progress p;
    return create_archive(o, p);
}

void fill(const TempDir& t, const Bytes& secret) {
    write_file(t / "in/secret.bin", secret);
    const std::string text(200000, 'a');
    write_file(t / "in/sub/text.txt",
               ByteSpan(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

} // namespace

TEST(EncryptedArchive, RoundTripsWithThePasswordAndHidesTheContent) {
    TempDir t;
    const Bytes secret = noise(300000, 1);
    fill(t, secret);
    auto plain = make(t, "plain.pkra", std::nullopt);
    ASSERT_TRUE(plain) << plain.error().message;
    auto enc = make(t, "enc.pkra", cheap("open sesame"));
    ASSERT_TRUE(enc) << enc.error().message;
    EXPECT_TRUE(enc->post_write_verified);

    // Incompressible content is stored as it is, so it shows in the plain
    // archive and must not in the encrypted one.
    const ByteSpan probe = ByteSpan(secret).subspan(100000, 64);
    EXPECT_TRUE(contains(read_file(t / "plain.pkra"), probe));
    const Bytes file = read_file(t / "enc.pkra");
    EXPECT_FALSE(contains(file, probe));

    auto r = archive::ArchiveReader::open(t / "enc.pkra", {}, give("open sesame"));
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->encrypted());
    // The overhead the report gives is the record plus 16 bytes per sealed
    // segment, the same whether counted by the writer or the reader.
    std::uint64_t tags = 0;
    for (const auto& d : r->index().blocks)
        tags += 16 * ((d.stored_size + (1u << 20) + 15) / ((1u << 20) + 16));
    tags +=
        2 * 16 *
        ((r->trailer().index_record_size - archive::kIndexHeaderSize + (1u << 20) + 15) / ((1u << 20) + 16));
    EXPECT_EQ(r->encryption_overhead(), archive::kEncryptionRecordSize + tags);
    EXPECT_EQ(enc->encryption_overhead_bytes, r->encryption_overhead());
    EXPECT_EQ(plain->encryption_overhead_bytes, 0u);
    EXPECT_TRUE(r->header().mandatory_features & archive::mandatory::encryption);
    EXPECT_EQ(r->header().min_reader_minor, 1);
    ASSERT_FALSE(r->index().blocks.empty());
    EXPECT_EQ(r->index().blocks[0].offset, archive::kHeaderSize + archive::kEncryptionRecordSize);
    // Block headers leave the decoded size to the sealed index.
    for (std::uint64_t i = 0; i < r->index().blocks.size(); ++i) {
        const auto& d = r->index().blocks[static_cast<std::size_t>(i)];
        auto bh = archive::decode_block_header(
            ByteSpan(file).subspan(static_cast<std::size_t>(d.offset), archive::kBlockHeaderSize),
            archive::uuid_seed(r->header().uuid));
        ASSERT_TRUE(bh);
        EXPECT_EQ(bh->raw_size, 0u);
        EXPECT_GT(d.raw_size, 0u);
    }

    Progress p;
    VerifyOptions vo;
    vo.password = give("open sesame");
    auto v = verify_archive(t / "enc.pkra", vo, p);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->ok());

    ExtractOptions xo;
    xo.archive = t / "enc.pkra";
    xo.destination = t / "out";
    xo.password = give("open sesame");
    auto x = extract_archive(xo, p);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(read_file(t / "out/in/secret.bin"), secret);
    EXPECT_EQ(read_file(t / "out/in/sub/text.txt").size(), 200000u);
}

TEST(EncryptedArchive, IsRefusedWithoutThePasswordOrWithAWrongOne) {
    TempDir t;
    fill(t, noise(1000, 2));
    ASSERT_TRUE(make(t, "enc.pkra", cheap("right")));
    auto none = archive::ArchiveReader::open(t / "enc.pkra");
    ASSERT_FALSE(none);
    EXPECT_EQ(none.error().code, ErrorCode::authentication_failed);
    auto wrong = archive::ArchiveReader::open(t / "enc.pkra", {}, give("wrong"));
    ASSERT_FALSE(wrong);
    EXPECT_EQ(wrong.error().code, ErrorCode::authentication_failed);

    Progress p;
    ExtractOptions xo;
    xo.archive = t / "enc.pkra";
    xo.destination = t / "out";
    xo.password = give("wrong");
    auto x = extract_archive(xo, p);
    ASSERT_FALSE(x);
    EXPECT_EQ(x.error().code, ErrorCode::authentication_failed);
    EXPECT_FALSE(stdfs::exists(t / "out/in"));

    // The key derivation's memory is checked against the limit before it runs.
    archive::ReadLimits small;
    small.max_kdf_memory = 4096;
    auto greedy = archive::ArchiveReader::open(t / "enc.pkra", small, give("right"));
    ASSERT_FALSE(greedy);
    EXPECT_EQ(greedy.error().code, ErrorCode::limit_exceeded);
}

TEST(EncryptedArchive, AKeyRecordOpensOnlyItsOwnArchive) {
    TempDir t;
    fill(t, noise(1000, 3));
    ASSERT_TRUE(make(t, "a.pkra", cheap("same")));
    ASSERT_TRUE(make(t, "b.pkra", cheap("same")));
    Bytes a = read_file(t / "a.pkra");
    const Bytes b = read_file(t / "b.pkra");
    // Moving b's key record into a: the record's checksum is seeded with b's
    // identifier, so fix it up the way a forger would; the wrapped key is
    // still bound to b.
    std::copy_n(b.begin() + archive::kHeaderSize, archive::kEncryptionRecordSize,
                a.begin() + archive::kHeaderSize);
    auto rec = archive::decode_encryption_record(
        ByteSpan(b).subspan(archive::kHeaderSize, archive::kEncryptionRecordSize),
        archive::uuid_seed(*reinterpret_cast<const std::array<std::uint8_t, 16>*>(b.data() + 36)));
    ASSERT_TRUE(rec) << rec.error().message;
    std::array<std::uint8_t, 16> uuid_a;
    std::copy_n(a.begin() + 36, 16, uuid_a.begin());
    const Bytes forged = archive::encode_encryption_record(*rec, archive::uuid_seed(uuid_a));
    std::copy(forged.begin(), forged.end(), a.begin() + archive::kHeaderSize);
    write_file(t / "a.pkra", a);
    auto r = archive::ArchiveReader::open(t / "a.pkra", {}, give("same"));
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::authentication_failed);
}

TEST(EncryptedArchive, ADamagedIndexFallsBackToItsCopy) {
    TempDir t;
    fill(t, noise(1000, 4));
    ASSERT_TRUE(make(t, "enc.pkra", cheap("pw")));
    archive::Trailer tr;
    {
        auto r = archive::ArchiveReader::open(t / "enc.pkra", {}, give("pw"));
        ASSERT_TRUE(r);
        tr = r->trailer();
    }
    ASSERT_NE(tr.secondary_index_offset, 0u);
    Bytes f = read_file(t / "enc.pkra");
    f[static_cast<std::size_t>(tr.primary_index_offset + archive::kIndexHeaderSize + 5)] ^= 0x40;
    write_file(t / "enc.pkra", f);
    auto r = archive::ArchiveReader::open(t / "enc.pkra", {}, give("pw"));
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_FALSE(r->index_warning().empty());
}

TEST(EncryptedArchive, CannotBeDeterministic) {
    TempDir t;
    fill(t, noise(100, 5));
    CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "enc.pkra";
    o.profile = *config::find_builtin("Balanced");
    o.deterministic = true;
    o.encryption = cheap("pw");
    Progress p;
    auto c = create_archive(o, p);
    ASSERT_FALSE(c);
    EXPECT_EQ(c.error().code, ErrorCode::invalid_argument);
    EXPECT_FALSE(stdfs::exists(t / "enc.pkra"));
}
