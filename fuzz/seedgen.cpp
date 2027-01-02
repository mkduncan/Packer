// Generates the seed corpora for the fuzz targets from the current format
// implementation, so seeds never drift from what the writer produces.
//   packer_fuzz_seedgen <output-dir>
// Creates
// <output-dir>/{index,archive,profile,codec,identify,identify-signatures,transform,extract,salvage,recovery,repair,cli,gui_files}/.
#include "analysis/signatures.hpp"
#include "archive/codec.hpp"
#include "archive/pipeline.hpp"
#include "archive/reader.hpp"
#include "archive/writer.hpp"
#include "codec_input.hpp"
#include "codecs/codecs.hpp"
#include "config/layout.hpp"
#include "config/profile.hpp"
#include "config/settings.hpp"
#include "engine/create.hpp"
#include "engine/optimizer.hpp"
#include "engine/selftest.hpp"
#include "engine/update.hpp"
#include "filesystem/file.hpp"
#include "identify_samples.hpp"
#include "transform_input.hpp"
#include "transforms/transforms.hpp"
#include "update_input.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <numeric>
#include <optional>
#include <tuple>

using namespace packer;
using namespace packer::archive;
using packer::fuzz::crc32_ieee;
namespace stdfs = std::filesystem;

namespace {

int failures = 0;

// Seeds are regenerated on every run, so a plain write is enough (an atomic,
// write-through commit costs tens of milliseconds per file).
void put(const stdfs::path& p, ByteSpan data) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!f.flush()) {
        std::fprintf(stderr, "cannot write %s\n", p.string().c_str());
        ++failures;
    }
}

// Builds an archive; `shared` makes a second stream reuse the first chunk;
// `encrypted` seals it under the password the archive target supplies.
Status make_archive(const stdfs::path& path, const std::vector<std::string>& contents, bool dirs, bool shared,
                    bool redundant, std::vector<StageSpec> stages = {{&codecs::store(), {}}},
                    bool encrypted = false) {
    WriterOptions o;
    o.uuid = std::array<std::uint8_t, 16>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    o.deterministic = !encrypted;
    if (encrypted)
        o.encryption = EncryptOptions{"fuzz", 1, 8192};
    o.overwrite = true;
    o.redundant_index = redundant;
    PACKER_TRY_ASSIGN(ArchiveWriter w, ArchiveWriter::create(path, o));
    Index& x = w.index();
    if (dirs) {
        Entry d;
        d.type = EntryType::directory;
        d.name = "folder";
        d.meta.mtime_ns = 1;
        x.entries.push_back(d);
    }
    for (const auto& c : contents) {
        PACKER_TRY_ASSIGN(EncodedBlock eb, encode_block(as_bytes(c), stages, {}));
        PACKER_TRY_ASSIGN(const std::uint64_t blk, w.add_block(eb));
        x.chunks.push_back({blk, 0, c.size(), Blake3::hash(as_bytes(c))});
        StreamDesc s;
        s.size = c.size();
        if (!c.empty())
            s.chunks = {{x.chunks.size() - 1, 1}};
        x.streams.push_back(s);
        Entry e;
        e.parent = dirs ? 1 : 0;
        e.name = "f" + std::to_string(x.streams.size());
        e.size = c.size();
        e.stream = x.streams.size() - 1;
        e.digest = Blake3::hash(as_bytes(c));
        e.meta.mtime_ns = 1700000000000000000;
        e.meta.win_attributes = 0x20;
        x.entries.push_back(e);
    }
    if (shared && !x.chunks.empty()) {
        StreamDesc s;
        s.size = x.chunks[0].length;
        s.chunks = {{0, 1}};
        x.streams.push_back(s);
        Entry e;
        e.name = "dup";
        e.size = s.size;
        e.stream = x.streams.size() - 1;
        e.digest = x.chunks[0].digest;
        x.entries.push_back(e);
        Entry h;
        h.type = EntryType::hardlink;
        h.name = "hard";
        h.hardlink_target = x.entries.size() - 1;
        x.entries.push_back(h);
    }
    Entry l;
    l.type = EntryType::symlink;
    l.name = "link";
    l.link_target = "f1";
    x.entries.push_back(l);
    PACKER_TRY_STATUS(w.finish());
    return {};
}

// Archive whose one file is a derived stream: `original` through the
// transform `key`, its parts stored.
Status make_derived_archive(const stdfs::path& path, std::string_view key, ByteSpan original, ByteSpan hint) {
    const MethodEntry* e = Registry::instance().find(key);
    if (!e || !e->transform)
        return make_error(ErrorCode::internal, std::string(key) + " is not compiled");
    TransformContext tc;
    tc.hint = hint;
    PACKER_TRY_ASSIGN(const auto fwd, e->transform->forward(original, tc));
    if (!fwd)
        return make_error(ErrorCode::internal, std::string(key) + " did not apply");
    WriterOptions o;
    o.uuid = std::array<std::uint8_t, 16>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 17};
    o.deterministic = true;
    o.overwrite = true;
    PACKER_TRY_ASSIGN(ArchiveWriter w, ArchiveWriter::create(path, o));
    Index& x = w.index();
    StreamDesc d;
    d.kind = StreamKind::derived;
    d.size = original.size();
    d.method = {e->info.id, e->info.version};
    d.params = fwd->params;
    d.digest = Blake3::hash(original);
    for (const auto& part : fwd->parts) {
        StreamDesc s;
        s.size = part.size();
        if (!part.empty()) {
            const StageSpec store[] = {{&codecs::store(), {}}};
            PACKER_TRY_ASSIGN(EncodedBlock eb, encode_block(part, store, {}));
            PACKER_TRY_ASSIGN(const std::uint64_t blk, w.add_block(eb));
            x.chunks.push_back({blk, 0, part.size(), Blake3::hash(part)});
            s.chunks = {{x.chunks.size() - 1, 1}};
        }
        x.streams.push_back(s);
        d.inputs.push_back(x.streams.size() - 1);
    }
    x.streams.push_back(d);
    Entry f;
    f.name = "data";
    f.size = original.size();
    f.stream = x.streams.size() - 1;
    f.digest = d.digest;
    f.meta.mtime_ns = 1700000000000000000;
    x.entries.push_back(f);
    PACKER_TRY_STATUS(w.finish());
    return {};
}

// Block dependencies as create writes them (D-0035): a dictionary stream in
// a stored block, a `codec` block that reads it, and a second `codec` block
// that reads the first one's stream (a chain of depth 2).
Status make_dictionary_archive(const stdfs::path& path, std::string_view codec, std::string_view text) {
    const MethodEntry* e = Registry::instance().find(codec);
    if (!e || !e->block || !e->info.raw_dictionary)
        return make_error(ErrorCode::internal, "no dictionary codec");
    WriterOptions o;
    o.uuid = std::array<std::uint8_t, 16>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 18};
    o.deterministic = true;
    o.overwrite = true;
    PACKER_TRY_ASSIGN(ArchiveWriter w, ArchiveWriter::create(path, o));
    Index& x = w.index();
    std::string a_text, b_text;
    for (int i = 0; i < 6; ++i)
        a_text += std::string(text) + " #" + std::to_string(i) + "\n";
    for (int i = 0; i < 6; ++i)
        b_text += std::to_string(i) + ": " + a_text.substr(0, a_text.size() / 2);
    const ByteSpan dict = as_bytes(text), a = as_bytes(a_text), b = as_bytes(b_text);
    auto add = [&](ByteSpan data, std::optional<std::uint64_t> dep) -> Result<std::uint64_t> {
        const StageSpec store[] = {{&codecs::store(), {}}};
        const StageSpec coded[] = {{e->block, default_params(e->info)}};
        BlockContext ctx;
        Bytes dep_bytes;
        ByteSpan dep_span;
        if (dep) {
            dep_bytes = *dep == 0 ? Bytes(dict.begin(), dict.end()) : Bytes(a.begin(), a.end());
            dep_span = dep_bytes;
            ctx.dependencies = std::span(&dep_span, 1);
        }
        PACKER_TRY_ASSIGN(
            EncodedBlock eb,
            encode_block(data, dep ? std::span<const StageSpec>(coded) : std::span<const StageSpec>(store),
                         ctx));
        std::vector<std::uint64_t> deps;
        if (dep)
            deps.push_back(*dep);
        PACKER_TRY_ASSIGN(const std::uint64_t blk, w.add_block(eb, deps));
        x.chunks.push_back({blk, 0, data.size(), Blake3::hash(data)});
        StreamDesc s;
        s.size = data.size();
        s.chunks = {{x.chunks.size() - 1, 1}};
        x.streams.push_back(s);
        return x.streams.size() - 1;
    };
    PACKER_TRY_ASSIGN(const std::uint64_t ds, add(dict, std::nullopt));
    PACKER_TRY_ASSIGN(const std::uint64_t as, add(a, ds));
    PACKER_TRY_ASSIGN(const std::uint64_t bs, add(b, as));
    for (const auto& [name, id, data] : {std::tuple{"a.txt", as, a}, std::tuple{"b.txt", bs, b}}) {
        Entry f;
        f.name = name;
        f.size = data.size();
        f.stream = id;
        f.digest = Blake3::hash(data);
        f.meta.mtime_ns = 1700000000000000000;
        x.entries.push_back(f);
    }
    PACKER_TRY_STATUS(w.finish());
    return {};
}

