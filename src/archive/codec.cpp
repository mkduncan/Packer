#include "archive/codec.hpp"

#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "core/unicode.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <zstd.h>

namespace packer::archive {
namespace {

enum Section : std::uint64_t { s_methods = 1, s_blocks = 2, s_chunks = 3, s_streams = 4, s_entries = 5 };
constexpr std::uint64_t kOptionalBit = 1;
constexpr std::uint64_t tag_of(std::uint64_t number, bool optional) {
    return (number << 1) | (optional ? 1 : 0);
}

enum MetaTag : std::uint64_t {
    m_mtime = 1,
    m_btime = 2,
    m_atime = 3,
    m_win_attributes = 4,
    m_posix_mode = 5,
    m_uid = 6,
    m_gid = 7,
    m_owner = 8,
    m_group = 9,
    m_security_descriptor = 10,
    m_xattr = 11,
    m_alt_stream = 12, // mandatory: content subject to the bit-exact contract
    m_sparse = 13,
    m_content_origin = 14,
};

void put_digest(Writer& w, const Digest256& d) {
    w.fixed(d);
}

// Every element of a counted list occupies at least `min_bytes` bytes, which
// bounds the count by the remaining input before anything is allocated.
// Compact index (D-0063): a reference stored as its signed distance from
// the expected value, zigzag-coded. Unsigned arithmetic; a decoded value
// that wraps is caught by the bounds checks that follow.
std::uint64_t zigzag(std::uint64_t value, std::uint64_t expected) {
    const std::uint64_t d = value - expected;
    return (d << 1) ^ (0 - (d >> 63));
}
std::uint64_t unzigzag(std::uint64_t code, std::uint64_t expected) {
    return expected + ((code >> 1) ^ (0 - (code & 1)));
}

Result<std::uint64_t> read_count(Reader& r, std::uint64_t format_max, std::size_t min_bytes,
                                 std::string_view what) {
    PACKER_TRY_ASSIGN(const std::uint64_t n, r.varint_max(format_max, what));
    if (min_bytes > 0 && n > r.remaining() / min_bytes)
        return r.fail(std::string(what) + " larger than input");
    return n;
}

void encode_metadata(Writer& w, const Metadata& m) {
    Writer recs;
    std::uint64_t n = 0;
    auto rec = [&](std::uint64_t tag, bool optional, const Bytes& value) {
        recs.varint(tag_of(tag, optional));
        recs.bytes(value);
        ++n;
    };
    auto i64 = [](std::int64_t v) {
        Writer x;
        x.svarint(v);
        return x.take();
    };
    auto u = [](std::uint64_t v) {
        Writer x;
        x.varint(v);
        return x.take();
    };
    auto s = [](std::string_view v) { return Bytes(v.begin(), v.end()); };
    if (m.mtime_ns)
        rec(m_mtime, true, i64(*m.mtime_ns));
    if (m.btime_ns)
        rec(m_btime, true, i64(*m.btime_ns));
    if (m.atime_ns)
        rec(m_atime, true, i64(*m.atime_ns));
    if (m.win_attributes)
        rec(m_win_attributes, true, u(*m.win_attributes));
    if (m.posix_mode)
        rec(m_posix_mode, true, u(*m.posix_mode));
    if (m.uid)
        rec(m_uid, true, u(*m.uid));
    if (m.gid)
        rec(m_gid, true, u(*m.gid));
    if (m.owner)
        rec(m_owner, true, s(*m.owner));
    if (m.group)
        rec(m_group, true, s(*m.group));
    if (m.security_descriptor)
        rec(m_security_descriptor, true, *m.security_descriptor);
    for (const auto& [name, value] : m.xattrs) {
        Writer x;
        x.str(name);
        x.bytes(value);
        rec(m_xattr, true, x.take());
    }
    for (const auto& a : m.alt_streams) {
        Writer x;
        x.str(a.name);
        x.varint(a.size);
        x.varint(a.stream);
        x.fixed(a.digest);
        rec(m_alt_stream, false, x.take());
    }
    if (!m.sparse_data_ranges.empty()) {
        Writer x;
        x.varint(m.sparse_data_ranges.size());
        for (const auto& [off, len] : m.sparse_data_ranges) {
            x.varint(off);
            x.varint(len);
        }
        rec(m_sparse, true, x.take());
    }
    if (m.content_origin) {
        Writer x;
        x.varint(m.content_origin->kind);
        x.varint(m.content_origin->size);
        x.fixed(m.content_origin->digest);
        rec(m_content_origin, true, x.take());
    }
    for (const auto& [tag, value] : m.unknown_optional) {
        recs.varint(tag);
        recs.bytes(value);
        ++n;
    }
    w.varint(n);
    w.raw(recs.data());
}

Status decode_metadata(Reader& r, Metadata& m) {
    PACKER_TRY_ASSIGN(const std::uint64_t n, read_count(r, limits::max_meta_records, 2, "metadata records"));
    for (std::uint64_t k = 0; k < n; ++k) {
        PACKER_TRY_ASSIGN(const std::uint64_t tag, r.varint());
        PACKER_TRY_ASSIGN(const ByteSpan value, r.bytes(limits::max_meta_value));
        Reader v(value, "metadata record");
        const std::uint64_t number = tag >> 1;
        const bool optional = (tag & kOptionalBit) != 0;
        auto get_i64 = [&](std::optional<std::int64_t>& out) -> Status {
            PACKER_TRY_ASSIGN(out, v.svarint());
            return v.expect_end();
        };
        auto get_u32 = [&](std::optional<std::uint32_t>& out) -> Status {
            PACKER_TRY_ASSIGN(const std::uint64_t x, v.varint_max(0xFFFFFFFFu, "value"));
            out = static_cast<std::uint32_t>(x);
            return v.expect_end();
        };
        switch (number) {
        case m_mtime:
            PACKER_TRY_STATUS(get_i64(m.mtime_ns));
            break;
        case m_btime:
            PACKER_TRY_STATUS(get_i64(m.btime_ns));
            break;
        case m_atime:
            PACKER_TRY_STATUS(get_i64(m.atime_ns));
            break;
        case m_win_attributes:
            PACKER_TRY_STATUS(get_u32(m.win_attributes));
            break;
        case m_posix_mode:
            PACKER_TRY_STATUS(get_u32(m.posix_mode));
            break;
        case m_uid:
            PACKER_TRY_STATUS(get_u32(m.uid));
            break;
        case m_gid:
            PACKER_TRY_STATUS(get_u32(m.gid));
            break;
        case m_owner:
            m.owner = std::string(as_string_view(value));
            break;
        case m_group:
            m.group = std::string(as_string_view(value));
            break;
        case m_security_descriptor:
            m.security_descriptor = Bytes(value.begin(), value.end());
            break;
        case m_xattr: {
            PACKER_TRY_ASSIGN(std::string name, v.str(limits::max_name));
            PACKER_TRY_ASSIGN(const ByteSpan val, v.bytes(limits::max_meta_value));
            PACKER_TRY_STATUS(v.expect_end());
            m.xattrs.emplace_back(std::move(name), Bytes(val.begin(), val.end()));
            break;
        }
        case m_alt_stream: {
            AltStream a;
            PACKER_TRY_ASSIGN(a.name, v.str(limits::max_name));
            PACKER_TRY_ASSIGN(a.size, v.varint());
            PACKER_TRY_ASSIGN(a.stream, v.varint());
            PACKER_TRY_ASSIGN(a.digest, v.fixed<32>());
            PACKER_TRY_STATUS(v.expect_end());
            m.alt_streams.push_back(std::move(a));
            break;
        }
        case m_sparse: {
            PACKER_TRY_ASSIGN(const std::uint64_t c,
                              read_count(v, limits::max_sparse_ranges, 2, "sparse ranges"));
            for (std::uint64_t i = 0; i < c; ++i) {
                PACKER_TRY_ASSIGN(const std::uint64_t off, v.varint());
                PACKER_TRY_ASSIGN(const std::uint64_t len, v.varint());
                m.sparse_data_ranges.emplace_back(off, len);
            }
            PACKER_TRY_STATUS(v.expect_end());
            break;
        }
        case m_content_origin: {
            ContentOrigin o;
            PACKER_TRY_ASSIGN(o.kind, v.varint());
            PACKER_TRY_ASSIGN(o.size, v.varint());
            PACKER_TRY_ASSIGN(o.digest, v.fixed<32>());
            PACKER_TRY_STATUS(v.expect_end());
            m.content_origin = o;
            break;
        }
        default:
            if (!optional)
                return make_error(ErrorCode::unsupported,
                                  "index: unknown mandatory metadata record " + std::to_string(number));
            m.unknown_optional.emplace_back(tag, Bytes(value.begin(), value.end()));
            break;
        }
    }
    return {};
}

std::unexpected<Error> invalid(const std::string& what) {
    return make_error(ErrorCode::corrupt, "index: " + what);
}

std::unexpected<Error> over_limit(const std::string& what) {
    return make_error(ErrorCode::limit_exceeded, "index: " + what);
}

std::uint64_t varint_len(std::uint64_t v) noexcept {
    std::uint64_t n = 1;
    while (v >= 0x80) {
        v >>= 7;
        ++n;
    }
    return n;
}

Status validate_metadata_limits(const Metadata& m, std::size_t entry_index) {
    std::uint64_t count = 0;
    if (m.mtime_ns)
        ++count;
    if (m.btime_ns)
        ++count;
    if (m.atime_ns)
        ++count;
    if (m.win_attributes)
        ++count;
    if (m.posix_mode)
        ++count;
    if (m.uid)
        ++count;
    if (m.gid)
        ++count;
    if (m.owner) {
        if (m.owner->size() > limits::max_meta_value)
            return over_limit("entry " + std::to_string(entry_index) + " owner exceeds metadata value limit");
        ++count;
    }
    if (m.group) {
        if (m.group->size() > limits::max_meta_value)
            return over_limit("entry " + std::to_string(entry_index) + " group exceeds metadata value limit");
        ++count;
    }
    if (m.security_descriptor) {
        if (m.security_descriptor->size() > limits::max_meta_value)
            return over_limit("entry " + std::to_string(entry_index) +
                              " security descriptor exceeds metadata value limit");
        ++count;
    }
    if (m.xattrs.size() > limits::max_meta_records - count)
        return over_limit("entry " + std::to_string(entry_index) + " exceeds metadata record limit");
    count += m.xattrs.size();
    for (const auto& [name, val] : m.xattrs) {
        if (name.size() > limits::max_name)
            return over_limit("entry " + std::to_string(entry_index) + " xattr name exceeds limit");
        if (val.size() > limits::max_meta_value)
            return over_limit("entry " + std::to_string(entry_index) + " xattr value exceeds limit");
        const std::uint64_t enc = varint_len(name.size()) + name.size() + varint_len(val.size()) + val.size();
        if (enc > limits::max_meta_value)
            return over_limit("entry " + std::to_string(entry_index) + " xattr record exceeds value limit");
    }
    if (m.alt_streams.size() > limits::max_meta_records - count)
        return over_limit("entry " + std::to_string(entry_index) + " exceeds metadata record limit");
    count += m.alt_streams.size();
    for (const auto& a : m.alt_streams) {
        if (a.name.size() > limits::max_name)
            return over_limit("entry " + std::to_string(entry_index) +
                              " alternate stream name exceeds limit");
        const std::uint64_t enc =
            varint_len(a.name.size()) + a.name.size() + varint_len(a.size) + varint_len(a.stream) + 32;
        if (enc > limits::max_meta_value)
            return over_limit("entry " + std::to_string(entry_index) +
                              " alternate stream record exceeds value limit");
    }
    if (!m.sparse_data_ranges.empty()) {
        if (count >= limits::max_meta_records)
            return over_limit("entry " + std::to_string(entry_index) + " exceeds metadata record limit");
        ++count;
        if (m.sparse_data_ranges.size() > limits::max_sparse_ranges)
            return over_limit("entry " + std::to_string(entry_index) + " sparse range count exceeds limit");
        std::uint64_t enc = varint_len(m.sparse_data_ranges.size());
        for (const auto& [off, len] : m.sparse_data_ranges) {
            enc += varint_len(off) + varint_len(len);
            if (enc > limits::max_meta_value)
                return over_limit("entry " + std::to_string(entry_index) +
                                  " sparse map exceeds metadata value limit");
        }
    }
    if (m.content_origin) {
        if (count >= limits::max_meta_records)
            return over_limit("entry " + std::to_string(entry_index) + " exceeds metadata record limit");
        ++count;
    }
    if (m.unknown_optional.size() > limits::max_meta_records - count)
        return over_limit("entry " + std::to_string(entry_index) + " exceeds metadata record limit");
    for (const auto& [tag, val] : m.unknown_optional) {
        (void)tag;
        if (val.size() > limits::max_meta_value)
            return over_limit("entry " + std::to_string(entry_index) +
                              " optional metadata record exceeds value limit");
    }
    return {};
}

} // namespace

std::uint64_t uuid_seed(const std::array<std::uint8_t, 16>& uuid) noexcept {
    return load_le64(uuid.data()) ^ load_le64(uuid.data() + 8);
}

// ------------------------------------------------------------------ header

Bytes encode_header(const Header& h) {
    Writer w;
    w.fixed(kHeaderMagic);
    w.u16(h.format_major);
    w.u16(h.format_minor);
    w.u32(static_cast<std::uint32_t>(kHeaderSize));
    w.u64(h.mandatory_features);
    w.u64(h.optional_features);
    w.u16(h.min_reader_major);
    w.u16(h.min_reader_minor);
    w.fixed(h.uuid);
    w.u32(0);
    w.u64(xxh3_64(w.data()));
    return w.take();
}

Result<Header> decode_header(ByteSpan bytes) {
    if (bytes.size() < kHeaderSize)
        return make_error(ErrorCode::corrupt, "header: file too small");
    if (!std::equal(kHeaderMagic.begin(), kHeaderMagic.end(), bytes.begin()))
        return make_error(ErrorCode::corrupt, "header: not a Packer archive (bad signature)");
    if (xxh3_64(bytes.first(56)) != load_le64(bytes.data() + 56))
        return make_error(ErrorCode::corrupt, "header: checksum mismatch");
    Reader r(bytes.first(kHeaderSize), "header");
    if (const auto magic = r.raw(8); !magic)
        return std::unexpected(magic.error());
    Header h;
    PACKER_TRY_ASSIGN(h.format_major, r.u16());
    PACKER_TRY_ASSIGN(h.format_minor, r.u16());
    PACKER_TRY_ASSIGN(const std::uint32_t size, r.u32());
    PACKER_TRY_ASSIGN(h.mandatory_features, r.u64());
    PACKER_TRY_ASSIGN(h.optional_features, r.u64());
    PACKER_TRY_ASSIGN(h.min_reader_major, r.u16());
    PACKER_TRY_ASSIGN(h.min_reader_minor, r.u16());
    PACKER_TRY_ASSIGN(h.uuid, r.fixed<16>());
    PACKER_TRY_ASSIGN(const std::uint32_t reserved, r.u32());
    if (size != kHeaderSize)
        return make_error(ErrorCode::corrupt, "header: unexpected header size");
    if (reserved != 0)
        return make_error(ErrorCode::corrupt, "header: non-zero reserved field");
    if (h.format_major == 0)
        return make_error(ErrorCode::corrupt, "header: invalid format major version 0");
    if (h.format_major > kFormatMajor)
        return make_error(ErrorCode::unsupported, "archive uses format major version " +
                                                      std::to_string(h.format_major) + "; this build reads " +
                                                      std::to_string(kFormatMajor));
    if (h.min_reader_major > kFormatMajor ||
        (h.min_reader_major == kFormatMajor && h.min_reader_minor > kFormatMinor))
        return make_error(ErrorCode::unsupported,
                          "archive requires reader format " + std::to_string(h.min_reader_major) + "." +
                              std::to_string(h.min_reader_minor) + "; this build reads " +
                              std::to_string(kFormatMajor) + "." + std::to_string(kFormatMinor));
    if ((h.mandatory_features & ~mandatory::known) != 0)
        return make_error(ErrorCode::unsupported,
                          std::format("archive uses mandatory features unknown to this build ({:#x})",
                                      h.mandatory_features & ~mandatory::known));
    return h;
}

// ----------------------------------------------------------------- trailer

Bytes encode_trailer(const Trailer& t) {
    Writer w;
    w.fixed(kTrailerMagic);
    w.u64(t.primary_index_offset);
    w.u64(t.secondary_index_offset);
    w.u64(t.index_record_size);
    w.u64(t.archive_size);
    w.fixed(t.uuid);
    w.u64(xxh3_64(w.data()));
    return w.take();
}

Result<Trailer> decode_trailer(ByteSpan bytes) {
    if (bytes.size() != kTrailerSize)
        return make_error(ErrorCode::corrupt, "trailer: wrong size");
    if (!std::equal(kTrailerMagic.begin(), kTrailerMagic.end(), bytes.begin()))
        return make_error(ErrorCode::corrupt, "trailer: bad signature (archive truncated or not finalized)");
    if (xxh3_64(bytes.first(56)) != load_le64(bytes.data() + 56))
        return make_error(ErrorCode::corrupt, "trailer: checksum mismatch");
    Reader r(bytes, "trailer");
    if (const auto magic = r.raw(8); !magic)
        return std::unexpected(magic.error());
    Trailer t;
    PACKER_TRY_ASSIGN(t.primary_index_offset, r.u64());
    PACKER_TRY_ASSIGN(t.secondary_index_offset, r.u64());
    PACKER_TRY_ASSIGN(t.index_record_size, r.u64());
    PACKER_TRY_ASSIGN(t.archive_size, r.u64());
    PACKER_TRY_ASSIGN(t.uuid, r.fixed<16>());
    return t;
}

// ------------------------------------------------------------ block header

Bytes encode_block_header(const BlockHeader& b, std::uint64_t seed) {
    Writer w;
    w.u32(kBlockMagic);
    w.u32(static_cast<std::uint32_t>(kBlockHeaderSize));
    w.u64(b.block_id);
    w.u64(b.stored_size);
    w.u64(b.raw_size);
    w.u64(b.payload_checksum);
    w.u64(xxh3_64(w.data(), seed));
    return w.take();
}

Result<BlockHeader> decode_block_header(ByteSpan bytes, std::uint64_t seed) {
    if (bytes.size() != kBlockHeaderSize)
        return make_error(ErrorCode::corrupt, "block header: wrong size");
    Reader r(bytes, "block header");
    PACKER_TRY_ASSIGN(const std::uint32_t magic, r.u32());
    PACKER_TRY_ASSIGN(const std::uint32_t size, r.u32());
    if (magic != kBlockMagic || size != kBlockHeaderSize)
        return make_error(ErrorCode::corrupt, "block header: bad signature");
    if (xxh3_64(bytes.first(40), seed) != load_le64(bytes.data() + 40))
        return make_error(ErrorCode::corrupt, "block header: checksum mismatch");
    BlockHeader b;
    PACKER_TRY_ASSIGN(b.block_id, r.u64());
    PACKER_TRY_ASSIGN(b.stored_size, r.u64());
    PACKER_TRY_ASSIGN(b.raw_size, r.u64());
    PACKER_TRY_ASSIGN(b.payload_checksum, r.u64());
    return b;
}

std::uint64_t data_begin(std::uint64_t mandatory_features) noexcept {
    return kHeaderSize + ((mandatory_features & mandatory::encryption) ? kEncryptionRecordSize : 0);
}

// ------------------------------------------------------------ index header

Bytes encode_index_header(const IndexHeader& h, std::uint64_t seed) {
    Writer w;
    w.u32(kIndexMagic);
    w.u32(static_cast<std::uint32_t>(kIndexHeaderSize));
    w.u64(h.raw_size);
    w.u64(h.stored_size);
    w.u32(h.compression);
    w.u32(0);
    w.u64(h.raw_checksum);
    w.u64(xxh3_64(w.data(), seed));
    return w.take();
}

Result<IndexHeader> decode_index_header(ByteSpan bytes, std::uint64_t seed) {
    if (bytes.size() != kIndexHeaderSize)
        return make_error(ErrorCode::corrupt, "index header: wrong size");
    Reader r(bytes, "index header");
    PACKER_TRY_ASSIGN(const std::uint32_t magic, r.u32());
    PACKER_TRY_ASSIGN(const std::uint32_t size, r.u32());
    if (magic != kIndexMagic || size != kIndexHeaderSize)
        return make_error(ErrorCode::corrupt, "index header: bad signature");
    if (xxh3_64(bytes.first(40), seed) != load_le64(bytes.data() + 40))
        return make_error(ErrorCode::corrupt, "index header: checksum mismatch");
    IndexHeader h;
    PACKER_TRY_ASSIGN(h.raw_size, r.u64());
    PACKER_TRY_ASSIGN(h.stored_size, r.u64());
    PACKER_TRY_ASSIGN(h.compression, r.u32());
    PACKER_TRY_ASSIGN(const std::uint32_t reserved, r.u32());
    PACKER_TRY_ASSIGN(h.raw_checksum, r.u64());
    if (reserved != 0)
        return make_error(ErrorCode::corrupt, "index header: non-zero reserved field");
    if (h.compression > 1)
        return make_error(ErrorCode::unsupported, "index header: unknown compression");
    return h;
}

// --------------------------------------------------------------- index body

const Digest256* stream_digest(const Index& x, std::uint64_t stream) {
    if (stream >= x.streams.size())
        return nullptr;
    const auto& st = x.streams[static_cast<std::size_t>(stream)];
    if (st.kind == StreamKind::derived)
        return &st.digest;
    if (st.chunks.size() != 1 || st.chunks[0].count != 1 || st.chunks[0].first >= x.chunks.size())
        return nullptr;
    const auto& c = x.chunks[static_cast<std::size_t>(st.chunks[0].first)];
    return c.length == st.size ? &c.digest : nullptr;
}

Bytes encode_index_body(const Index& x) {
    const bool compact = (x.mandatory_features & mandatory::compact_index) != 0;
    Writer w;
    w.u8(1); // index body format
    w.varint(x.mandatory_features);
    w.varint(x.optional_features);
    w.str(x.writer);
    auto section = [&w](std::uint64_t number, const Writer& body) {
        w.varint(tag_of(number, false));
        w.bytes(body.data());
    };
    {
        Writer s;
        s.varint(x.required_methods.size());
        for (const auto& m : x.required_methods) {
            s.varint(m.id);
            s.varint(m.version);
        }
        section(s_methods, s);
    }
    {
        Writer s;
        s.varint(x.blocks.size());
        for (const auto& b : x.blocks) {
            s.varint(b.offset);
            s.varint(b.stored_size);
            s.varint(b.raw_size);
            s.varint(b.decode_memory);
            s.u64(b.payload_checksum);
            s.varint(b.stages.size());
            for (const auto& st : b.stages) {
                s.varint(st.method.id);
                s.varint(st.method.version);
                s.bytes(st.params);
                s.varint(st.input_size);
            }
            s.varint(b.dependencies.size());
            for (auto d : b.dependencies)
                s.varint(d);
        }
        section(s_blocks, s);
    }
    {
        Writer s;
        s.varint(x.chunks.size());
        std::vector<std::uint64_t> end(x.blocks.size(), 0); // compact: where each block's last chunk ended
        for (const auto& c : x.chunks) {
            s.varint(c.block);
            if (compact) {
                const bool follows = c.block < end.size() && end[c.block] == c.offset;
                s.varint(follows ? 0 : c.offset + 1);
                if (c.block < end.size())
                    end[c.block] = c.offset + c.length;
            } else {
                s.varint(c.offset);
            }
            s.varint(c.length);
            put_digest(s, c.digest);
        }
        section(s_chunks, s);
    }
    {
        Writer s;
        s.varint(x.streams.size());
        std::uint64_t next = 0; // compact: where the previous chunk range ended
        for (const auto& st : x.streams) {
            s.u8(static_cast<std::uint8_t>(st.kind));
            if (!compact || st.kind == StreamKind::derived)
                s.varint(st.size);
            if (st.kind == StreamKind::stored) {
                s.varint(st.chunks.size());
                for (const auto& r : st.chunks) {
                    s.varint(compact ? zigzag(r.first, next) : r.first);
                    s.varint(r.count);
                    next = r.first + r.count;
                }
            } else {
                s.varint(st.method.id);
                s.varint(st.method.version);
                s.bytes(st.params);
                s.varint(st.inputs.size());
                for (auto in : st.inputs)
                    s.varint(in);
                put_digest(s, st.digest);
            }
        }
        section(s_streams, s);
    }
    {
        Writer s;
        s.varint(x.entries.size());
        std::uint64_t next_stream = 0; // compact: the stream after the previous file's
        for (const auto& e : x.entries) {
            s.varint(e.parent);
            s.u8(static_cast<std::uint8_t>(e.name_encoding));
            s.str(e.name);
            s.u8(static_cast<std::uint8_t>(e.type));
            switch (e.type) {
            case EntryType::file: {
                if (!compact) {
                    s.varint(e.size);
                    s.varint(e.stream);
                    put_digest(s, e.digest);
                    break;
                }
                const Digest256* d = stream_digest(x, e.stream);
                const bool from_stream = d && *d == e.digest;
                s.varint((zigzag(e.stream, next_stream) << 1) | (from_stream ? 1 : 0));
                next_stream = e.stream + 1;
                if (!from_stream)
                    put_digest(s, e.digest);
                break;
            }
            case EntryType::symlink:
                s.u8(static_cast<std::uint8_t>(e.link_kind));
                s.str(e.link_target);
                break;
            case EntryType::hardlink:
                s.varint(e.hardlink_target);
                break;
            case EntryType::special:
                s.u8(static_cast<std::uint8_t>(e.special));
                s.varint(e.device);
                break;
            case EntryType::directory:
                break;
            }
            encode_metadata(s, e.meta);
        }
        section(s_entries, s);
    }
    return w.take();
}

Result<Index> decode_index_body(ByteSpan body) {
    Reader r(body, "index");
    Index x;
    PACKER_TRY_ASSIGN(const std::uint8_t fmt, r.u8());
    if (fmt != 1)
        return make_error(ErrorCode::unsupported, "index: unsupported body format " + std::to_string(fmt));
    PACKER_TRY_ASSIGN(x.mandatory_features, r.varint());
    PACKER_TRY_ASSIGN(x.optional_features, r.varint());
    PACKER_TRY_ASSIGN(x.writer, r.str(limits::max_writer_name));
    const bool compact = (x.mandatory_features & mandatory::compact_index) != 0;
    std::uint64_t last_number = 0;
    std::uint32_t seen = 0;
    while (!r.at_end()) {
        PACKER_TRY_ASSIGN(const std::uint64_t tag, r.varint());
        PACKER_TRY_ASSIGN(const ByteSpan payload, r.bytes(limits::max_index_raw));
        const std::uint64_t number = tag >> 1;
        if (number <= last_number)
            return r.fail("sections out of order");
        last_number = number;
        Reader s(payload, "index section");
        switch (number) {
        case s_methods: {
            PACKER_TRY_ASSIGN(const std::uint64_t n, read_count(s, 1u << 16, 2, "methods"));
            x.required_methods.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(n, 4096)));
            for (std::uint64_t i = 0; i < n; ++i) {
                PACKER_TRY_ASSIGN(const std::uint64_t id, s.varint_max(0xFFFF, "method id"));
                PACKER_TRY_ASSIGN(const std::uint64_t ver, s.varint_max(0xFFFF, "method version"));
                MethodRef m{static_cast<std::uint16_t>(id), static_cast<std::uint16_t>(ver)};
                if (!x.required_methods.empty() && !(x.required_methods.back() < m))
                    return s.fail("method list not strictly increasing");
                x.required_methods.push_back(m);
            }
            break;
        }
        case s_blocks: {
            PACKER_TRY_ASSIGN(const std::uint64_t n, read_count(s, limits::max_blocks, 14, "blocks"));
            x.blocks.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(n, 4096)));
            for (std::uint64_t i = 0; i < n; ++i) {
                BlockDesc b;
                PACKER_TRY_ASSIGN(b.offset, s.varint());
                PACKER_TRY_ASSIGN(b.stored_size, s.varint());
                PACKER_TRY_ASSIGN(b.raw_size, s.varint_max(limits::max_block_raw, "block raw size"));
                PACKER_TRY_ASSIGN(b.decode_memory, s.varint());
                PACKER_TRY_ASSIGN(b.payload_checksum, s.u64());
                PACKER_TRY_ASSIGN(const std::uint64_t ns, s.varint_max(limits::max_stages, "stage count"));
                if (ns == 0)
                    return s.fail("block without stages");
                b.stages.reserve(static_cast<std::size_t>(ns));
                for (std::uint64_t si = 0; si < ns; ++si) {
                    Stage st;
                    PACKER_TRY_ASSIGN(const std::uint64_t id, s.varint_max(0xFFFF, "method id"));
                    PACKER_TRY_ASSIGN(const std::uint64_t ver, s.varint_max(0xFFFF, "method version"));
                    st.method = {static_cast<std::uint16_t>(id), static_cast<std::uint16_t>(ver)};
                    PACKER_TRY_ASSIGN(const ByteSpan p, s.bytes(limits::max_params));
                    st.params.assign(p.begin(), p.end());
                    PACKER_TRY_ASSIGN(st.input_size, s.varint_max(limits::max_block_raw, "stage size"));
                    b.stages.push_back(std::move(st));
                }
                PACKER_TRY_ASSIGN(const std::uint64_t nd,
                                  s.varint_max(limits::max_dependencies, "dependencies"));
                b.dependencies.reserve(static_cast<std::size_t>(nd));
                for (std::uint64_t di = 0; di < nd; ++di) {
                    PACKER_TRY_ASSIGN(const std::uint64_t d, s.varint());
                    b.dependencies.push_back(d);
                }
                x.blocks.push_back(std::move(b));
            }
            seen |= 1u << s_blocks;
            break;
        }
        case s_chunks: {
            PACKER_TRY_ASSIGN(const std::uint64_t n, read_count(s, limits::max_chunks, 35, "chunks"));
            x.chunks.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(n, 4096)));
            std::vector<std::uint64_t> end(x.blocks.size(), 0);
            for (std::uint64_t i = 0; i < n; ++i) {
                ChunkDesc c;
                PACKER_TRY_ASSIGN(c.block, s.varint());
                PACKER_TRY_ASSIGN(c.offset, s.varint());
                PACKER_TRY_ASSIGN(c.length, s.varint());
                if (compact) {
                    if (c.block >= end.size())
                        return s.fail("chunk block out of range");
                    c.offset = c.offset == 0 ? end[c.block] : c.offset - 1;
                    const auto e = checked_add(c.offset, c.length);
                    if (!e)
                        return s.fail("chunk extent overflows");
                    end[c.block] = *e;
                }
                PACKER_TRY_ASSIGN(c.digest, s.fixed<32>());
                x.chunks.push_back(c);
            }
            seen |= 1u << s_chunks;
            break;
        }
        case s_streams: {
            PACKER_TRY_ASSIGN(const std::uint64_t n,
                              read_count(s, limits::max_streams, compact ? 2 : 3, "streams"));
            x.streams.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(n, 4096)));
            // Compact: a stored stream's size is the sum of its chunks'
            // lengths, from prefix sums so that no range is walked.
            std::vector<std::uint64_t> before;
            if (compact) {
                before.resize(x.chunks.size() + 1, 0);
                for (std::size_t i = 0; i < x.chunks.size(); ++i) {
                    const auto t = checked_add(before[i], x.chunks[i].length);
                    if (!t)
                        return s.fail("chunk lengths overflow");
                    before[i + 1] = *t;
                }
            }
            std::uint64_t next = 0;
            for (std::uint64_t i = 0; i < n; ++i) {
                StreamDesc st;
                PACKER_TRY_ASSIGN(const std::uint8_t kind, s.u8());
                if (kind > 1)
                    return s.fail("unknown stream kind");
                st.kind = static_cast<StreamKind>(kind);
                if (!compact || st.kind == StreamKind::derived) {
                    PACKER_TRY_ASSIGN(st.size, s.varint());
                }
                if (st.kind == StreamKind::stored) {
                    PACKER_TRY_ASSIGN(const std::uint64_t nr,
                                      read_count(s, limits::max_chunks, 2, "chunk ranges"));
                    st.chunks.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(nr, 4096)));
                    for (std::uint64_t ri = 0; ri < nr; ++ri) {
                        ChunkRange cr;
                        PACKER_TRY_ASSIGN(cr.first, s.varint());
                        PACKER_TRY_ASSIGN(cr.count, s.varint());
                        if (compact) {
                            cr.first = unzigzag(cr.first, next);
                            const auto last = checked_add(cr.first, cr.count);
                            if (!last || *last > x.chunks.size())
                                return s.fail("chunk range out of bounds");
                            const auto t = checked_add(st.size, before[*last] - before[cr.first]);
                            if (!t)
                                return s.fail("stream size overflows");
                            st.size = *t;
                            next = *last;
                        }
                        st.chunks.push_back(cr);
                    }
                } else {
                    PACKER_TRY_ASSIGN(const std::uint64_t id, s.varint_max(0xFFFF, "method id"));
                    PACKER_TRY_ASSIGN(const std::uint64_t ver, s.varint_max(0xFFFF, "method version"));
                    st.method = {static_cast<std::uint16_t>(id), static_cast<std::uint16_t>(ver)};
                    PACKER_TRY_ASSIGN(const ByteSpan p, s.bytes(limits::max_params));
                    st.params.assign(p.begin(), p.end());
                    PACKER_TRY_ASSIGN(const std::uint64_t ni,
                                      read_count(s, limits::max_transform_inputs, 1, "transform inputs"));
                    st.inputs.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(ni, 4096)));
                    for (std::uint64_t ii = 0; ii < ni; ++ii) {
                        PACKER_TRY_ASSIGN(const std::uint64_t in, s.varint());
                        st.inputs.push_back(in);
                    }
                    PACKER_TRY_ASSIGN(st.digest, s.fixed<32>());
                }
                x.streams.push_back(std::move(st));
            }
            seen |= 1u << s_streams;
            break;
        }
        case s_entries: {
            PACKER_TRY_ASSIGN(const std::uint64_t n, read_count(s, limits::max_entries, 6, "entries"));
            x.entries.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(n, 4096)));
            std::uint64_t next_stream = 0;
            for (std::uint64_t i = 0; i < n; ++i) {
                Entry e;
                PACKER_TRY_ASSIGN(e.parent, s.varint());
                PACKER_TRY_ASSIGN(const std::uint8_t enc, s.u8());
                if (enc > 2)
                    return s.fail("unknown name encoding");
                e.name_encoding = static_cast<NameEncoding>(enc);
                PACKER_TRY_ASSIGN(e.name, s.str(limits::max_name));
                if (e.name.empty())
                    return s.fail("entry has an empty name");
                PACKER_TRY_ASSIGN(const std::uint8_t type, s.u8());
                if (type > 4)
                    return s.fail("unknown entry type");
                e.type = static_cast<EntryType>(type);
                switch (e.type) {
                case EntryType::file: {
                    if (!compact) {
                        PACKER_TRY_ASSIGN(e.size, s.varint());
                        PACKER_TRY_ASSIGN(e.stream, s.varint());
                        PACKER_TRY_ASSIGN(e.digest, s.fixed<32>());
                        break;
                    }
                    PACKER_TRY_ASSIGN(const std::uint64_t ref, s.varint());
                    e.stream = unzigzag(ref >> 1, next_stream);
                    if (e.stream >= x.streams.size())
                        return s.fail("file stream out of range");
                    next_stream = e.stream + 1;
                    e.size = x.streams[static_cast<std::size_t>(e.stream)].size;
                    if ((ref & 1) != 0) {
                        const Digest256* d = stream_digest(x, e.stream);
                        if (!d)
                            return s.fail("file digest implied by a stream that has none");
                        e.digest = *d;
                    } else {
                        PACKER_TRY_ASSIGN(e.digest, s.fixed<32>());
                    }
                    break;
                }
                case EntryType::symlink: {
                    PACKER_TRY_ASSIGN(const std::uint8_t lk, s.u8());
                    if (lk > 2)
                        return s.fail("unknown link kind");
                    e.link_kind = static_cast<LinkKind>(lk);
                    PACKER_TRY_ASSIGN(e.link_target, s.str(limits::max_name));
                    break;
                }
                case EntryType::hardlink: {
                    PACKER_TRY_ASSIGN(e.hardlink_target, s.varint());
                    break;
                }
                case EntryType::special: {
                    PACKER_TRY_ASSIGN(const std::uint8_t sk, s.u8());
                    if (sk > 3)
                        return s.fail("unknown special file kind");
                    e.special = static_cast<SpecialKind>(sk);
                    PACKER_TRY_ASSIGN(e.device, s.varint());
                    break;
                }
                case EntryType::directory:
                    break;
                }
                PACKER_TRY_STATUS(decode_metadata(s, e.meta));
                x.entries.push_back(std::move(e));
            }
            seen |= 1u << s_entries;
            break;
        }
        default:
            if ((tag & kOptionalBit) == 0)
                return make_error(ErrorCode::unsupported,
                                  "index: unknown mandatory section " + std::to_string(number));
            continue; // optional section: skipped as permitted by the specification
        }
        PACKER_TRY_STATUS(s.expect_end());
    }
    const std::uint32_t required =
        (1u << s_blocks) | (1u << s_chunks) | (1u << s_streams) | (1u << s_entries);
    if ((seen & required) != required)
        return r.fail("missing mandatory section");
    return x;
}

