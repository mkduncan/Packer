#include "archive/crypto.hpp"

#include "core/hash.hpp"
#include "core/serialize.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <sodium.h>
#include <utility>

namespace packer::archive {
namespace {

constexpr std::size_t kKeyBytes = crypto_aead_xchacha20poly1305_ietf_KEYBYTES;
constexpr std::size_t kNonceBytes = crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
static_assert(kKeyBytes == 32 && crypto_aead_xchacha20poly1305_ietf_ABYTES == kTagSize);
static_assert(crypto_kdf_KEYBYTES == kKeyBytes);

constexpr char kBlockDomain[9] = "PKRAblk1";
constexpr char kIndexDomain[9] = "PKRAidx1";

Status ready() {
    static const int r = sodium_init();
    if (r < 0)
        return make_error(ErrorCode::internal, "libsodium could not be initialized");
    return {};
}

void put_le(std::uint8_t* p, std::uint64_t v) {
    for (int k = 0; k < 8; ++k)
        p[k] = static_cast<std::uint8_t>(v >> (8 * k));
}

// Associated data of one segment: what it belongs to and where it sits, so a
// segment moved to another archive, block, or position, or a sealed payload
// cut short at a segment boundary, fails authentication.
using SegmentAd = std::array<std::uint8_t, 8 + 16 + 8 + 8 + 1>;
SegmentAd segment_ad(const char (&domain)[9], const std::array<std::uint8_t, 16>& uuid, std::uint64_t id,
                     std::uint64_t segment, bool last) {
    SegmentAd a{};
    std::memcpy(a.data(), domain, 8);
    std::memcpy(a.data() + 8, uuid.data(), 16);
    put_le(a.data() + 24, id);
    put_le(a.data() + 32, segment);
    a[40] = last ? 1 : 0;
    return a;
}

// A segment's nonce. Every archive draws its own data key, and a block id is
// sealed once per archive, so (block, segment) never repeats under one key.
std::array<std::uint8_t, kNonceBytes> segment_nonce(std::uint64_t id, std::uint64_t segment) {
    std::array<std::uint8_t, kNonceBytes> n{};
    put_le(n.data(), id);
    put_le(n.data() + 8, segment);
    return n;
}

Bytes seal(const SecretBytes& key, const char (&domain)[9], const std::array<std::uint8_t, 16>& uuid,
           std::uint64_t id, ByteSpan plain, std::uint32_t log) {
    const std::size_t seg = std::size_t{1} << log;
    const std::size_t count = plain.empty() ? 1 : (plain.size() + seg - 1) / seg;
    Bytes out(plain.size() + count * kTagSize);
    std::size_t in = 0, at = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t n = std::min(seg, plain.size() - in);
        const SegmentAd ad = segment_ad(domain, uuid, id, i, i + 1 == count);
        const auto nonce = segment_nonce(id, i);
        unsigned long long written = 0;
        crypto_aead_xchacha20poly1305_ietf_encrypt(out.data() + at, &written, plain.data() + in, n, ad.data(),
                                                   ad.size(), nullptr, nonce.data(), key.data());
        in += n;
        at += static_cast<std::size_t>(written);
    }
    return out;
}

Result<Bytes> unseal(const SecretBytes& key, const char (&domain)[9],
                     const std::array<std::uint8_t, 16>& uuid, std::uint64_t id, ByteSpan sealed,
                     std::uint32_t log, std::string_view what) {
    const std::size_t full = (std::size_t{1} << log) + kTagSize;
    const std::size_t rest = sealed.size() % full;
    if (sealed.size() < kTagSize || (rest != 0 && rest < kTagSize))
        return make_error(
            ErrorCode::corrupt,
            std::format("{}: sealed size {} is not a whole number of segments", what, sealed.size()));
    const std::size_t count = sealed.size() / full + (rest != 0 ? 1 : 0);
    Bytes out(sealed.size() - count * kTagSize);
    std::size_t in = 0, at = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t n = std::min(full, sealed.size() - in);
        const SegmentAd ad = segment_ad(domain, uuid, id, i, i + 1 == count);
        const auto nonce = segment_nonce(id, i);
        unsigned long long written = 0;
        if (crypto_aead_xchacha20poly1305_ietf_decrypt(out.data() + at, &written, nullptr, sealed.data() + in,
                                                       n, ad.data(), ad.size(), nonce.data(),
                                                       key.data()) != 0)
            return make_error(ErrorCode::corrupt,
                              std::format("{}: segment {} of {} fails authentication (damaged or altered)",
                                          what, i, count));
        in += n;
        at += static_cast<std::size_t>(written);
    }
    return out;
}

