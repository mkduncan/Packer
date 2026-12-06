// Archive encryption (mandatory feature `encryption`, format 1.1, D-0067): a
// key derived from the password with Argon2id wraps a random data key; block
// payloads and the index are sealed with XChaCha20-Poly1305 in independently
// authenticated segments whose associated data names the archive, the block,
// the segment, and whether it is the last one (libsodium; no primitive of
// our own).
#pragma once

#include "core/bytes.hpp"
#include "core/error.hpp"

#include <array>
#include <cstdint>
#include <string_view>

namespace packer::archive {

// Memory from libsodium's guarded allocator: locked where the system allows,
// and zeroed when released.
class SecretBytes {
public:
    SecretBytes() = default;
    static Result<SecretBytes> allocate(std::size_t n);
    static Result<SecretBytes> copy(std::string_view s);
    ~SecretBytes();
    SecretBytes(SecretBytes&& o) noexcept;
    SecretBytes& operator=(SecretBytes&& o) noexcept;
    SecretBytes(const SecretBytes&) = delete;
    SecretBytes& operator=(const SecretBytes&) = delete;
    [[nodiscard]] std::uint8_t* data() noexcept { return p_; }
    [[nodiscard]] const std::uint8_t* data() const noexcept { return p_; }
    [[nodiscard]] std::size_t size() const noexcept { return n_; }
    [[nodiscard]] std::string_view view() const noexcept { return {reinterpret_cast<const char*>(p_), n_}; }

private:
    std::uint8_t* p_ = nullptr;
    std::size_t n_ = 0;
};

inline constexpr std::uint32_t kEncryptionMagic = 0x4E454B50; // "PKEN"
inline constexpr std::size_t kEncryptionRecordSize = 128;
inline constexpr std::size_t kTagSize = 16;      // Poly1305
inline constexpr std::uint32_t kSegmentLog = 20; // 1 MiB of plaintext per segment
// Argon2id cost of new archives (libsodium's "moderate": 3 passes, 256 MiB).
inline constexpr std::uint64_t kDefaultOpslimit = 3;
inline constexpr std::uint64_t kDefaultMemlimit = 256ull << 20;
inline constexpr std::uint64_t kMaxOpslimit = 16;
inline constexpr std::size_t kMaxPassword = 1024; // bytes of UTF-8 the interfaces accept

// Stored at offset 64, after the header, when mandatory feature `encryption`
// is set (format-v1.md section 4.3).
struct EncryptionRecord {
    std::uint8_t kdf = 1;    // 1 = Argon2id v1.3
    std::uint8_t cipher = 1; // 1 = XChaCha20-Poly1305 (IETF)
    std::uint32_t segment_log = kSegmentLog;
    std::uint64_t opslimit = 0;
    std::uint64_t memlimit = 0; // bytes
    std::array<std::uint8_t, 16> salt{};
    std::array<std::uint8_t, 32 + kTagSize> wrapped_key{};
};

Bytes encode_encryption_record(const EncryptionRecord& r, std::uint64_t seed);
Result<EncryptionRecord> decode_encryption_record(ByteSpan bytes, std::uint64_t seed);

// Keys of one archive: the block and index subkeys of its data key.
class ArchiveKeys {
public:
    // A new archive: a random data key and salt, wrapped under the password.
    static Result<ArchiveKeys> create(std::string_view password, std::uint64_t opslimit,
                                      std::uint64_t memlimit, const std::array<std::uint8_t, 16>& uuid,
                                      EncryptionRecord& record);
    // An existing archive. A wrong password and an altered key record are
    // indistinguishable and both fail with `ErrorCode::authentication_failed`.
    // A record asking for more Argon2id memory than `max_memlimit` is refused
    // before anything is derived.
    static Result<ArchiveKeys> open(std::string_view password, const EncryptionRecord& record,
                                    const std::array<std::uint8_t, 16>& uuid, std::uint64_t max_memlimit);

    // Block payloads, sealed segment by segment; kTagSize bytes are added per
    // started segment.
    [[nodiscard]] Bytes seal_block(std::uint64_t block_id, ByteSpan plain) const;
    Result<Bytes> open_block(std::uint64_t block_id, ByteSpan sealed) const;
    // Index record payloads (identical for both copies).
    [[nodiscard]] Bytes seal_index(ByteSpan plain) const;
    Result<Bytes> open_index(ByteSpan sealed) const;

    [[nodiscard]] static std::uint64_t sealed_size(std::uint64_t plain, std::uint32_t segment_log);
    // Authentication tag bytes in a sealed payload of `sealed` bytes.
    [[nodiscard]] static std::uint64_t tag_bytes(std::uint64_t sealed, std::uint32_t segment_log);

private:
    SecretBytes block_key_;
    SecretBytes index_key_;
    std::array<std::uint8_t, 16> uuid_{};
    std::uint32_t segment_log_ = kSegmentLog;
};

} // namespace packer::archive