std::uint64_t encryption_overhead(const Index& x, const Trailer& t, std::uint32_t segment_log) {
    std::uint64_t n = kEncryptionRecordSize;
    for (const auto& b : x.blocks)
        n += ArchiveKeys::tag_bytes(b.stored_size, segment_log);
    const std::uint64_t copies = t.secondary_index_offset != 0 ? 2 : 1;
    return n + copies * ArchiveKeys::tag_bytes(t.index_record_size - kIndexHeaderSize, segment_log);
}

Result<Bytes> encode_index_record(const Index& index, std::uint64_t seed, const ArchiveKeys* keys) {
    const Bytes body = encode_index_body(index);
    if (body.size() > limits::max_index_raw)
        return make_error(ErrorCode::limit_exceeded, "index too large");
    Bytes compressed(ZSTD_compressBound(body.size()));
    // Level 19 up to 16 MiB of index (about a second): the index is stored
    // twice and its names and metadata compress far better than at 12 (D-0063).
    const int level = body.size() <= (16u << 20) ? 19 : 15;
    const std::size_t n =
        ZSTD_compress(compressed.data(), compressed.size(), body.data(), body.size(), level);
    IndexHeader h;
    h.raw_size = body.size();
    h.raw_checksum = xxh3_64(body, seed);
    const Bytes* payload = &body;
    if (!ZSTD_isError(n) && n < body.size()) {
        compressed.resize(n);
        h.compression = 1;
        payload = &compressed;
    }
    Bytes sealed;
    if (keys) {
        // Encrypted (format-v1.md section 4.3): the decoded size stays inside the
        // sealed payload, and the checksum covers the sealed bytes.
        sealed = keys->seal_index(*payload);
        payload = &sealed;
        h.raw_size = 0;
        h.raw_checksum = xxh3_64(sealed, seed);
    }
    h.stored_size = payload->size();
    Bytes rec = encode_index_header(h, seed);
    rec.insert(rec.end(), payload->begin(), payload->end());
    return rec;
}