// Associated data of the wrapped data key: the record's parameters, so that
// changing any of them fails.
Bytes key_ad(const EncryptionRecord& r, const std::array<std::uint8_t, 16>& uuid) {
    Writer w;
    w.fixed(std::array<std::uint8_t, 8>{'P', 'K', 'R', 'A', 'k', 'e', 'y', '1'});
    w.fixed(uuid);
    w.u8(r.kdf);
    w.u8(r.cipher);
    w.u8(static_cast<std::uint8_t>(r.segment_log));
    w.u64(r.opslimit);
    w.u64(r.memlimit);
    w.fixed(r.salt);
    return w.take();
}

Result<SecretBytes> password_key(std::string_view password, const EncryptionRecord& r) {
    PACKER_TRY_ASSIGN(SecretBytes k, SecretBytes::allocate(kKeyBytes));
    if (crypto_pwhash(k.data(), k.size(), password.data(), password.size(), r.salt.data(), r.opslimit,
                      static_cast<std::size_t>(r.memlimit), crypto_pwhash_ALG_ARGON2ID13) != 0)
        return make_error(
            ErrorCode::out_of_memory,
            std::format("Argon2id could not allocate {} bytes for the key derivation", r.memlimit));
    return k;
}

Result<SecretBytes> subkey(const SecretBytes& data_key, std::uint64_t id) {
    PACKER_TRY_ASSIGN(SecretBytes k, SecretBytes::allocate(kKeyBytes));
    crypto_kdf_derive_from_key(k.data(), k.size(), id, "PKRAkeys", data_key.data());
    return k;
}

} // namespace

Result<SecretBytes> SecretBytes::allocate(std::size_t n) {
    PACKER_TRY_STATUS(ready());
    SecretBytes s;
    s.p_ = static_cast<std::uint8_t*>(sodium_malloc(n));
    if (!s.p_)
        return make_error(ErrorCode::out_of_memory, "cannot allocate protected memory for key material");
    s.n_ = n;
    return s;
}

Result<SecretBytes> SecretBytes::copy(std::string_view s) {
    PACKER_TRY_ASSIGN(SecretBytes b, allocate(s.size()));
    std::memcpy(b.p_, s.data(), s.size());
    return b;
}

SecretBytes::~SecretBytes() {
    if (p_)
        sodium_free(p_); // zeroes before releasing
}

SecretBytes::SecretBytes(SecretBytes&& o) noexcept
    : p_(std::exchange(o.p_, nullptr)), n_(std::exchange(o.n_, 0)) {}

SecretBytes& SecretBytes::operator=(SecretBytes&& o) noexcept {
    if (this != &o) {
        if (p_)
            sodium_free(p_);
        p_ = std::exchange(o.p_, nullptr);
        n_ = std::exchange(o.n_, 0);
    }
    return *this;
}