void put_le32(Bytes& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void put_be32(Bytes& b, std::uint32_t v) {
    for (int i = 3; i >= 0; --i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

std::uint32_t adler32(ByteSpan d) {
    std::uint32_t a = 1, b = 0;
    for (const std::uint8_t x : d) {
        a = (a + x) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

void append_png_chunk(Bytes& png, const char* type, ByteSpan c) {
    put_be32(png, static_cast<std::uint32_t>(c.size()));
    const std::size_t at = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), c.begin(), c.end());
    put_be32(png, crc32_ieee(ByteSpan(png).subspan(at)));
}

// A ustar archive of the given members.
Bytes tar_of(const std::vector<std::pair<std::string, Bytes>>& members) {
    auto octal = [](Bytes& h, std::size_t at, std::size_t digits, std::uint64_t v) {
        for (std::size_t i = digits; i-- > 0; v >>= 3)
            h[at + i] = static_cast<std::uint8_t>('0' + (v & 7));
    };
    Bytes t;
    for (const auto& [name, data] : members) {
        Bytes h(512, 0);
        std::copy(name.begin(), name.end(), h.begin());
        octal(h, 100, 7, 0644);
        octal(h, 124, 11, data.size());
        h[156] = '0';
        std::copy_n("ustar\0"
                    "00",
                    8, h.begin() + 257);
        std::fill(h.begin() + 148, h.begin() + 156, std::uint8_t{' '});
        std::uint32_t sum = 0;
        for (const std::uint8_t c : h)
            sum += c;
        octal(h, 148, 6, sum);
        h[154] = 0;
        t.insert(t.end(), h.begin(), h.end());
        t.insert(t.end(), data.begin(), data.end());
        t.resize((t.size() + 511) / 512 * 512, 0);
    }
    t.resize(t.size() + 1024, 0);
    return t;
}

// gzip member around a pinned-zlib DEFLATE body (CRC left 0: not checked by
// the parser).
std::optional<Bytes> gzip_of(const Bytes& data) {
    auto body = transforms::pinned_deflate(data, 6, 8, 15, 0);
    if (!body)
        return std::nullopt;
    Bytes g{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
    g.insert(g.end(), body->begin(), body->end());
    put_le32(g, 0);
    put_le32(g, static_cast<std::uint32_t>(data.size()));
    return g;
}

// A ZIP whose one entry is stored or deflated, with its central directory.
Bytes zip_of(const std::string& name, const Bytes& raw, const Bytes& body, std::uint16_t method) {
    Bytes z, cd;
    const std::uint32_t crc = crc32_ieee(raw);
    auto header = [&](Bytes& h, bool local) {
        put_le32(h, local ? 0x04034B50 : 0x02014B50);
        if (!local)
            h.insert(h.end(), {20, 0});
        h.insert(h.end(), {20, 0, 0, 0, static_cast<std::uint8_t>(method),
                           static_cast<std::uint8_t>(method >> 8), 0, 0, 0x21, 0});
        put_le32(h, crc);
        put_le32(h, static_cast<std::uint32_t>(body.size()));
        put_le32(h, static_cast<std::uint32_t>(raw.size()));
        h.insert(h.end(), {static_cast<std::uint8_t>(name.size()), 0, 0, 0});
        if (!local) {
            h.insert(h.end(), 10, 0); // comment length, disk, internal and external attributes
            put_le32(h, 0);           // local header offset
        }
        h.insert(h.end(), name.begin(), name.end());
    };
    header(z, true);
    z.insert(z.end(), body.begin(), body.end());
    header(cd, false);
    const std::uint32_t at = static_cast<std::uint32_t>(z.size());
    z.insert(z.end(), cd.begin(), cd.end());
    put_le32(z, 0x06054B50);
    z.insert(z.end(), {0, 0, 0, 0, 1, 0, 1, 0});
    put_le32(z, static_cast<std::uint32_t>(cd.size()));
    put_le32(z, at);
    z.insert(z.end(), {0, 0});
    return z;
}

Bytes stored_zip_of(const std::string& name, const Bytes& data) {
    return zip_of(name, data, data, 0);
}

void put_le16(Bytes& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
}

void put_le64(Bytes& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void put_both16(Bytes& b, std::uint16_t v) {
    put_le16(b, v);
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v));
}

void put_both32(Bytes& b, std::uint32_t v) {
    put_le32(b, v);
    put_be32(b, v);
}

Bytes cpio_of(const std::string& name, const Bytes& data) {
    Bytes out;
    auto entry = [&](const std::string& n, ByteSpan d, std::uint32_t mode) {
        const std::string hdr = std::format(
            "070701{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}", 1u, mode,
            0u, 0u, 1u, 0u, static_cast<std::uint32_t>(d.size()), 0u, 0u, 0u, 0u,
            static_cast<std::uint32_t>(n.size() + 1), 0u);
        out.insert(out.end(), hdr.begin(), hdr.end());
        out.insert(out.end(), n.begin(), n.end());
        out.push_back(0);
        out.resize((out.size() + 3) & ~std::size_t{3}, 0);
        out.insert(out.end(), d.begin(), d.end());
        out.resize((out.size() + 3) & ~std::size_t{3}, 0);
    };
    entry(name, data, 0100644);
    entry("TRAILER!!!", {}, 0);
    return out;
}

Bytes ar_of(const std::vector<std::pair<std::string, Bytes>>& members) {
    std::string s = "!<arch>\n";
    for (const auto& [name, data] : members) {
        s += std::format("{:<16}{:<12}{:<6}{:<6}{:<8}{:<10}`\n", name, 0, 0, 0, 644, data.size());
        s.append(reinterpret_cast<const char*>(data.data()), data.size());
        if (data.size() & 1)
            s += '\n';
    }
    return Bytes(s.begin(), s.end());
}

Bytes zip64_of(const std::string& name, const Bytes& data) {
    Bytes z;
    const std::uint32_t crc = crc32_ieee(data);
    put_le32(z, 0x04034B50u);
    put_le16(z, 45);
    put_le16(z, 0);
    put_le16(z, 0);
    put_le16(z, 0);
    put_le16(z, 0);
    put_le32(z, crc);
    put_le32(z, 0xFFFFFFFFu);
    put_le32(z, 0xFFFFFFFFu);
    put_le16(z, static_cast<std::uint16_t>(name.size()));
    put_le16(z, 20);
    z.insert(z.end(), name.begin(), name.end());
    put_le16(z, 0x0001);
    put_le16(z, 16);
    put_le64(z, data.size());
    put_le64(z, data.size());
    z.insert(z.end(), data.begin(), data.end());

    const std::uint64_t cd_off = z.size();
    Bytes cd;
    put_le32(cd, 0x02014B50u);
    put_le16(cd, 45);
    put_le16(cd, 45);
    put_le16(cd, 0);
    put_le16(cd, 0);
    put_le16(cd, 0);
    put_le16(cd, 0);
    put_le32(cd, crc);
    put_le32(cd, 0xFFFFFFFFu);
    put_le32(cd, 0xFFFFFFFFu);
    put_le16(cd, static_cast<std::uint16_t>(name.size()));
    put_le16(cd, 28);
    put_le16(cd, 0);
    put_le16(cd, 0);
    put_le16(cd, 0);
    put_le32(cd, 0);
    put_le32(cd, 0xFFFFFFFFu);
    cd.insert(cd.end(), name.begin(), name.end());
    put_le16(cd, 0x0001);
    put_le16(cd, 24);
    put_le64(cd, data.size());
    put_le64(cd, data.size());
    put_le64(cd, 0);
    z.insert(z.end(), cd.begin(), cd.end());

    const std::uint64_t z64_off = z.size();
    put_le32(z, 0x06064B50u);
    put_le64(z, 44);
    put_le16(z, 45);
    put_le16(z, 45);
    put_le32(z, 0);
    put_le32(z, 0);
    put_le64(z, 1);
    put_le64(z, 1);
    put_le64(z, cd.size());
    put_le64(z, cd_off);
    put_le32(z, 0x07064B50u);
    put_le32(z, 0);
    put_le64(z, z64_off);
    put_le32(z, 1);
    put_le32(z, 0x06054B50u);
    put_le16(z, 0);
    put_le16(z, 0);
    put_le16(z, 0xFFFF);
    put_le16(z, 0xFFFF);
    put_le32(z, 0xFFFFFFFFu);
    put_le32(z, 0xFFFFFFFFu);
    put_le16(z, 0);
    return z;
}

Bytes pax_tar_of(const std::string& name, const Bytes& data) {
    const std::string body = std::format(" size={}\n", data.size());
    std::size_t rec_len = body.size() + 1;
    if (std::to_string(rec_len).size() + body.size() != rec_len)
        rec_len = body.size() + std::to_string(rec_len + 1).size();
    const std::string rec = std::format("{}{}", rec_len, body);
    Bytes t;
    auto add = [&](std::string_view n, char kind, std::size_t sz, ByteSpan p) {
        Bytes h(512, 0);
        std::memcpy(h.data(), n.data(), std::min<std::size_t>(n.size(), 99));
        std::memcpy(h.data() + 100, "0000644", 7);
        const std::string osz = std::format("{:011o}", sz);
        std::memcpy(h.data() + 124, osz.data(), 11);
        h[156] = static_cast<std::uint8_t>(kind);
        std::memcpy(h.data() + 257, "ustar", 5);
        std::memset(h.data() + 148, ' ', 8);
        unsigned sum = 0;
        for (const auto c : h)
            sum += c;
        const std::string cs = std::format("{:06o}", sum);
        std::memcpy(h.data() + 148, cs.data(), 6);
        h[154] = 0;
        t.insert(t.end(), h.begin(), h.end());
        t.insert(t.end(), p.begin(), p.end());
        t.resize((t.size() + 511) / 512 * 512, 0);
    };
    add("PaxHeader/item", 'x', rec.size(), as_bytes(rec));
    add(name, '0', 0, data);
    t.resize(t.size() + 1024, 0);
    return t;
}

Bytes iso9660_of(const Bytes& data) {
    const std::uint32_t secs = static_cast<std::uint32_t>((data.size() + 2047) / 2048);
    Bytes iso((19 + secs) * 2048, 0);
    iso[0x8000] = 0x01;
    std::memcpy(iso.data() + 0x8001, "CD001\x01", 6);
    Bytes bs;
    put_both16(bs, 2048);
    std::memcpy(iso.data() + 0x8000 + 128, bs.data(), 4);
    auto write_rec = [&](std::size_t at, std::uint32_t lba, std::uint32_t len, std::uint8_t flags,
                         std::string_view name) {
        const auto rlen = static_cast<std::uint8_t>((33 + name.size() + 1) & ~1u);
        iso[at] = rlen;
        Bytes pair;
        put_both32(pair, lba);
        put_both32(pair, len);
        std::memcpy(iso.data() + at + 2, pair.data(), 16);
        iso[at + 25] = flags;
        iso[at + 32] = static_cast<std::uint8_t>(name.size());
        std::memcpy(iso.data() + at + 33, name.data(), name.size());
        return rlen;
    };
    write_rec(0x8000 + 156, 18, 2048, 0x02, std::string_view("\0", 1));
    iso[0x8800] = 0xFF;
    std::memcpy(iso.data() + 0x8801, "CD001\x01", 6);
    std::size_t dp = 18 * 2048;
    dp += write_rec(dp, 18, 2048, 0x02, std::string_view("\0", 1));
    write_rec(dp, 19, static_cast<std::uint32_t>(data.size()), 0x00, "ITEM.BIN;1");
    std::memcpy(iso.data() + 19 * 2048, data.data(), data.size());
    return iso;
}

Bytes pak_of(const std::string& name, const Bytes& data) {
    Bytes pak{'P', 'A', 'C', 'K'};
    const std::uint32_t dir_off = static_cast<std::uint32_t>(12 + data.size());
    put_le32(pak, dir_off);
    put_le32(pak, 64);
    pak.insert(pak.end(), data.begin(), data.end());
    Bytes entry(64, 0);
    std::memcpy(entry.data(), name.data(), std::min<std::size_t>(name.size(), 55));
    const std::uint32_t off = 12, sz = static_cast<std::uint32_t>(data.size());
    std::memcpy(entry.data() + 56, &off, 4);
    std::memcpy(entry.data() + 60, &sz, 4);
    pak.insert(pak.end(), entry.begin(), entry.end());
    return pak;
}

Bytes wad_of(const std::string& lump_name, const Bytes& data) {
    Bytes wad{'P', 'W', 'A', 'D'};
    put_le32(wad, 1);
    put_le32(wad, static_cast<std::uint32_t>(12 + data.size()));
    wad.insert(wad.end(), data.begin(), data.end());
    put_le32(wad, 12);
    put_le32(wad, static_cast<std::uint32_t>(data.size()));
    Bytes nm(8, 0);
    std::memcpy(nm.data(), lump_name.data(), std::min<std::size_t>(lump_name.size(), 8));
    wad.insert(wad.end(), nm.begin(), nm.end());
    return wad;
}

Bytes pck_of(std::uint32_t ver, const std::string& path, const Bytes& data) {
    Bytes pck{'G', 'D', 'P', 'C'};
    put_le32(pck, ver);
    put_le32(pck, 4);
    put_le32(pck, 2);
    put_le32(pck, 0);
    if (ver >= 2) {
        put_le32(pck, 0); // flags
        put_le64(pck, 0); // file_base (patched below)
    }
    pck.resize(pck.size() + 64, 0); // reserved
    put_le32(pck, 1);               // file count
    const std::uint32_t plen = static_cast<std::uint32_t>((path.size() + 3) & ~std::size_t{3});
    put_le32(pck, plen);
    pck.insert(pck.end(), path.begin(), path.end());
    pck.resize(pck.size() + (plen - path.size()), 0);
    const std::size_t off_pos = pck.size();
    put_le64(pck, 0);
    put_le64(pck, data.size());
    pck.resize(pck.size() + 16, 0); // md5
    if (ver >= 2)
        put_le32(pck, 0); // entry flags
    const std::uint64_t data_off = pck.size();
    if (ver >= 2) {
        for (int i = 0; i < 8; ++i)
            pck[24 + i] = static_cast<std::uint8_t>(data_off >> (8 * i));
    } else {
        for (int i = 0; i < 8; ++i)
            pck[off_pos + i] = static_cast<std::uint8_t>(data_off >> (8 * i));
    }
    pck.insert(pck.end(), data.begin(), data.end());
    return pck;
}

Bytes rpm_of(const Bytes& payload) {
    Bytes rpm(96, 0);
    rpm[0] = 0xED;
    rpm[1] = 0xAB;
    rpm[2] = 0xEE;
    rpm[3] = 0xDB;
    rpm[4] = 3; // major
    rpm[5] = 0; // minor
    auto append_hdr = [&](std::size_t pad_mod) {
        rpm.insert(rpm.end(), {0x8E, 0xAD, 0xE8, 0x01, 0, 0, 0, 0});
        put_be32(rpm, 0); // 0 index entries
        put_be32(rpm, 0); // 0 store bytes
        if (pad_mod > 1 && (rpm.size() % pad_mod) != 0)
            rpm.resize(((rpm.size() + pad_mod - 1) / pad_mod) * pad_mod, 0);
    };
    append_hdr(8); // signature header (8-byte padded)
    append_hdr(1); // main header
    rpm.insert(rpm.end(), payload.begin(), payload.end());
    return rpm;
}

// Streams the transforms recognise: DEFLATE containers written by the pinned
// zlib, the JPEG of the jpeg-brunsli known-answer vector, containers that
// hold it (container-split; nested in gzip for deflate-rebuild), x86
// branches (the bcj2-x86 known-answer input), PNG image data (png-unfilter:
// one image it stores as JPEG-LS, one it codes with the median predictor),
// bzip2 streams (bzip2-rebuild), WAVE and AIFF files (wav-flac, wav-takx), and the known-answer
// inputs of gif-rebuild, base64-split, and column-split.
std::vector<std::pair<std::string, Bytes>> transform_samples() {
    std::vector<std::pair<std::string, Bytes>> v;
    const Bytes plain = engine::selftest_plaintext();
    if (auto gz = engine::deflate_rebuild_kat_input())
        v.emplace_back("gzip", std::move(*gz));
    if (auto body = transforms::pinned_deflate(plain, 9, 8, 15, 0)) {
        Bytes z{0x78, 0xDA};
        z.insert(z.end(), body->begin(), body->end());
        put_be32(z, adler32(plain));
        const std::string_view prefix = "prefix bytes before a zlib stream ";
        Bytes embedded(prefix.begin(), prefix.end());
        embedded.insert(embedded.end(), z.begin(), z.end());
        embedded.insert(embedded.end(), 40, 0x20);
        v.emplace_back("zlib", std::move(embedded));
    }
    if (auto body = transforms::pinned_deflate(plain, 6, 8, 15, 0)) {
        Bytes zip{0x50, 0x4B, 0x03, 0x04, 20, 0, 0, 0, 8, 0, 0, 0, 0x21, 0x00};
        put_le32(zip, 0); // crc (not checked by the parser)
        put_le32(zip, static_cast<std::uint32_t>(body->size()));
        put_le32(zip, static_cast<std::uint32_t>(plain.size()));
        zip.insert(zip.end(), {5, 0, 0, 0, 'a', '.', 't', 'x', 't'});
        zip.insert(zip.end(), body->begin(), body->end());
        zip.insert(zip.end(), {0x50, 0x4B, 0x05, 0x06});
        zip.insert(zip.end(), 18, 0);
        v.emplace_back("zip", std::move(zip));
    }
    Bytes png_file;
    if (auto body = transforms::pinned_deflate(plain, 6, 8, 15, 1)) {
        Bytes z{0x78, 0x9C};
        z.insert(z.end(), body->begin(), body->end());
        put_be32(z, adler32(plain));
        Bytes png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
        const Bytes ihdr{0, 0, 0, 64, 0, 0, 0, 64, 8, 0, 0, 0, 0};
        append_png_chunk(png, "IHDR", ihdr);
        const std::size_t half = z.size() / 2;
        append_png_chunk(png, "IDAT", ByteSpan(z).first(half));
        append_png_chunk(png, "IDAT", ByteSpan(z).subspan(half));
        append_png_chunk(png, "IEND", {});
        png_file = png;
        v.emplace_back("png", std::move(png));
    }
    if (auto jpg = engine::transform_known_answer_input("jpeg-brunsli")) {
        const Bytes tar = tar_of({{"photo.jpg", *jpg}, {"notes.txt", plain}});
        v.emplace_back("tar", tar);
        if (auto gz = gzip_of(tar))
            v.emplace_back("tar-gz", std::move(*gz));
        v.emplace_back("zip-stored", stored_zip_of("photo.jpg", *jpg));
        v.emplace_back("jpeg", std::move(*jpg));
    }
    if (auto jj = engine::transform_known_answer_input("jpeg-jxl"))
        v.emplace_back("jpeg-jxl-in", std::move(*jj));
    v.emplace_back("x86", engine::bcj2_kat_input());
    v.emplace_back("png-image", engine::png_unfilter_kat_input());
    v.emplace_back("png-median", engine::png_unfilter_median_input());
    if (auto bz = engine::bzip2_rebuild_kat_input())
        v.emplace_back("bzip2", std::move(*bz));
    v.emplace_back("wav-audio", engine::wav_flac_kat_input());
    if (auto zs = engine::zstd_rebuild_kat_input())
        v.emplace_back("zstd", std::move(*zs));
    if (auto lz = engine::lz4_rebuild_kat_input())
        v.emplace_back("lz4", std::move(*lz));
    if (auto xz = engine::xz_rebuild_kat_input())
        v.emplace_back("xz", std::move(*xz));
    if (auto br = engine::brotli_rebuild_kat_input())
        v.emplace_back("brotli", std::move(*br));
    if (auto sn = engine::snappy_rebuild_kat_input())
        v.emplace_back("snappy", std::move(*sn));
    if (auto lm = engine::lzma_rebuild_kat_input())
        v.emplace_back("lzip", std::move(*lm));
    v.emplace_back("bmp-raster", engine::image_filter_kat_input());
    v.emplace_back("tga-rgba", engine::image_filter_v2_kat_input());
    v.emplace_back("aiff-audio", engine::wav_flac_aiff_kat_input());
    if (auto gif = engine::transform_known_answer_input("gif-rebuild"))
        v.emplace_back("gif", std::move(*gif));
    if (auto b64 = engine::transform_known_answer_input("base64-split"))
        v.emplace_back("base64", std::move(*b64));
    v.emplace_back("table", engine::column_split_kat_table());
    v.emplace_back("json-lines", engine::column_split_kat_json());
    if (auto wp = engine::webp_rebuild_kat_input())
        v.emplace_back("webp", std::move(*wp));
    if (auto jx = engine::jxl_rebuild_kat_input())
        v.emplace_back("jxl", std::move(*jx));

    // Additional container-split seeds: ZIP64, PAX TAR, SVR4 CPIO, ISO 9660,
    // Quake PAK, Doom WAD, Godot PCK v1/v2, ar, .deb, and RPM v3/v4.
    const Bytes payload(1024, 'P');
    v.emplace_back("zip64", zip64_of("item.bin", payload));
    v.emplace_back("pax-tar", pax_tar_of("item.bin", payload));
    v.emplace_back("cpio", cpio_of("usr/item.bin", payload));
    v.emplace_back("iso9660", iso9660_of(payload));
    v.emplace_back("quake-pak", pak_of("maps/e1m1.bsp", payload));
    v.emplace_back("doom-wad", wad_of("E1M1", payload));
    v.emplace_back("godot-pck1", pck_of(1, "res://asset.bin", payload));
    v.emplace_back("godot-pck2", pck_of(2, "res://asset.bin", payload));
    v.emplace_back("ar-lib", ar_of({{"obj1.o", payload}, {"obj2.o", plain}}));
    const Bytes deb_ver{'2', '.', '0', '\n'};
    v.emplace_back("deb", ar_of({{"debian-binary", deb_ver}, {"data.tar", tar_of({{"a.bin", payload}})}}));
    if (auto gz = gzip_of(cpio_of("usr/bin/a", payload)))
        v.emplace_back("rpm", rpm_of(*gz));

    // A PDF with a JPEG and an OLE/CFB v3 file with a PNG.
    auto make_ole_v3 = [](ByteSpan stream) {
        const std::uint32_t data_secs = static_cast<std::uint32_t>((stream.size() + 511) / 512);
        const std::uint32_t total_secs = 2 + data_secs;
        Bytes b((1 + total_secs) * 512, 0);
        auto w16 = [&](std::size_t at, std::uint16_t val) {
            b[at] = static_cast<std::uint8_t>(val);
            b[at + 1] = static_cast<std::uint8_t>(val >> 8);
        };
        auto w32 = [&](std::size_t at, std::uint32_t val) {
            for (int i = 0; i < 4; ++i)
                b[at + i] = static_cast<std::uint8_t>(val >> (8 * i));
        };
        static constexpr std::uint8_t kSig[8] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
        std::memcpy(b.data(), kSig, 8);
        w16(24, 0x003E);
        w16(26, 3);
        w16(28, 0xFFFE);
        w16(30, 9);
        w16(32, 6);
        w32(44, 1);          // num_fat
        w32(48, 1);          // first_dir
        w32(56, 4096);       // mini_cutoff
        w32(60, 0xFFFFFFFE); // first_mini_fat
        w32(68, 0xFFFFFFFE); // first_difat
        w32(72, 0);          // num_difat
        for (std::size_t i = 0; i < 109; ++i)
            w32(76 + i * 4, i == 0 ? 0u : 0xFFFFFFFFu);
        for (std::size_t i = 0; i < 128; ++i)
            w32(512 + i * 4, 0xFFFFFFFFu);
        w32(512 + 0, 0xFFFFFFFD); // FAT sector
        w32(512 + 4, 0xFFFFFFFE); // Dir sector
        for (std::uint32_t i = 0; i < data_secs; ++i)
            w32(512 + (2 + i) * 4, (i + 1 == data_secs) ? 0xFFFFFFFEu : (3 + i));
        b[1024 + 66] = 5; // Root Entry
        const std::size_t e1 = 1024 + 128;
        static constexpr std::uint8_t kName[10] = {'D', 0, 'a', 0, 't', 0, 'a', 0, 0, 0};
        std::memcpy(b.data() + e1, kName, sizeof(kName));
        w16(e1 + 64, 10);
        b[e1 + 66] = 2; // stream object
        w32(e1 + 116, 2);
        w32(e1 + 120, static_cast<std::uint32_t>(stream.size()));
        std::memcpy(b.data() + 3 * 512, stream.data(), stream.size());
        return b;
    };
    if (auto jpg = engine::transform_known_answer_input("jpeg-brunsli")) {
        const std::string hdr = "%PDF-1.4\n1 0 obj << /Filter /DCTDecode /Length " +
                                std::to_string(jpg->size()) + " >>\nstream\n";
        const std::string ftr = "\nendstream\nendobj\n%%EOF\n";
        Bytes pdf(hdr.begin(), hdr.end());
        pdf.insert(pdf.end(), jpg->begin(), jpg->end());
        pdf.insert(pdf.end(), ftr.begin(), ftr.end());
        v.emplace_back("pdf-jpeg", std::move(pdf));
    }
    if (!png_file.empty()) {
        Bytes ole_stream(64, 0x00u);
        ole_stream.insert(ole_stream.end(), png_file.begin(), png_file.end());
        if (ole_stream.size() < 4096)
            ole_stream.resize(4096, 0);
        v.emplace_back("ole-cfb", make_ole_v3(ole_stream));
    }

    // Multi-stream rebuilder seeds (concatenated frames/streams).
    auto concat2 = [](const Result<Bytes>& s) -> std::optional<Bytes> {
        if (!s)
            return std::nullopt;
        Bytes d = *s;
        d.insert(d.end(), s->begin(), s->end());
        return d;
    };
    if (auto bz2 = concat2(engine::bzip2_rebuild_kat_input()))
        v.emplace_back("bzip2-multi", std::move(*bz2));
    if (auto zs2 = concat2(engine::zstd_rebuild_kat_input()))
        v.emplace_back("zstd-multi", std::move(*zs2));
    if (auto lz2 = concat2(engine::lz4_rebuild_kat_input()))
        v.emplace_back("lz4-multi", std::move(*lz2));
    if (auto xz2 = concat2(engine::xz_rebuild_kat_input()))
        v.emplace_back("xz-multi", std::move(*xz2));
    if (auto sn2 = concat2(engine::snappy_rebuild_kat_input()))
        v.emplace_back("snappy-multi", std::move(*sn2));
    return v;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: packer_fuzz_seedgen <output-dir>\n");
        return 2;
    }
    const stdfs::path out = argv[1];
    std::error_code ec;
    // Emptied first, so seeds an earlier version wrote elsewhere do not stay.
    for (const char* d :
         {"index", "archive", "profile", "codec", "identify", "identify-signatures", "transform", "extract",
          "salvage", "recovery", "repair", "update", "repack", "cli", "gui_files"}) {
        stdfs::remove_all(out / d, ec);
        stdfs::create_directories(out / d, ec);
    }

    struct Spec {
        const char* name;
        std::vector<std::string> contents;
        bool dirs, shared, redundant;
    };
    const Spec specs[] = {
        {"empty", {}, false, false, true},
        {"one", {"hello, world\n"}, false, false, true},
        {"several", {"alpha", "", std::string(300, 'x'), "omega omega omega"}, true, true, true},
        {"noredundant", {"abc", "defgh"}, true, false, false},
    };
    for (const auto& s : specs) {
        const stdfs::path a = out / "archive" / (std::string(s.name) + ".pkra");
        if (auto st = make_archive(a, s.contents, s.dirs, s.shared, s.redundant); !st) {
            std::fprintf(stderr, "seed %s: %s\n", s.name, st.error().message.c_str());
            ++failures;
            continue;
        }
        Bytes bytes;
        if (!fs::read_whole_file(a, bytes, 1u << 20)) {
            ++failures;
            continue;
        }
        const auto t = decode_trailer(ByteSpan(bytes).last(kTrailerSize));
        if (!t) {
            ++failures;
            continue;
        }
        const ByteSpan rec = ByteSpan(bytes).subspan(static_cast<std::size_t>(t->primary_index_offset),
                                                     static_cast<std::size_t>(t->index_record_size));
        const auto hdr = decode_header(ByteSpan(bytes).first(kHeaderSize));
        auto idx = hdr ? decode_index_record(rec, uuid_seed(hdr->uuid), 1u << 24)
                       : Result<Index>(std::unexpected(hdr.error()));
        if (!idx) {
            ++failures;
            continue;
        }
        put(out / "index" / (std::string(s.name) + ".body"), encode_index_body(*idx));
        // Record re-encoded with seed 0, which the index fuzz target uses.
        if (auto r0 = encode_index_record(*idx, 0))
            put(out / "index" / (std::string(s.name) + ".record"), *r0);
        put(out / "index" / (std::string(s.name) + ".header"), ByteSpan(bytes).first(kHeaderSize));
        put(out / "index" / (std::string(s.name) + ".trailer"), ByteSpan(bytes).last(kTrailerSize));
    }
    for (const auto& s : {specs[1], specs[2]}) {
        const stdfs::path a = out / "archive" / ("encrypted-" + std::string(s.name) + ".pkra");
        if (auto st =
                make_archive(a, s.contents, s.dirs, s.shared, s.redundant, {{&codecs::store(), {}}}, true);
            !st) {
            std::fprintf(stderr, "seed encrypted-%s: %s\n", s.name, st.error().message.c_str());
            ++failures;
        }
    }
    // Codec payloads (decode and round-trip inputs) and one archive per codec,
    // all with default parameters.
    std::string sample;
    for (int i = 0; i < 300; ++i)
        sample += "codec seed line " + std::to_string(i * 7919 % 1000) + "\n";
    for (int i = 0; i < 256; ++i)
        sample += static_cast<char>(i);
    const ByteSpan sample_bytes = as_bytes(sample);
    const auto& codec_list = fuzz::codec_list();
    for (std::size_t i = 0; i < codec_list.size(); ++i) {
        const MethodEntry& e = *codec_list[i];
        const std::string key(e.info.key);
        const ParamValues def = default_params(e.info);
        for (const ByteSpan data : {ByteSpan{}, sample_bytes}) {
            auto enc = e.block->encode(data, def, {});
            if (!enc) {
                std::fprintf(stderr, "seed codec %s: %s\n", key.c_str(), enc.error().message.c_str());
                ++failures;
                continue;
            }
            const std::string tag = data.empty() ? "empty" : "sample";
            put(out / "codec" / (key + "-" + tag + ".decode"),
                fuzz::make_codec_input(i, false, static_cast<std::uint32_t>(data.size()), def, *enc));
        }
        put(out / "codec" / (key + ".roundtrip"), fuzz::make_codec_input(i, true, 0, def, sample_bytes));
        // A filter is stored behind the store codec (the last stage is a codec).
        std::vector<StageSpec> stages{{e.block, def}};
        if (e.info.kind == MethodKind::filter)
            stages.push_back({&codecs::store(), {}});
        if (auto st = make_archive(out / "archive" / ("codec-" + key + ".pkra"), {"alpha", sample}, false,
                                   false, true, stages);
            !st) {
            std::fprintf(stderr, "seed archive codec-%s: %s\n", key.c_str(), st.error().message.c_str());
            ++failures;
        }
    }
    // Kanzi's transforms for each kind of content at each level that has some (version 2), which the default
    // parameters do not have.
    const auto kanzi = std::ranges::find(codec_list, std::string_view("kanzi"),
                                         [](const MethodEntry* e) { return e->info.key; });
    if (kanzi != codec_list.end()) {
        const MethodInfo& info = (*kanzi)->info;
        const BlockMethod& codec = *(*kanzi)->block;
        const auto index = static_cast<std::size_t>(kanzi - codec_list.begin());
        const std::size_t content = *param_index(info, "content");
        const std::int64_t general = *info.params[content].general;
        for (std::int64_t level = 1; level <= 7; ++level) {
            ParamValues p = default_params(info);
            p[*param_index(info, "level")] = level;
            p[content] = general;
            const auto plain = codec.encode(sample_bytes, p, {});
            for (std::int64_t v = general + 1; v <= info.params[content].max; ++v) {
                p[content] = v;
                const auto enc = codec.encode(sample_bytes, p, {});
                if (plain && enc && *enc == *plain)
                    continue;
                const std::string name =
                    "kanzi-content-" + std::to_string(v) + "-level-" + std::to_string(level);
                const auto st = make_archive(out / "archive" / ("codec-" + name + ".pkra"), {"alpha", sample},
                                             false, false, true, {{&codec, p}});
                if (!enc || !st) {
                    std::fprintf(stderr, "seed codec %s: %s\n", name.c_str(),
                                 (enc ? st.error() : enc.error()).message.c_str());
                    ++failures;
                    continue;
                }
                put(out / "codec" / (name + ".decode"),
                    fuzz::make_codec_input(index, false, static_cast<std::uint32_t>(sample.size()), p, *enc));
                put(out / "codec" / (name + ".roundtrip"),
                    fuzz::make_codec_input(index, true, 0, p, sample_bytes));
            }
        }
    }
    // Methods that an update of the archive with Maximum would keep (see fuzz_repack.cpp).
    const auto maximum = engine::make_optimizer_config(*config::find_builtin("Maximum"), true,
                                                       std::chrono::steady_clock::now());
    const auto* delta = Registry::instance().find("delta");
    for (const auto& c : maximum.candidates)
        for (const bool filtered : {false, true}) {
            std::vector<StageSpec> stages;
            if (filtered)
                stages.push_back({delta->block, default_params(delta->info)});
            stages.push_back({c.method->block, c.params});
            const std::string name =
                "maximum-" + std::string(c.method->info.key) + (filtered ? "-delta" : "") + ".pkra";
            if (auto st = make_archive(out / "archive" / name, {"alpha", sample}, false, false, true, stages);
                !st) {
                std::fprintf(stderr, "seed archive %s: %s\n", name.c_str(), st.error().message.c_str());
                ++failures;
            }
        }
    int n = 0;
    for (const auto& p : config::builtin_profiles()) {
        const std::string j = config::profile_to_json(p);
        put(out / "profile" / ("builtin" + std::to_string(n++) + ".json"), as_bytes(j));
    }
    const std::string settings = config::settings_to_json(config::Settings{});
    put(out / "profile" / "settings.json", as_bytes(settings));
    const std::string layout =
        std::string(config::kLayoutHeader) +
        "\n[Window][Archive]\nPos=8,8\nSize=300,200\nDockId=0x00000002,0\n\n"
        "[Docking][Data]\nDockSpace ID=0x1 Window=0x2 Pos=0,19 Size=1280,800 Split=X\n";
    put(out / "profile" / "layout.ini", as_bytes(layout));
    const std::string example = R"({"schema_version":1,"profile_name":"Maximum Compression - Bounded",
"optimization":{"objective":"minimize_archive_size","time_budget_seconds":7200,"hard_time_limit":false,
"target_archive_ratio":0.55,"target_is_best_effort":true},"resources":{"max_memory_mib":8192,"max_threads":8,
"max_temp_storage_mib":32768},"codecs":{"zstd":{"enabled":true,"level":19},"lzma2":{"enabled":true,"level":9},
"brotli":{"enabled":true,"quality":11},"lz4":{"enabled":false}},"transforms":{"preflate":true,"byte_shuffle":true},
"deduplication":{"enabled":true,"chunking":"fastcdc","similarity_detection":true},
"verification":{"post_write_archive_verification":true},"format_rules":[{"pattern":"*.jpg","action":"store"}]})";
    put(out / "profile" / "section29.json", as_bytes(example));
    {
        config::Profile content_prof = *config::find_builtin("Balanced");
        content_prof.name = "Content Fidelity";
        content_prof.optimization.fidelity = config::Fidelity::content;
        put(out / "profile" / "fidelity-content.json", as_bytes(config::profile_to_json(content_prof)));
    }
    // identify: byte 0 selects the file name in fuzz_identify, the rest is the head.
    std::uint8_t sel = 0;
    for (const auto& s : fuzz::identify_samples()) {
        Bytes in{sel++};
        in.insert(in.end(), s.bytes.begin(), s.bytes.end());
        put(out / "identify" / (s.name + ".seed"), in);
    }
    // One seed per content signature (D-0073): its clauses over zero bytes.
    // A directory of their own, replayed with fewer mutations each.
    std::size_t sig_index = 0;
    for (const auto& s : analysis::signatures()) {
        Bytes in{sel++};
        const Bytes head = analysis::apply_pattern(Bytes(64, 0), s.pattern);
        in.insert(in.end(), head.begin(), head.end());
        put(out / "identify-signatures" / std::format("sig-{:04}-{}.seed", sig_index++, s.key), in);
    }
    // transform: forward inputs for the parsers, and inverse inputs from
    // their outputs; one archive with a derived stream per transform.
    const auto samples = transform_samples();
    if (samples.size() < 40) {
        std::fprintf(stderr, "seed transform: only %zu samples generated (expected >= 40)\n", samples.size());
        ++failures;
    }
    const auto& transform_list = fuzz::transform_list();
    for (std::size_t i = 0; i < transform_list.size(); ++i) {
        const MethodEntry& e = *transform_list[i];
        const std::string key(e.info.key);
        const std::string plain_text = sample;
        put(out / "transform" / (key + "-text.forward"), fuzz::make_forward_input(i, as_bytes(plain_text)));
        put(out / "transform" / (key + "-empty.inverse"), fuzz::make_inverse_input(i, 0, {}, {}));
        for (const auto& [name, data] : samples) {
            const Bytes hint = !fuzz::hint_bytes(e)   ? Bytes{}
                               : name == "png-median" ? engine::png_unfilter_median_header()
                                                      : engine::png_unfilter_kat_header();
            TransformContext tc;
            tc.hint = hint;
            auto fwd = e.transform->forward(data, tc);
            if (!fwd || !*fwd)
                continue;
            put(out / "transform" / (key + "-" + name + ".forward"), fuzz::make_forward_input(i, data, hint));
            put(out / "transform" / (key + "-" + name + ".inverse"),
                fuzz::make_inverse_input(i, static_cast<std::uint32_t>(data.size()), (*fwd)->params,
                                         (*fwd)->parts));
        }
    }
    put(out / "transform" / "png-reencode-text.forward",
        fuzz::make_forward_input(transform_list.size(), as_bytes(sample)));
    put(out / "transform" / "gzip-reencode-text.forward",
        fuzz::make_forward_input(transform_list.size() + 1, as_bytes(sample)));
    put(out / "transform" / "zstd-reencode-text.forward",
        fuzz::make_forward_input(transform_list.size() + 2, as_bytes(sample)));
    put(out / "transform" / "bzip2-reencode-text.forward",
        fuzz::make_forward_input(transform_list.size() + 3, as_bytes(sample)));
    put(out / "transform" / "xz-reencode-text.forward",
        fuzz::make_forward_input(transform_list.size() + 4, as_bytes(sample)));
    put(out / "transform" / "zip-reencode-text.forward",
        fuzz::make_forward_input(transform_list.size() + 5, as_bytes(sample)));
    put(out / "transform" / "webp-reencode-text.forward",
        fuzz::make_forward_input(transform_list.size() + 6, as_bytes(sample)));
    put(out / "transform" / "jxl-reencode-text.forward",
        fuzz::make_forward_input(transform_list.size() + 7, as_bytes(sample)));
    bool reencoded_png = false, reencoded_webp = false, reencoded_jxl = false;
    for (const auto& [name, data] : samples) {
        if (name == "png") {
            put(out / "transform" / ("png-reencode-" + name + ".forward"),
                fuzz::make_forward_input(transform_list.size(), data));
            if (transforms::png_reencode(data, fuzz::kMaxExpected))
                reencoded_png = true;
        } else if (name == "gzip" || name == "tar-gz") {
            put(out / "transform" / ("gzip-reencode-" + name + ".forward"),
                fuzz::make_forward_input(transform_list.size() + 1, data));
        } else if (name == "zstd") {
            put(out / "transform" / ("zstd-reencode-" + name + ".forward"),
                fuzz::make_forward_input(transform_list.size() + 2, data));
        } else if (name == "bzip2") {
            put(out / "transform" / ("bzip2-reencode-" + name + ".forward"),
                fuzz::make_forward_input(transform_list.size() + 3, data));
        } else if (name == "xz") {
            put(out / "transform" / ("xz-reencode-" + name + ".forward"),
                fuzz::make_forward_input(transform_list.size() + 4, data));
        } else if (name == "zip" || name == "zip-stored") {
            put(out / "transform" / ("zip-reencode-" + name + ".forward"),
                fuzz::make_forward_input(transform_list.size() + 5, data));
        } else if (name == "webp") {
            put(out / "transform" / ("webp-reencode-" + name + ".forward"),
                fuzz::make_forward_input(transform_list.size() + 6, data));
            if (transforms::webp_reencode(data, fuzz::kMaxExpected))
                reencoded_webp = true;
        } else if (name == "jxl") {
            put(out / "transform" / ("jxl-reencode-" + name + ".forward"),
                fuzz::make_forward_input(transform_list.size() + 7, data));
            if (transforms::jxl_reencode(data, fuzz::kMaxExpected))
                reencoded_jxl = true;
        }
    }
    bool reencoded_gz = false, reencoded_zst = false, reencoded_bz2 = false, reencoded_xz = false,
         reencoded_zip = false;
    {
        const Bytes plain = engine::selftest_plaintext();
        if (auto body = transforms::pinned_deflate(plain, 9, 8, 15, 0)) {
            Bytes g{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 2, 255};
            g.insert(g.end(), body->begin(), body->end());
            put_le32(g, crc32_ieee(plain));
            put_le32(g, static_cast<std::uint32_t>(plain.size()));
            put(out / "transform" / "gzip-reencode-level9.forward",
                fuzz::make_forward_input(transform_list.size() + 1, g));
            if (transforms::gzip_reencode(g, fuzz::kMaxExpected))
                reencoded_gz = true;

            const Bytes z = zip_of("a.txt", plain, *body, 8);
            put(out / "transform" / "zip-reencode-level9.forward",
                fuzz::make_forward_input(transform_list.size() + 5, z));
            if (transforms::zip_reencode(z, fuzz::kMaxExpected))
                reencoded_zip = true;
        }
        if (auto f = transforms::pinned_zstd_frame(plain, 9, true, true, true)) {
            put(out / "transform" / "zstd-reencode-level9.forward",
                fuzz::make_forward_input(transform_list.size() + 2, *f));
            if (transforms::zstd_reencode(*f, fuzz::kMaxExpected))
                reencoded_zst = true;
        }
        if (const MethodEntry* b = Registry::instance().find("bzip2"); b && b->block) {
            if (auto bz = b->block->encode(plain, {1, 0}, {})) {
                put(out / "transform" / "bzip2-reencode-bs1.forward",
                    fuzz::make_forward_input(transform_list.size() + 3, *bz));
                if (transforms::bzip2_reencode(*bz, fuzz::kMaxExpected))
                    reencoded_bz2 = true;
            }
        }
        if (auto xs = transforms::pinned_xz_stream(plain, 1, false, 4)) {
            put(out / "transform" / "xz-reencode-preset1.forward",
                fuzz::make_forward_input(transform_list.size() + 4, *xs));
            if (transforms::xz_reencode(*xs, fuzz::kMaxExpected))
                reencoded_xz = true;
        }
    }
    if (!reencoded_png || !reencoded_gz || !reencoded_zst || !reencoded_bz2 || !reencoded_xz ||
        !reencoded_zip || !reencoded_webp || !reencoded_jxl) {
        std::fprintf(
            stderr, "seed transform: content-fidelity reencode did not apply (%d/%d/%d/%d/%d/%d/%d/%d)\n",
            reencoded_png ? 1 : 0, reencoded_gz ? 1 : 0, reencoded_zst ? 1 : 0, reencoded_bz2 ? 1 : 0,
            reencoded_xz ? 1 : 0, reencoded_zip ? 1 : 0, reencoded_webp ? 1 : 0, reencoded_jxl ? 1 : 0);
        ++failures;
    }
    const std::pair<std::string_view, std::string_view> derived[] = {
        {"deflate-rebuild", "gzip"},    {"jpeg-brunsli", "jpeg"},
        {"jpeg-jxl", "jpeg-jxl-in"},    {"bcj2-x86", "x86"},
        {"png-unfilter", "png-image"},  {"bzip2-rebuild", "bzip2"},
        {"wav-flac", "wav-audio"},      {"zstd-rebuild", "zstd"},
        {"lz4-rebuild", "lz4"},         {"xz-rebuild", "xz"},
        {"brotli-rebuild", "brotli"},   {"snappy-rebuild", "snappy"},
        {"lzma-rebuild", "lzip"},       {"image-filter", "tga-rgba"},
        {"webp-rebuild", "webp"},       {"jxl-rebuild", "jxl"},
        {"gif-rebuild", "gif"},         {"base64-split", "base64"},
        {"column-split", "json-lines"}, {"wav-takx", "aiff-audio"}};
    for (const auto& [key, sample_name] : derived)
        for (const auto& [name, data] : samples) {
            if (name != sample_name)
                continue;
            const std::string file = "derived-" + std::string(key) + ".pkra";
            const Bytes hint = key == "png-unfilter" ? engine::png_unfilter_kat_header() : Bytes{};
            if (auto st = make_derived_archive(out / "archive" / file, key, data, hint); !st) {
                std::fprintf(stderr, "seed archive %s: %s\n", file.c_str(), st.error().message.c_str());
                ++failures;
            }
        }
    if (auto st =
            make_derived_archive(out / "archive" / "derived-png-unfilter-median.pkra", "png-unfilter",
                                 engine::png_unfilter_median_input(), engine::png_unfilter_median_header());
        !st) {
        std::fprintf(stderr, "seed archive derived-png-unfilter-median.pkra: %s\n",
                     st.error().message.c_str());
        ++failures;
    }
    for (const char* codec : {"zstd", "lz4", "brotli"}) {
        const std::string file = std::string("dictionary-") + codec + ".pkra";
        if (auto st = make_dictionary_archive(out / "archive" / file, codec, sample); !st) {
            std::fprintf(stderr, "seed archive %s: %s\n", file.c_str(), st.error().message.c_str());
            ++failures;
        }
    }
    // Nested derived streams as create writes them: a tar.gz whose JPEG is
    // reached through deflate-rebuild, container-split, and jpeg-brunsli.
    for (const auto& [name, data] : samples) {
        if (name != "tar-gz")
            continue;
        const stdfs::path in = out / "nested-input";
        stdfs::create_directories(in, ec);
        put(in / "bundle.tar.gz", data);
        engine::CreateOptions o;
        o.inputs = {in / "bundle.tar.gz"};
        o.output = out / "archive" / "derived-nested.pkra";
        o.profile = *config::find_builtin("Balanced");
        o.profile.optimization.transform_guard = false; // too small to pay (D-0061)
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        auto r = engine::create_archive(o, pr);
        std::size_t applied = 0;
        if (r)
            for (const auto& t : r->transforms)
                applied += t.applied ? 1 : 0;
        if (!r || applied != 3) {
            std::fprintf(stderr, "seed archive derived-nested.pkra: %s\n",
                         r ? "expected three nested transforms" : r.error().message.c_str());
            ++failures;
        }
        stdfs::remove_all(in, ec);
    }
    // A delta block as create writes it (D-0036): the second of two similar
    // 80 KiB files coded against the first (zstd alone, with a 64 KiB window
    // that does not reach the first file within the solid block).
    {
        const stdfs::path in = out / "delta-input";
        stdfs::create_directories(in, ec);
        std::string a;
        std::uint64_t x = 88172645463325252ull;
        for (int row = 0; a.size() < (80u << 10); ++row) {
            x ^= x << 13, x ^= x >> 7, x ^= x << 17;
            a += "row " + std::to_string(row) + " key=" + std::to_string(x % 1000000007) + "\n";
        }
        std::string b = a;
        for (std::size_t at = 1000; at < b.size(); at += 3000)
            b[at] = '#';
        put(in / "a.txt", Bytes(a.begin(), a.end()));
        put(in / "b.txt", Bytes(b.begin(), b.end()));
        engine::CreateOptions o;
        o.inputs = {in};
        o.output = out / "archive" / "delta.pkra";
        o.profile = *config::find_builtin("Balanced");
        o.profile.solid.enabled = false;
        o.profile.deduplication.similarity_detection = true;
        (void)config::select_single_codec(o.profile, "zstd");
        o.profile.codecs["zstd"].params["window_log"] = 16;
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        auto r = engine::create_archive(o, pr);
        if (!r || r->deltas.blocks_using != 1) {
            std::fprintf(stderr, "seed archive delta.pkra: %s\n",
                         r ? "expected one delta block reading its base" : r.error().message.c_str());
            ++failures;
        }
        stdfs::remove_all(in, ec);
    }
    // Content-fidelity PNG re-encoding (D-0069): a PNG whose stored-block zlib
    // stream deflate-rebuild cannot reproduce is re-encoded, decomposed, and
    // recorded with optional metadata record 14 (content_origin).
    {
        const Bytes img = engine::png_unfilter_median_input();
        const Bytes ihdr = engine::png_unfilter_median_header();
        const auto len = static_cast<std::uint16_t>(img.size());
        const auto nlen = static_cast<std::uint16_t>(~len);
        Bytes z{0x78,
                0x01,
                0x01,
                static_cast<std::uint8_t>(len & 0xFF),
                static_cast<std::uint8_t>(len >> 8),
                static_cast<std::uint8_t>(nlen & 0xFF),
                static_cast<std::uint8_t>(nlen >> 8)};
        z.insert(z.end(), img.begin(), img.end());
        put_be32(z, adler32(img));
        Bytes png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
        append_png_chunk(png, "IHDR", ihdr);
        append_png_chunk(png, "IDAT", z);
        append_png_chunk(png, "IEND", {});

        const stdfs::path in = out / "fidelity-input";
        stdfs::create_directories(in, ec);
        put(in / "rings.png", png);
        const stdfs::path a = out / "archive" / "content-origin.pkra";
        engine::CreateOptions o;
        o.inputs = {in / "rings.png"};
        o.output = a;
        o.profile = *config::find_builtin("Balanced");
        o.profile.optimization.fidelity = config::Fidelity::content;
        o.profile.optimization.transform_guard = false;
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        auto r = engine::create_archive(o, pr);
        if (!r || r->reencoded_files != 1) {
            std::fprintf(stderr, "seed archive content-origin.pkra: %s\n",
                         r ? "expected one re-encoded PNG file" : r.error().message.c_str());
            ++failures;
        } else {
            Bytes bytes;
            if (!fs::read_whole_file(a, bytes, 1u << 20)) {
                ++failures;
            } else {
                const auto t = decode_trailer(ByteSpan(bytes).last(kTrailerSize));
                const auto hdr = decode_header(ByteSpan(bytes).first(kHeaderSize));
                const auto idx =
                    (t && hdr) ? decode_index_record(ByteSpan(bytes).subspan(
                                                         static_cast<std::size_t>(t->primary_index_offset),
                                                         static_cast<std::size_t>(t->index_record_size)),
                                                     uuid_seed(hdr->uuid), 1u << 24)
                               : Result<Index>(make_error(ErrorCode::corrupt, "bad header/trailer"));
                if (!idx) {
                    ++failures;
                } else {
                    put(out / "index" / "content-origin.body", encode_index_body(*idx));
                    if (auto r0 = encode_index_record(*idx, 0))
                        put(out / "index" / "content-origin.record", *r0);
                }
            }
        }
        stdfs::remove_all(in, ec);
    }

    // extract & salvage: archive seeds prefixed with policy mode bytes, plus a few damaged copies.
    {
        std::vector<stdfs::path> arc_seeds;
        for (const auto& entry : stdfs::directory_iterator(out / "archive", ec))
            if (entry.is_regular_file())
                arc_seeds.push_back(entry.path());
        std::sort(arc_seeds.begin(), arc_seeds.end());
        std::uint8_t mode = 0;
        int damaged_written = 0;
        for (const auto& p : arc_seeds) {
            Bytes bytes;
            if (!fs::read_whole_file(p, bytes, 1u << 20))
                continue;
            Bytes prefixed;
            prefixed.reserve(1 + bytes.size());
            prefixed.push_back(mode);
            prefixed.insert(prefixed.end(), bytes.begin(), bytes.end());
            put(out / "extract" / (p.stem().string() + ".extract"), prefixed);
            put(out / "salvage" / (p.stem().string() + ".salvage"), prefixed);
            if (bytes.size() > 192 && damaged_written < 5) {
                Bytes damaged = prefixed;
                const std::size_t tail = std::min<std::size_t>(bytes.size() - 64, 512);
                std::fill(damaged.end() - static_cast<std::ptrdiff_t>(tail), damaged.end(), std::uint8_t{0});
                put(out / "salvage" / (p.stem().string() + "-damaged.salvage"), damaged);
                ++damaged_written;
            }
            mode = static_cast<std::uint8_t>((mode + 17) & 0x7F);
        }
    }

    // recovery: small archives with a record, whole and damaged. repair: which
    // sectors to damage (fuzz_repair.cpp).
    {
        const stdfs::path in = out / "recovery-input";
        const stdfs::path a = out / "recovery-input.pkra";
        stdfs::create_directories(in, ec);
        Bytes noise(30'000);
        std::uint32_t x = 1;
        for (auto& b : noise)
            b = static_cast<std::uint8_t>((x = x * 1664525u + 1013904223u) >> 24);
        put(in / "noise.bin", noise);
        for (const unsigned percent : {3u, 50u}) {
            engine::CreateOptions o;
            o.inputs = {in};
            o.output = a;
            o.profile = *config::find_builtin("Quick");
            o.deterministic = true;
            o.overwrite = true;
            o.recovery_percent = percent;
            engine::Progress pr;
            Bytes bytes;
            if (!engine::create_archive(o, pr) || !fs::read_whole_file(a, bytes, 1u << 20)) {
                std::fprintf(stderr, "seed recovery %u%% failed\n", percent);
                ++failures;
                continue;
            }
            const std::string name = "p" + std::to_string(percent);
            put(out / "recovery" / (name + ".pkra"), bytes);
            std::fill_n(bytes.begin() + 4096, 4096, std::uint8_t{0});
            put(out / "recovery" / (name + "-damaged.pkra"), bytes);
            bytes.resize(bytes.size() - 100);
            put(out / "recovery" / (name + "-cut.pkra"), bytes);
        }
        stdfs::remove_all(in, ec);
        stdfs::remove(a, ec);
        put(out / "repair" / "whole", Bytes{0, 0});
        put(out / "repair" / "header", Bytes{0, 0, 0, 1});
        put(out / "repair" / "several", Bytes{0, 0, 3, 7, 9, 1, 20, 255, 31, 2, 33, 4});
        put(out / "repair" / "cut", Bytes{0, 16, 5, 1});
    }

    // update: non-deterministic, encrypted, recovery-record, and damaged archives prefixed with mode byte.
    // The folder is called "in" as in the target, where a.txt has other contents, b.bin the same, and old.txt
    // is gone.
    {
        const stdfs::path root = out / "update-input";
        const stdfs::path in = root / "in";
        const stdfs::path a = root / "a.pkra";
        stdfs::create_directories(in, ec);
        Bytes b_bin(256);
        std::iota(b_bin.begin(), b_bin.end(), std::uint8_t{0});
        put(in / "b.bin", b_bin);
        put(in / "a.txt", Bytes{'a', 'l', 'p', 'h', 'a', '\n'});
        put(in / "old.txt", Bytes{'o', 'l', 'd', ' ', 'c', 'o', 'n', 't', 'e', 'n', 't', '\n'});
        const std::string c_txt = fuzz::update_text(true);
        put(in / "c.txt", Bytes(c_txt.begin(), c_txt.end()));
        auto write_seed = [&](const std::string& name, std::uint8_t mode, const Bytes& raw) {
            Bytes b(1 + raw.size(), mode);
            std::copy(raw.begin(), raw.end(), b.begin() + 1);
            put(out / "update" / name, b);
        };
        engine::CreateOptions o;
        o.inputs = {in};
        o.output = a;
        o.profile = *config::find_builtin("Quick");
        o.deterministic = false;
        o.overwrite = true;
        o.threads = 1;
        engine::Progress pr;
        Bytes bytes;
        // Mode 16 repairs the checksums. One index that is stored uncompressed lets mutations of its fields
        // through.
        const auto with_open_index = [&]() -> std::optional<Bytes> {
            const auto rd = archive::ArchiveReader::open(a);
            const std::size_t end = rd ? static_cast<std::size_t>(rd->trailer().primary_index_offset) : 0;
            if (!rd || end >= bytes.size())
                return std::nullopt;
            const Bytes body = archive::encode_index_body(rd->index());
            archive::IndexHeader h;
            h.raw_size = h.stored_size = body.size();
            archive::Trailer tr = rd->trailer();
            tr.secondary_index_offset = 0;
            Bytes bare(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(end));
            for (const Bytes& part : {archive::encode_index_header(h, 0), body, archive::encode_trailer(tr)})
                bare.insert(bare.end(), part.begin(), part.end());
            return bare;
        };
        if (engine::create_archive(o, pr) && fs::read_whole_file(a, bytes, 1u << 20)) {
            write_seed("plain.update", 0, bytes);
            write_seed("check-content.update", 1, bytes);
            write_seed("keep-deleted.update", 2, bytes);
            write_seed("dry-run.update", 4, bytes);
            write_seed("purge.update", 32, bytes);
            write_seed("delete.update", 32 + 2, bytes);
            Bytes damaged = bytes;
            if (damaged.size() > 80)
                damaged[70] ^= 0xFF;
            write_seed("damaged-block.update", 0, damaged);
            if (const auto bare = with_open_index()) {
                write_seed("open-index.update", 16, *bare);
                write_seed("open-index-check-content.update", 17, *bare);
                write_seed("open-index-keep-deleted.update", 18, *bare);
                write_seed("open-index-purge.update", 16 + 32, *bare);
                write_seed("open-index-delete.update", 16 + 32 + 2, *bare);
            } else {
                std::fprintf(stderr, "seed update open index failed\n");
                ++failures;
            }
        } else {
            std::fprintf(stderr, "seed update plain failed\n");
            ++failures;
        }
        o.encryption = archive::EncryptOptions{"fuzz-password", 1, 8192};
        if (engine::create_archive(o, pr) && fs::read_whole_file(a, bytes, 1u << 20)) {
            write_seed("encrypted.update", 8, bytes);
        } else {
            std::fprintf(stderr, "seed update encrypted failed\n");
            ++failures;
        }
        o.encryption.reset();
        o.recovery_percent = 5;
        if (engine::create_archive(o, pr) && fs::read_whole_file(a, bytes, 1u << 20)) {
            write_seed("recovery.update", 0, bytes);
        } else {
            std::fprintf(stderr, "seed update recovery failed\n");
            ++failures;
        }
        // Mode 64: the new c.txt refers to its old version, and a second version reads what the first one
        // left.
        o.recovery_percent = 0;
        o.profile = fuzz::update_profile();
        bool refers = engine::create_archive(o, pr) && fs::read_whole_file(a, bytes, 1u << 20);
        for (int versions = 1; refers && versions <= 2; ++versions) {
            const std::string name = "old-versions-" + std::to_string(versions);
            write_seed(name + ".update", 64, bytes);
            write_seed(name + "-purge.update", 64 + 32, bytes);
            const auto bare = with_open_index();
            refers = bare.has_value();
            if (!bare || versions == 2)
                break;
            write_seed("open-index-" + name + ".update", 64 + 16, *bare);
            const std::string next = c_txt + "a line of the version after it\n";
            put(in / "c.txt", Bytes(next.begin(), next.end()));
            engine::UpdateOptions u;
            u.archive = a;
            u.inputs = {in};
            u.profile = o.profile;
            u.threads = 1;
            refers = engine::update_archive(u, pr) && fs::read_whole_file(a, bytes, 1u << 20);
        }
        if (!refers) {
            std::fprintf(stderr, "seed update old versions failed\n");
            ++failures;
        }
        stdfs::remove_all(root, ec);
    }

    // cli: NUL-separated argv lists exercising commands, flags, --set overrides, and limits.
    {
        auto put_cli = [&](const std::string& name, const std::vector<std::string>& cli_args) {
            Bytes buf;
            for (std::size_t i = 0; i < cli_args.size(); ++i) {
                if (i > 0)
                    buf.push_back(0);
                buf.insert(buf.end(), cli_args[i].begin(), cli_args[i].end());
            }
            put(out / "cli" / (name + ".argv"), buf);
        };
        put_cli("recovery", {"create", "out.pkra", "in", "--recovery", "3%"});
        put_cli("repair", {"repair", "in.pkra", "--output", "out.pkra", "--dry-run"});
        put_cli("update", {"update", "out.pkra", "in", "--profile", "Balanced", "--check-content",
                           "--keep-deleted", "--dry-run", "--recovery", "3%"});
        put_cli("create", {"create", "out.pkra", "in", "--profile", "Balanced", "--set", "solid.block_mib=16",
                           "--deterministic", "--threads", "2"});
        put_cli("extract", {"extract", "a.pkra", "--output", "out", "--existing", "resume", "--names", "map",
                            "--collisions", "rename", "--index-limit", "16", "--chunk-ref-limit", "10000",
                            "--kdf-memory-limit", "64"});
        put_cli("bench", {"bench", "in", "--codec", "zstd:level=3", "--ablate", "deduplication,solid",
                          "--repeat", "2", "--sort", "none"});
        put_cli("rules", {"rules", "a/b.txt", "c.png", "--set", "codecs.zstd.level=9"});
        put_cli("help", {"help", "extract"});
        put_cli("inspect", {"inspect", "a.pkra", "--tree", "--json", "--index-limit", "8"});
    }

    // gui_files: byte 0 selects settings (0), layout (1), language.json (2), history.json (3).
    {
        auto put_gui = [&](const std::string& name, std::uint8_t kind, std::string_view text) {
            Bytes b;
            b.reserve(1 + text.size());
            b.push_back(kind);
            b.insert(b.end(), text.begin(), text.end());
            put(out / "gui_files" / name, b);
        };
        put_gui("settings.seed", 0, settings);
        put_gui("layout.seed", 1, layout);
        put_gui("language.seed", 2,
                R"json({"Create archive":"Archiv erstellen","%d of %d items (%s)":"%d von %d (%s)"})json");
        put_gui(
            "history.seed", 3,
            R"json({"schema_version":1,"jobs":[{"id":1,"kind":"create","state":"done","target":"a.pkra","summary":"ok","exit_code":0}]})json");
    }

    // repack packs with the methods that these archives name.
    stdfs::copy(out / "archive", out / "repack", stdfs::copy_options::recursive, ec);
    if (ec) {
        std::fprintf(stderr, "seeds of repack: %s\n", ec.message().c_str());
        ++failures;
    }

    std::printf("seed corpora written to %s (%d failures)\n", out.string().c_str(), failures);
    return failures == 0 ? 0 : 1;
}