Result<Index> decode_index_record(ByteSpan record, std::uint64_t seed, std::uint64_t max_raw,
                                  const ArchiveKeys* keys) {
    if (record.size() < kIndexHeaderSize)
        return make_error(ErrorCode::corrupt, "index: record too small");
    PACKER_TRY_ASSIGN(const IndexHeader h, decode_index_header(record.first(kIndexHeaderSize), seed));
    if (h.stored_size != record.size() - kIndexHeaderSize)
        return make_error(ErrorCode::corrupt, "index: stored size mismatch");
    ByteSpan payload = record.subspan(kIndexHeaderSize);
    std::uint64_t raw_size = h.raw_size;
    Bytes opened;
    if (keys) {
        if (h.raw_size != 0 || xxh3_64(payload, seed) != h.raw_checksum)
            return make_error(ErrorCode::corrupt, "index: checksum mismatch");
        PACKER_TRY_ASSIGN(opened, keys->open_index(payload));
        payload = opened;
        raw_size =
            h.compression == 0 ? payload.size() : ZSTD_getFrameContentSize(payload.data(), payload.size());
        if (raw_size >= ZSTD_CONTENTSIZE_ERROR)
            return make_error(ErrorCode::corrupt, "index: no frame content size");
    }
    if (raw_size > std::min(max_raw, limits::max_index_raw))
        return make_error(ErrorCode::limit_exceeded, "index: raw size exceeds limit");
    Bytes body;
    if (h.compression == 0) {
        if (raw_size != payload.size())
            return make_error(ErrorCode::corrupt, "index: size mismatch");
        body.assign(payload.begin(), payload.end());
    } else {
        const std::size_t fcs_comp = ZSTD_findFrameCompressedSize(payload.data(), payload.size());
        if (ZSTD_isError(fcs_comp) || fcs_comp != payload.size())
            return make_error(ErrorCode::corrupt, "index: trailing data or invalid zstd frame");
        const unsigned long long fcs = ZSTD_getFrameContentSize(payload.data(), payload.size());
        if (fcs != raw_size)
            return make_error(ErrorCode::corrupt, "index: compressed frame size mismatch");
        body.resize(static_cast<std::size_t>(raw_size));
        const std::size_t n = ZSTD_decompress(body.data(), body.size(), payload.data(), payload.size());
        if (ZSTD_isError(n) || n != raw_size)
            return make_error(ErrorCode::corrupt, "index: decompression failed");
    }
    if (!keys && xxh3_64(body, seed) != h.raw_checksum)
        return make_error(ErrorCode::corrupt, "index: checksum mismatch");
    return decode_index_body(body);
}