Bytes encode_encryption_record(const EncryptionRecord& r, std::uint64_t seed) {
    Writer w;
    w.u32(kEncryptionMagic);
    w.u32(static_cast<std::uint32_t>(kEncryptionRecordSize));
    w.u8(r.kdf);
    w.u8(r.cipher);
    w.u8(0); // flags
    w.u8(static_cast<std::uint8_t>(r.segment_log));
    w.u32(0);
    w.u64(r.opslimit);
    w.u64(r.memlimit);
    w.fixed(r.salt);
    w.fixed(r.wrapped_key);
    w.fixed(std::array<std::uint8_t, 24>{});
    Bytes b = w.take();
    Writer c;
    c.u64(xxh3_64(b, seed));
    const Bytes cs = c.take();
    b.insert(b.end(), cs.begin(), cs.end());
    return b;
}

Result<EncryptionRecord> decode_encryption_record(ByteSpan bytes, std::uint64_t seed) {
    if (bytes.size() != kEncryptionRecordSize)
        return make_error(ErrorCode::corrupt, "encryption record: truncated");
    Reader r(bytes, "encryption record");
    PACKER_TRY_ASSIGN(const std::uint32_t magic, r.u32());
    PACKER_TRY_ASSIGN(const std::uint32_t size, r.u32());
    if (magic != kEncryptionMagic || size != kEncryptionRecordSize)
        return r.fail("bad magic or size");
    EncryptionRecord e;
    PACKER_TRY_ASSIGN(e.kdf, r.u8());
    PACKER_TRY_ASSIGN(e.cipher, r.u8());
    PACKER_TRY_ASSIGN(const std::uint8_t flags, r.u8());
    PACKER_TRY_ASSIGN(const std::uint8_t log, r.u8());
    PACKER_TRY_ASSIGN(const std::uint32_t reserved, r.u32());
    PACKER_TRY_ASSIGN(e.opslimit, r.u64());
    PACKER_TRY_ASSIGN(e.memlimit, r.u64());
    PACKER_TRY_ASSIGN(e.salt, r.fixed<16>());
    PACKER_TRY_ASSIGN(e.wrapped_key, r.fixed<32 + kTagSize>());
    PACKER_TRY_ASSIGN(const auto zero, r.fixed<24>());
    PACKER_TRY_ASSIGN(const std::uint64_t checksum, r.u64());
    PACKER_TRY_STATUS(r.expect_end());
    if (checksum != xxh3_64(bytes.first(kEncryptionRecordSize - 8), seed))
        return r.fail("checksum mismatch");
    if (e.kdf != 1 || e.cipher != 1)
        return make_error(
            ErrorCode::unsupported,
            std::format("encryption record: key derivation {} or cipher {} is unknown to this build", e.kdf,
                        e.cipher));
    if (flags != 0 || reserved != 0 || zero != std::array<std::uint8_t, 24>{} || log < 12 || log > 24)
        return r.fail("invalid flags, reserved bytes, or segment size");
    e.segment_log = log;
    return e;
}

Result<ArchiveKeys> ArchiveKeys::create(std::string_view password, std::uint64_t opslimit,
                                        std::uint64_t memlimit, const std::array<std::uint8_t, 16>& uuid,
                                        EncryptionRecord& record) {
    PACKER_TRY_STATUS(ready());
    if (opslimit < crypto_pwhash_argon2id_OPSLIMIT_MIN || opslimit > kMaxOpslimit ||
        memlimit < crypto_pwhash_argon2id_MEMLIMIT_MIN || memlimit > crypto_pwhash_argon2id_MEMLIMIT_MAX)
        return make_error(ErrorCode::invalid_argument, "encryption: Argon2id parameters out of range");
    record = {};
    record.opslimit = opslimit;
    record.memlimit = memlimit;
    randombytes_buf(record.salt.data(), record.salt.size());
    PACKER_TRY_ASSIGN(SecretBytes data_key, SecretBytes::allocate(kKeyBytes));
    crypto_aead_xchacha20poly1305_ietf_keygen(data_key.data());
    PACKER_TRY_ASSIGN(const SecretBytes kek, password_key(password, record));
    const Bytes ad = key_ad(record, uuid);
    const std::array<std::uint8_t, kNonceBytes> nonce{}; // the key-encryption key is used once (fresh salt)
    unsigned long long written = 0;
    crypto_aead_xchacha20poly1305_ietf_encrypt(record.wrapped_key.data(), &written, data_key.data(),
                                               data_key.size(), ad.data(), ad.size(), nullptr, nonce.data(),
                                               kek.data());
    ArchiveKeys k;
    PACKER_TRY_ASSIGN(k.block_key_, subkey(data_key, 1));
    PACKER_TRY_ASSIGN(k.index_key_, subkey(data_key, 2));
    k.uuid_ = uuid;
    k.segment_log_ = record.segment_log;
    return k;
}

