// Generates the seed corpora for the fuzz targets from the current format
// implementation, so seeds never drift from what the writer produces.
//   packer_fuzz_seedgen <output-dir>
// Creates <output-dir>/{index,archive,profile,codec,identify,identify-signatures,transform}/.
#include "analysis/signatures.hpp"
#include "archive/codec.hpp"
#include "archive/pipeline.hpp"
#include "archive/writer.hpp"
#include "codecs/codecs.hpp"
#include "config/profile.hpp"
#include "config/layout.hpp"
#include "config/settings.hpp"
#include "engine/create.hpp"
#include "engine/selftest.hpp"
#include "filesystem/file.hpp"
#include "transforms/transforms.hpp"

#include "codec_input.hpp"
#include "identify_samples.hpp"
#include "transform_input.hpp"

#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <tuple>

using namespace packer;
using namespace packer::archive;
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
                    bool redundant, std::vector<StageSpec> stages = {{&codecs::store(), {}}}, bool encrypted = false) {
    WriterOptions o;
    o.uuid = std::array<std::uint8_t, 16>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    o.deterministic = !encrypted;
    if (encrypted) o.encryption = EncryptOptions{"fuzz", 1, 8192};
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
        if (!c.empty()) s.chunks = {{x.chunks.size() - 1, 1}};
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
    if (!e || !e->transform) return make_error(ErrorCode::internal, std::string(key) + " is not compiled");
    TransformContext tc;
    tc.hint = hint;
    PACKER_TRY_ASSIGN(const auto fwd, e->transform->forward(original, tc));
    if (!fwd) return make_error(ErrorCode::internal, std::string(key) + " did not apply");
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
    if (!e || !e->block || !e->info.raw_dictionary) return make_error(ErrorCode::internal, "no dictionary codec");
    WriterOptions o;
    o.uuid = std::array<std::uint8_t, 16>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 18};
    o.deterministic = true;
    o.overwrite = true;
    PACKER_TRY_ASSIGN(ArchiveWriter w, ArchiveWriter::create(path, o));
    Index& x = w.index();
    std::string a_text, b_text;
    for (int i = 0; i < 6; ++i) a_text += std::string(text) + " #" + std::to_string(i) + "\n";
    for (int i = 0; i < 6; ++i) b_text += std::to_string(i) + ": " + a_text.substr(0, a_text.size() / 2);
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
        PACKER_TRY_ASSIGN(EncodedBlock eb, encode_block(data, dep ? std::span<const StageSpec>(coded)
                                                                  : std::span<const StageSpec>(store),
                                                        ctx));
        std::vector<std::uint64_t> deps;
        if (dep) deps.push_back(*dep);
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
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void put_be32(Bytes& b, std::uint32_t v) {
    for (int i = 3; i >= 0; --i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

std::uint32_t adler32(ByteSpan d) {
    std::uint32_t a = 1, b = 0;
    for (const std::uint8_t x : d) {
        a = (a + x) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

std::uint32_t crc32_ieee(ByteSpan d) {
    std::uint32_t c = 0xFFFFFFFFu;
    for (const std::uint8_t x : d) {
        c ^= x;
        for (int b = 0; b < 8; ++b) c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
    }
    return ~c;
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
        for (std::size_t i = digits; i-- > 0; v >>= 3) h[at + i] = static_cast<std::uint8_t>('0' + (v & 7));
    };
    Bytes t;
    for (const auto& [name, data] : members) {
        Bytes h(512, 0);
        std::copy(name.begin(), name.end(), h.begin());
        octal(h, 100, 7, 0644);
        octal(h, 124, 11, data.size());
        h[156] = '0';
        std::copy_n("ustar\0" "00", 8, h.begin() + 257);
        std::fill(h.begin() + 148, h.begin() + 156, std::uint8_t{' '});
        std::uint32_t sum = 0;
        for (const std::uint8_t c : h) sum += c;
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
    if (!body) return std::nullopt;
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
        if (!local) h.insert(h.end(), {20, 0});
        h.insert(h.end(), {20, 0, 0, 0, static_cast<std::uint8_t>(method), static_cast<std::uint8_t>(method >> 8), 0, 0,
                           0x21, 0});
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

Bytes stored_zip_of(const std::string& name, const Bytes& data) { return zip_of(name, data, data, 0); }

// Streams the transforms recognise: DEFLATE containers written by the pinned
// zlib, the JPEG of the jpeg-brunsli known-answer vector, containers that
// hold it (container-split; nested in gzip for deflate-rebuild), x86
// branches (the bcj2-x86 known-answer input), PNG image data (png-unfilter:
// one image it stores as JPEG-LS, one it codes with the median predictor),
// bzip2 streams (bzip2-rebuild), and a WAVE file (wav-flac).
std::vector<std::pair<std::string, Bytes>> transform_samples() {
    std::vector<std::pair<std::string, Bytes>> v;
    const Bytes plain = engine::selftest_plaintext();
    if (auto gz = engine::deflate_rebuild_kat_input()) v.emplace_back("gzip", std::move(*gz));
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
        v.emplace_back("png", std::move(png));
    }
    if (auto jpg = engine::transform_known_answer_input("jpeg-brunsli")) {
        const Bytes tar = tar_of({{"photo.jpg", *jpg}, {"notes.txt", plain}});
        v.emplace_back("tar", tar);
        if (auto gz = gzip_of(tar)) v.emplace_back("tar-gz", std::move(*gz));
        v.emplace_back("zip-stored", stored_zip_of("photo.jpg", *jpg));
        v.emplace_back("jpeg", std::move(*jpg));
    }
    if (auto jj = engine::transform_known_answer_input("jpeg-jxl")) v.emplace_back("jpeg-jxl-in", std::move(*jj));
    v.emplace_back("x86", engine::bcj2_kat_input());
    v.emplace_back("png-image", engine::png_unfilter_kat_input());
    v.emplace_back("png-median", engine::png_unfilter_median_input());
    if (auto bz = engine::bzip2_rebuild_kat_input()) v.emplace_back("bzip2", std::move(*bz));
    v.emplace_back("wav-audio", engine::wav_flac_kat_input());
    if (auto zs = engine::zstd_rebuild_kat_input()) v.emplace_back("zstd", std::move(*zs));
    if (auto lz = engine::lz4_rebuild_kat_input()) v.emplace_back("lz4", std::move(*lz));
    if (auto xz = engine::xz_rebuild_kat_input()) v.emplace_back("xz", std::move(*xz));
    if (auto br = engine::brotli_rebuild_kat_input()) v.emplace_back("brotli", std::move(*br));
    if (auto sn = engine::snappy_rebuild_kat_input()) v.emplace_back("snappy", std::move(*sn));
    if (auto lm = engine::lzma_rebuild_kat_input()) v.emplace_back("lzip", std::move(*lm));
    v.emplace_back("bmp-raster", engine::image_filter_kat_input());
    v.emplace_back("tga-rgba", engine::image_filter_v2_kat_input());
    v.emplace_back("aiff-audio", engine::wav_flac_aiff_kat_input());
    if (auto wp = engine::webp_rebuild_kat_input()) v.emplace_back("webp", std::move(*wp));
    if (auto jx = engine::jxl_rebuild_kat_input()) v.emplace_back("jxl", std::move(*jx));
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
    for (const char* d : {"index", "archive", "profile", "codec", "identify", "identify-signatures", "transform"}) {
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
        auto idx = hdr ? decode_index_record(rec, uuid_seed(hdr->uuid), 1u << 24) : Result<Index>(std::unexpected(hdr.error()));
        if (!idx) {
            ++failures;
            continue;
        }
        put(out / "index" / (std::string(s.name) + ".body"), encode_index_body(*idx));
        // Record re-encoded with seed 0, which the index fuzz target uses.
        if (auto r0 = encode_index_record(*idx, 0)) put(out / "index" / (std::string(s.name) + ".record"), *r0);
        put(out / "index" / (std::string(s.name) + ".header"), ByteSpan(bytes).first(kHeaderSize));
        put(out / "index" / (std::string(s.name) + ".trailer"), ByteSpan(bytes).last(kTrailerSize));
    }
    for (const auto& s : {specs[1], specs[2]}) {
        const stdfs::path a = out / "archive" / ("encrypted-" + std::string(s.name) + ".pkra");
        if (auto st = make_archive(a, s.contents, s.dirs, s.shared, s.redundant, {{&codecs::store(), {}}}, true); !st) {
            std::fprintf(stderr, "seed encrypted-%s: %s\n", s.name, st.error().message.c_str());
            ++failures;
        }
    }
    // Codec payloads (decode and round-trip inputs) and one archive per codec,
    // all with default parameters.
    std::string sample;
    for (int i = 0; i < 300; ++i) sample += "codec seed line " + std::to_string(i * 7919 % 1000) + "\n";
    for (int i = 0; i < 256; ++i) sample += static_cast<char>(i);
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
        if (e.info.kind == MethodKind::filter) stages.push_back({&codecs::store(), {}});
        if (auto st = make_archive(out / "archive" / ("codec-" + key + ".pkra"), {"alpha", sample}, false, false, true, stages);
            !st) {
            std::fprintf(stderr, "seed archive codec-%s: %s\n", key.c_str(), st.error().message.c_str());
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
    const std::string layout = std::string(config::kLayoutHeader) +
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
    if (samples.size() != 25) {
        std::fprintf(stderr, "seed transform: %zu of 25 samples\n", samples.size());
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
            const Bytes hint = !fuzz::hint_bytes(e) ? Bytes{}
                               : name == "png-median" ? engine::png_unfilter_median_header()
                                                      : engine::png_unfilter_kat_header();
            TransformContext tc;
            tc.hint = hint;
            auto fwd = e.transform->forward(data, tc);
            if (!fwd || !*fwd) continue;
            put(out / "transform" / (key + "-" + name + ".forward"), fuzz::make_forward_input(i, data, hint));
            put(out / "transform" / (key + "-" + name + ".inverse"),
                fuzz::make_inverse_input(i, static_cast<std::uint32_t>(data.size()), (*fwd)->params, (*fwd)->parts));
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
            if (transforms::png_reencode(data, fuzz::kMaxExpected)) reencoded_png = true;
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
            if (transforms::webp_reencode(data, fuzz::kMaxExpected)) reencoded_webp = true;
        } else if (name == "jxl") {
            put(out / "transform" / ("jxl-reencode-" + name + ".forward"),
                fuzz::make_forward_input(transform_list.size() + 7, data));
            if (transforms::jxl_reencode(data, fuzz::kMaxExpected)) reencoded_jxl = true;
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
            if (transforms::gzip_reencode(g, fuzz::kMaxExpected)) reencoded_gz = true;

            const Bytes z = zip_of("a.txt", plain, *body, 8);
            put(out / "transform" / "zip-reencode-level9.forward",
                fuzz::make_forward_input(transform_list.size() + 5, z));
            if (transforms::zip_reencode(z, fuzz::kMaxExpected)) reencoded_zip = true;
        }
        if (auto f = transforms::pinned_zstd_frame(plain, 9, true, true, true)) {
            put(out / "transform" / "zstd-reencode-level9.forward",
                fuzz::make_forward_input(transform_list.size() + 2, *f));
            if (transforms::zstd_reencode(*f, fuzz::kMaxExpected)) reencoded_zst = true;
        }
        if (const MethodEntry* b = Registry::instance().find("bzip2"); b && b->block) {
            if (auto bz = b->block->encode(plain, {1, 0}, {})) {
                put(out / "transform" / "bzip2-reencode-bs1.forward",
                    fuzz::make_forward_input(transform_list.size() + 3, *bz));
                if (transforms::bzip2_reencode(*bz, fuzz::kMaxExpected)) reencoded_bz2 = true;
            }
        }
        if (auto xs = transforms::pinned_xz_stream(plain, 1, false, 4)) {
            put(out / "transform" / "xz-reencode-preset1.forward",
                fuzz::make_forward_input(transform_list.size() + 4, *xs));
            if (transforms::xz_reencode(*xs, fuzz::kMaxExpected)) reencoded_xz = true;
        }
    }
    if (!reencoded_png || !reencoded_gz || !reencoded_zst || !reencoded_bz2 || !reencoded_xz || !reencoded_zip ||
        !reencoded_webp || !reencoded_jxl) {
        std::fprintf(stderr, "seed transform: content-fidelity reencode did not apply (%d/%d/%d/%d/%d/%d/%d/%d)\n",
                     reencoded_png ? 1 : 0, reencoded_gz ? 1 : 0, reencoded_zst ? 1 : 0, reencoded_bz2 ? 1 : 0,
                     reencoded_xz ? 1 : 0, reencoded_zip ? 1 : 0, reencoded_webp ? 1 : 0, reencoded_jxl ? 1 : 0);
        ++failures;
    }
    const std::pair<std::string_view, std::string_view> derived[] = {{"deflate-rebuild", "gzip"},
                                                                     {"jpeg-brunsli", "jpeg"},
                                                                     {"jpeg-jxl", "jpeg-jxl-in"},
                                                                     {"bcj2-x86", "x86"},
                                                                     {"png-unfilter", "png-image"},
                                                                     {"bzip2-rebuild", "bzip2"},
                                                                     {"wav-flac", "wav-audio"},
                                                                     {"zstd-rebuild", "zstd"},
                                                                     {"lz4-rebuild", "lz4"},
                                                                     {"xz-rebuild", "xz"},
                                                                     {"brotli-rebuild", "brotli"},
                                                                     {"snappy-rebuild", "snappy"},
                                                                     {"lzma-rebuild", "lzip"},
                                                                     {"image-filter", "tga-rgba"},
                                                                     {"webp-rebuild", "webp"},
                                                                     {"jxl-rebuild", "jxl"}};
    for (const auto& [key, sample_name] : derived)
        for (const auto& [name, data] : samples) {
            if (name != sample_name) continue;
            const std::string file = "derived-" + std::string(key) + ".pkra";
            const Bytes hint = key == "png-unfilter" ? engine::png_unfilter_kat_header() : Bytes{};
            if (auto st = make_derived_archive(out / "archive" / file, key, data, hint); !st) {
                std::fprintf(stderr, "seed archive %s: %s\n", file.c_str(), st.error().message.c_str());
                ++failures;
            }
        }
    if (auto st = make_derived_archive(out / "archive" / "derived-png-unfilter-median.pkra", "png-unfilter",
                                       engine::png_unfilter_median_input(), engine::png_unfilter_median_header());
        !st) {
        std::fprintf(stderr, "seed archive derived-png-unfilter-median.pkra: %s\n", st.error().message.c_str());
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
        if (name != "tar-gz") continue;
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
            for (const auto& t : r->transforms) applied += t.applied ? 1 : 0;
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
        for (std::size_t at = 1000; at < b.size(); at += 3000) b[at] = '#';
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
        Bytes z{0x78, 0x01, 0x01,
                static_cast<std::uint8_t>(len & 0xFF), static_cast<std::uint8_t>(len >> 8),
                static_cast<std::uint8_t>(nlen & 0xFF), static_cast<std::uint8_t>(nlen >> 8)};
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
                const auto idx = (t && hdr)
                                     ? decode_index_record(
                                           ByteSpan(bytes).subspan(static_cast<std::size_t>(t->primary_index_offset),
                                                                   static_cast<std::size_t>(t->index_record_size)),
                                           uuid_seed(hdr->uuid), 1u << 24)
                                     : Result<Index>(make_error(ErrorCode::corrupt, "bad header/trailer"));
                if (!idx) {
                    ++failures;
                } else {
                    put(out / "index" / "content-origin.body", encode_index_body(*idx));
                    if (auto r0 = encode_index_record(*idx, 0)) put(out / "index" / "content-origin.record", *r0);
                }
            }
        }
        stdfs::remove_all(in, ec);
    }
    std::printf("seed corpora written to %s (%d failures)\n", out.string().c_str(), failures);
    return failures == 0 ? 0 : 1;
}