// --------------------------------------------------------------- validation

std::vector<std::uint32_t> derived_depths(const Index& index) {
    std::vector<std::uint32_t> depth(index.streams.size(), 0);
    for (std::size_t i = 0; i < index.streams.size(); ++i) {
        const auto& s = index.streams[i];
        if (s.kind != StreamKind::derived)
            continue;
        std::uint32_t d = 0;
        for (auto in : s.inputs)
            if (in < i)
                d = std::max(d, depth[static_cast<std::size_t>(in)]);
        depth[i] = d + 1;
    }
    return depth;
}

std::uint64_t chunk_references(const Index& x) {
    constexpr std::uint64_t kMax = ~0ull;
    const auto add = [](std::uint64_t a, std::uint64_t b) { return a > kMax - b ? kMax : a + b; };
    std::vector<std::uint64_t> per(x.streams.size(), 0);
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < x.streams.size(); ++i) {
        const auto& s = x.streams[i];
        if (s.kind == StreamKind::stored) {
            for (const auto& r : s.chunks)
                per[i] = add(per[i], r.count);
            total = add(total, per[i]);
            // A walk visits an empty stream too, so each use of one counts.
            per[i] = std::max<std::uint64_t>(per[i], 1);
        } else {
            for (const auto in : s.inputs)
                per[i] = add(per[i], per[static_cast<std::size_t>(in)]);
        }
    }
    const auto use = [&](std::uint64_t id) { total = add(total, per[static_cast<std::size_t>(id)]); };
    for (const auto& e : x.entries) {
        if (e.type == EntryType::file)
            use(e.stream);
        for (const auto& a : e.meta.alt_streams)
            use(a.stream);
    }
    for (const auto& b : x.blocks)
        for (const auto d : b.dependencies)
            use(d);
    return total;
}