Result<ArchiveKeys> ArchiveKeys::open(std::string_view password, const EncryptionRecord& record,
                                      const std::array<std::uint8_t, 16>& uuid, std::uint64_t max_memlimit) {
    PACKER_TRY_STATUS(ready());
    if (record.opslimit < crypto_pwhash_argon2id_OPSLIMIT_MIN || record.opslimit > kMaxOpslimit ||
        record.memlimit < crypto_pwhash_argon2id_MEMLIMIT_MIN)
        return make_error(ErrorCode::corrupt, "encryption record: Argon2id parameters out of range");
    if (record.memlimit > max_memlimit)
        return make_error(
            ErrorCode::limit_exceeded,
            std::format("the archive's key derivation needs {} bytes of memory, more than the limit of {}",
                        record.memlimit, max_memlimit));
    PACKER_TRY_ASSIGN(const SecretBytes kek, password_key(password, record));
    PACKER_TRY_ASSIGN(SecretBytes data_key, SecretBytes::allocate(kKeyBytes));
    const Bytes ad = key_ad(record, uuid);
    const std::array<std::uint8_t, kNonceBytes> nonce{};
    unsigned long long written = 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(data_key.data(), &written, nullptr,
                                                   record.wrapped_key.data(), record.wrapped_key.size(),
                                                   ad.data(), ad.size(), nonce.data(), kek.data()) != 0)
        return make_error(ErrorCode::authentication_failed,
                          "the password is wrong, or the archive's key record was altered");
    ArchiveKeys k;
    PACKER_TRY_ASSIGN(k.block_key_, subkey(data_key, 1));
    PACKER_TRY_ASSIGN(k.index_key_, subkey(data_key, 2));
    k.uuid_ = uuid;
    k.segment_log_ = record.segment_log;
    return k;
}

Bytes ArchiveKeys::seal_block(std::uint64_t block_id, ByteSpan plain) const {
    return seal(block_key_, kBlockDomain, uuid_, block_id, plain, segment_log_);
}

Result<Bytes> ArchiveKeys::open_block(std::uint64_t block_id, ByteSpan sealed) const {
    return unseal(block_key_, kBlockDomain, uuid_, block_id, sealed, segment_log_,
                  "block " + std::to_string(block_id));
}

Bytes ArchiveKeys::seal_index(ByteSpan plain) const {
    return seal(index_key_, kIndexDomain, uuid_, 0, plain, segment_log_);
}

Result<Bytes> ArchiveKeys::open_index(ByteSpan sealed) const {
    return unseal(index_key_, kIndexDomain, uuid_, 0, sealed, segment_log_, "index");
}

std::uint64_t ArchiveKeys::sealed_size(std::uint64_t plain, std::uint32_t segment_log) {
    const std::uint64_t seg = std::uint64_t{1} << segment_log;
    return plain + (plain == 0 ? 1 : (plain + seg - 1) / seg) * kTagSize;
}

std::uint64_t ArchiveKeys::tag_bytes(std::uint64_t sealed, std::uint32_t segment_log) {
    const std::uint64_t full = (std::uint64_t{1} << segment_log) + kTagSize;
    return (sealed / full + (sealed % full != 0 ? 1 : 0)) * kTagSize;
}

} // namespace packer::archive