Status validate_index(const Index& x, std::uint64_t data_begin, std::uint64_t data_end) {
    if (x.mandatory_features & ~mandatory::known)
        return make_error(ErrorCode::unsupported, "index: unknown mandatory features");
    if (x.writer.size() > limits::max_writer_name)
        return over_limit("writer string exceeds limit");
    if (x.required_methods.size() > (1u << 16))
        return over_limit("required method count exceeds limit");
    if (x.blocks.size() > limits::max_blocks)
        return over_limit("block count exceeds limit");
    if (x.chunks.size() > limits::max_chunks)
        return over_limit("chunk count exceeds limit");
    if (x.streams.size() > limits::max_streams)
        return over_limit("stream count exceeds limit");
    if (x.entries.size() > limits::max_entries)
        return over_limit("entry count exceeds limit");
    // Blocks: ordered, non-overlapping, inside the data region, consistent stages.
    std::uint64_t cursor = data_begin;
    for (std::size_t i = 0; i < x.blocks.size(); ++i) {
        const auto& b = x.blocks[i];
        if (b.raw_size > limits::max_block_raw)
            return over_limit("block " + std::to_string(i) + " raw size exceeds limit");
        if (b.stages.size() > limits::max_stages)
            return over_limit("block " + std::to_string(i) + " stage count exceeds limit");
        if (b.dependencies.size() > limits::max_dependencies)
            return over_limit("block " + std::to_string(i) + " dependency count exceeds limit");
        if (b.offset < cursor)
            return invalid("block " + std::to_string(i) + " overlaps or is out of order");
        const auto end = checked_add(b.offset, kBlockHeaderSize);
        const auto end2 = end ? checked_add(*end, b.stored_size) : std::nullopt;
        if (!end2 || *end2 > data_end)
            return invalid("block " + std::to_string(i) + " outside data region");
        cursor = *end2;
        if (b.stages.empty() || b.stages.front().input_size != b.raw_size)
            return invalid("block " + std::to_string(i) + " stage sizes inconsistent");
        for (auto d : b.dependencies)
            if (d >= x.streams.size())
                return invalid("block " + std::to_string(i) + " dependency out of range");
        for (const auto& st : b.stages) {
            if (st.params.size() > limits::max_params)
                return over_limit("block " + std::to_string(i) + " stage parameters exceed limit");
            if (st.input_size > limits::max_block_raw)
                return over_limit("block " + std::to_string(i) + " stage input size exceeds limit");
            if (!std::binary_search(x.required_methods.begin(), x.required_methods.end(), st.method))
                return invalid("block method not listed in required methods");
        }
    }
    // Chunks lie within their block's raw data.
    for (std::size_t i = 0; i < x.chunks.size(); ++i) {
        const auto& c = x.chunks[i];
        if (c.block >= x.blocks.size())
            return invalid("chunk " + std::to_string(i) + " block out of range");
        if (!range_within(c.offset, c.length, x.blocks[static_cast<std::size_t>(c.block)].raw_size))
            return invalid("chunk " + std::to_string(i) + " outside its block");
    }
    // Streams: stored lengths add up; derived inputs reference earlier streams.
    const auto depths = derived_depths(x);
    // Highest block id each stream needs (for dependency acyclicity).
    std::vector<std::uint64_t> max_block(x.streams.size(), 0);
    std::vector<bool> has_block(x.streams.size(), false);
    // A range costs the same whatever its length: an index may repeat a range
    // over every chunk any number of times (D-0063). Prefix sums give its
    // bytes; a tree of maxima over the chunks' blocks, its highest block.
    const std::size_t nc = x.chunks.size();
    std::vector<std::uint64_t> before(nc + 1, 0);
    std::vector<std::uint64_t> tree(2 * nc, 0);
    for (std::size_t c = 0; c < nc; ++c) {
        const auto t = checked_add(before[c], x.chunks[c].length);
        if (!t)
            return invalid("chunk lengths overflow");
        before[c + 1] = *t;
        tree[nc + c] = x.chunks[c].block;
    }
    for (std::size_t k = nc; k-- > 1;)
        tree[k] = std::max(tree[2 * k], tree[2 * k + 1]);
    auto highest_block = [&](std::size_t l, std::size_t r) {
        std::uint64_t m = 0;
        for (l += nc, r += nc; l < r; l >>= 1, r >>= 1) {
            if (l & 1)
                m = std::max(m, tree[l++]);
            if (r & 1)
                m = std::max(m, tree[--r]);
        }
        return m;
    };
    for (std::size_t i = 0; i < x.streams.size(); ++i) {
        const auto& s = x.streams[i];
        if (s.kind == StreamKind::stored) {
            if (s.chunks.size() > limits::max_chunks)
                return over_limit("stream " + std::to_string(i) + " chunk range count exceeds limit");
            std::uint64_t total = 0;
            for (const auto& r : s.chunks) {
                const auto last = checked_add(r.first, r.count);
                if (r.count == 0 || !last || *last > nc)
                    return invalid("stream " + std::to_string(i) + " chunk range out of bounds");
                const auto first = static_cast<std::size_t>(r.first), end = static_cast<std::size_t>(*last);
                const auto t = checked_add(total, before[end] - before[first]);
                if (!t)
                    return invalid("stream size overflow");
                total = *t;
                const std::uint64_t hb = highest_block(first, end);
                if (!has_block[i] || hb > max_block[i])
                    max_block[i] = hb;
                has_block[i] = true;
            }
            if (total != s.size)
                return invalid("stream " + std::to_string(i) + " size mismatch");
        } else {
            if (s.params.size() > limits::max_params)
                return over_limit("derived stream " + std::to_string(i) + " parameters exceed limit");
            if (s.inputs.size() > limits::max_transform_inputs)
                return over_limit("derived stream " + std::to_string(i) + " input count exceeds limit");
            if (s.inputs.empty())
                return invalid("derived stream without inputs");
            for (auto in : s.inputs) {
                if (in >= i)
                    return invalid("derived stream " + std::to_string(i) + " references a later stream");
                const auto j = static_cast<std::size_t>(in);
                if (has_block[j] && (!has_block[i] || max_block[j] > max_block[i]))
                    max_block[i] = max_block[j];
                has_block[i] = has_block[i] || has_block[j];
            }
            if (depths[i] > limits::max_derived_depth)
                return invalid("derived stream nesting too deep");
            if (!std::binary_search(x.required_methods.begin(), x.required_methods.end(), s.method))
                return invalid("transform not listed in required methods");
        }
    }
    for (std::size_t i = 0; i < x.blocks.size(); ++i)
        for (auto d : x.blocks[i].dependencies) {
            const auto j = static_cast<std::size_t>(d);
            if (has_block[j] && max_block[j] >= i)
                return invalid("block " + std::to_string(i) + " depends on itself or a later block");
        }
    // Dependency depth: supplying a block's dependencies decodes the blocks
    // their streams come from, and their dependencies in turn. A stream's
    // depth is the deepest block it reads (known once every block before
    // the first block depending on it has been visited). A segment tree over
    // chunks keeps repeated-range queries O(log C) per range instead of per
    // chunk.
    const bool any_deps = std::any_of(x.blocks.begin(), x.blocks.end(),
                                      [](const BlockDesc& b) { return !b.dependencies.empty(); });
    if (any_deps) {
        std::vector<std::vector<std::size_t>> block_chunks(x.blocks.size());
        for (std::size_t c = 0; c < nc; ++c)
            block_chunks[static_cast<std::size_t>(x.chunks[c].block)].push_back(c);
        std::vector<std::uint32_t> depth_tree(2 * nc, 0);
        auto set_chunk_depth = [&](std::size_t c, std::uint32_t v) {
            std::size_t k = nc + c;
            depth_tree[k] = v;
            for (k >>= 1; k >= 1; k >>= 1)
                depth_tree[k] = std::max(depth_tree[2 * k], depth_tree[2 * k + 1]);
        };
        auto max_chunk_depth = [&](std::size_t l, std::size_t r) {
            std::uint32_t m = 0;
            for (l += nc, r += nc; l < r; l >>= 1, r >>= 1) {
                if (l & 1)
                    m = std::max(m, depth_tree[l++]);
                if (r & 1)
                    m = std::max(m, depth_tree[--r]);
            }
            return m;
        };
        std::vector<std::uint32_t> block_depth(x.blocks.size(), 0);
        std::vector<std::int64_t> stream_depth(x.streams.size(), -1);
        auto depth_of = [&](auto&& self, std::size_t s) -> std::uint32_t {
            if (stream_depth[s] >= 0)
                return static_cast<std::uint32_t>(stream_depth[s]);
            std::uint32_t d = 0;
            const auto& st = x.streams[s];
            if (st.kind == StreamKind::stored) {
                for (const auto& r : st.chunks)
                    d = std::max(d, max_chunk_depth(static_cast<std::size_t>(r.first),
                                                    static_cast<std::size_t>(r.first + r.count)));
            } else {
                for (auto in : st.inputs)
                    d = std::max(d, self(self, static_cast<std::size_t>(in)));
            }
            stream_depth[s] = d;
            return d;
        };
        for (std::size_t i = 0; i < x.blocks.size(); ++i) {
            for (auto dep : x.blocks[i].dependencies)
                block_depth[i] =
                    std::max(block_depth[i], depth_of(depth_of, static_cast<std::size_t>(dep)) + 1);
            if (block_depth[i] > limits::max_dependency_depth)
                return invalid("block " + std::to_string(i) + " dependency chain too deep");
            if (block_depth[i] > 0)
                for (const std::size_t c : block_chunks[i])
                    set_chunk_depth(c, block_depth[i]);
        }
    }
    // Entries: parents are earlier directories; files reference valid streams.
    std::vector<std::uint32_t> path_depth(x.entries.size(), 0);
    for (std::size_t i = 0; i < x.entries.size(); ++i) {
        const auto& e = x.entries[i];
        if (e.parent > i)
            return invalid("entry " + std::to_string(i) + " parent is not an earlier entry");
        if (e.parent != 0) {
            const auto p = static_cast<std::size_t>(e.parent - 1);
            if (x.entries[p].type != EntryType::directory)
                return invalid("entry parent is not a directory");
            path_depth[i] = path_depth[p] + 1;
            if (path_depth[i] > limits::max_path_depth)
                return invalid("path nesting too deep");
        }
        if (e.name.empty())
            return invalid("entry " + std::to_string(i) + " has an empty name");
        if (e.name.size() > limits::max_name)
            return over_limit("entry " + std::to_string(i) + " name exceeds limit");
        if (e.name_encoding == NameEncoding::utf8 && !unicode::is_valid_utf8(e.name))
            return invalid("entry " + std::to_string(i) + " name is not valid UTF-8");
        if (e.name_encoding == NameEncoding::wtf8 && !unicode::is_valid_wtf8(e.name))
            return invalid("entry " + std::to_string(i) + " name is not valid WTF-8");
        switch (e.type) {
        case EntryType::file:
            if (e.stream >= x.streams.size() || x.streams[static_cast<std::size_t>(e.stream)].size != e.size)
                return invalid("entry " + std::to_string(i) + " content stream invalid");
            break;
        case EntryType::symlink:
            if (e.link_target.size() > limits::max_name)
                return over_limit("entry " + std::to_string(i) + " link target exceeds limit");
            break;
        case EntryType::hardlink:
            if (e.hardlink_target >= i ||
                x.entries[static_cast<std::size_t>(e.hardlink_target)].type != EntryType::file)
                return invalid("entry " + std::to_string(i) + " hard link target invalid");
            break;
        default:
            break;
        }
        PACKER_TRY_STATUS(validate_metadata_limits(e.meta, i));
        for (const auto& a : e.meta.alt_streams)
            if (a.stream >= x.streams.size() || x.streams[static_cast<std::size_t>(a.stream)].size != a.size)
                return invalid("entry " + std::to_string(i) + " alternate stream invalid");
    }
    return {};
}

} // namespace packer::archive
