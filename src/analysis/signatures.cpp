#include "analysis/signatures.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <set>

namespace packer::analysis {
namespace {

constexpr Signature kSignatures[] = {
#include "analysis/signature_table.inc"
};

constexpr TextFormat kTextFormats[] = {
#include "analysis/text_format_table.inc"
};

// The formats the hand-written detectors in identify.cpp report.
struct DetectorFormat {
    std::string_view key, description;
    Category category;
    std::string_view extensions;
};
constexpr DetectorFormat kDetectorFormats[] = {
    {"7z", "7-Zip archive", Category::archive, "7z"},
    {"aac", "AAC audio (ADTS)", Category::audio, "aac"},
    {"access", "Microsoft Access database", Category::database, "mdb accdb"},
    {"aiff", "AIFF audio", Category::audio, "aif aiff aifc"},
    {"android-boot", "Android boot image", Category::firmware, "img"},
    {"apk", "Android package (ZIP container)", Category::executable, "apk"},
    {"ar", "ar archive (static library)", Category::executable, "a lib"},
    {"arrow", "Apache Arrow IPC file", Category::scientific, "arrow"},
    {"asf", "ASF/WMV/WMA media", Category::video, "asf wmv wma"},
    {"avi", "AVI video", Category::video, "avi"},
    {"avif", "AVIF image", Category::image, "avif"},
    {"bmp", "BMP image", Category::image, "bmp"},
    {"brotli", "Brotli-compressed data", Category::compressed, "br"},
    {"bzip2", "bzip2-compressed data", Category::compressed, "bz2"},
    {"cab", "Microsoft Cabinet", Category::archive, "cab"},
    {"cfg", "Configuration text (.cfg)", Category::structured, "cfg"},
    {"chm", "Compiled HTML help", Category::document, "chm"},
    {"coff", "COFF object file", Category::executable, "obj"},
    {"compress", "Unix compress (.Z) data", Category::compressed, "z"},
    {"conf", "Configuration text (.conf)", Category::structured, "conf"},
    {"cpio", "cpio archive", Category::archive, "cpio"},
    {"cr3", "Canon raw image (CR3)", Category::image, "cr3"},
    {"cramfs", "CramFS file system image", Category::firmware, ""},
    {"csv", "Delimiter-separated values", Category::structured, "csv"},
    {"dds", "DirectDraw surface texture", Category::image, "dds"},
    {"deb", "Debian package", Category::archive, "deb"},
    {"dex", "Android Dalvik executable", Category::executable, "dex"},
    {"djvu", "DjVu document", Category::document, "djvu djv"},
    {"dtb", "Flattened device tree", Category::firmware, "dtb dtbo"},
    {"elf", "ELF binary", Category::executable, "so o elf node"},
    {"empty", "Empty file", Category::binary, ""},
    {"epub", "EPUB e-book (ZIP container)", Category::document, "epub"},
    {"exr", "OpenEXR image", Category::image, "exr"},
    {"fits", "FITS scientific data", Category::scientific, "fits fit fts"},
    {"flac", "FLAC audio", Category::audio, "flac"},
    {"flv", "Flash video", Category::video, "flv"},
    {"font", "TrueType/OpenType font", Category::firmware, "ttf otf"},
    {"gif", "GIF image", Category::image, "gif"},
    {"grib", "GRIB meteorological data", Category::scientific, "grib grb grb2"},
    {"gzip", "gzip-compressed data", Category::compressed, "gz"},
    {"hdf4", "HDF4 data", Category::scientific, "hdf hdf4"},
    {"hdf5", "HDF5 data", Category::scientific, "h5 hdf5"},
    {"heif", "HEIF image", Category::image, "heic heif"},
    {"html", "HTML document", Category::structured, "html htm"},
    {"icc", "ICC color profile", Category::firmware, "icc icm"},
    {"ico", "Windows icon or cursor", Category::image, "ico cur"},
    {"ihex", "Intel HEX firmware image", Category::firmware, "hex ihex"},
    {"ini", "Configuration text (.ini)", Category::structured, "ini"},
    {"iso9660", "ISO 9660 disc image", Category::archive, "iso"},
    {"jar", "Java archive (ZIP container)", Category::executable, "jar"},
    {"java-class", "Java class file", Category::executable, "class"},
    {"jp2", "JPEG 2000 image", Category::image, "jp2 j2k jpf"},
    {"jpeg", "JPEG image", Category::image, "jpg jpeg jfif"},
    {"json", "JSON data", Category::structured, "json"},
    {"jxl", "JPEG XL image", Category::image, "jxl"},
    {"llvm-bc", "LLVM bitcode", Category::executable, "bc"},
    {"lz4", "LZ4 frame", Category::compressed, "lz4"},
    {"lzip", "lzip-compressed data", Category::compressed, "lz"},
    {"lzma", "LZMA-alone compressed data", Category::compressed, "lzma"},
    {"m4a", "MPEG-4 audio", Category::audio, "m4a m4b"},
    {"macho", "Mach-O binary", Category::executable, "dylib node"},
    {"macho-fat", "Mach-O universal binary", Category::executable, ""},
    {"markdown", "Markup text (.markdown)", Category::text, "markdown"},
    {"mat", "MATLAB data file", Category::scientific, "mat"},
    {"md", "Markup text (.md)", Category::text, "md"},
    {"midi", "MIDI sequence", Category::audio, "mid midi"},
    {"mkv", "Matroska video", Category::video, "mkv mka"},
    {"mov", "QuickTime video", Category::video, "mov qt"},
    {"mp3", "MP3 audio", Category::audio, "mp3"},
    {"mp4", "MPEG-4 video", Category::video, "mp4"},
    {"mpeg-ps", "MPEG program stream", Category::video, "mpg mpeg vob"},
    {"mpeg-ts", "MPEG transport stream", Category::video, "ts"},
    {"mz", "DOS executable (MZ)", Category::executable, "exe"},
    {"netcdf", "NetCDF data (classic)", Category::scientific, "nc"},
    {"npy", "NumPy array", Category::scientific, "npy"},
    {"oga", "FLAC audio (Ogg)", Category::audio, "oga"},
    {"odf", "OpenDocument file (ZIP container)", Category::document, ""},
    {"ogg", "Ogg Vorbis audio", Category::audio, "ogg"},
    {"ogv", "Theora video (Ogg)", Category::video, "ogv"},
    {"ole", "OLE compound file", Category::document, ""},
    {"ooxml", "Office Open XML document (ZIP container)", Category::document, ""},
    {"opus", "Opus audio (Ogg)", Category::audio, "opus"},
    {"parquet", "Apache Parquet data", Category::scientific, "parquet"},
    {"pdf", "PDF document", Category::document, "pdf"},
    {"pe", "Windows executable or DLL (PE)", Category::executable,
     "exe dll sys mui winmd pyd rll node tlb olb iltoc ildll"},
    {"pkra", "Packer archive", Category::archive, "pkra"},
    {"png", "PNG image", Category::image, "png"},
    {"postscript", "PostScript document", Category::document, "ps"},
    {"psd", "Photoshop document", Category::image, "psd"},
    {"rar", "RAR archive", Category::archive, "rar"},
    {"rpm", "RPM package", Category::archive, "rpm"},
    {"rst", "Markup text (.rst)", Category::text, "rst"},
    {"rtf", "Rich Text Format document", Category::document, "rtf"},
    {"script", "Script (shebang)", Category::source_code, ""},
    {"snappy-framed", "Snappy framed data", Category::compressed, "sz"},
    {"sqlite", "SQLite database", Category::database, "sqlite db"},
    {"squashfs", "SquashFS file system image", Category::firmware, "sqsh squashfs"},
    {"srec", "Motorola S-record firmware image", Category::firmware, "srec s19 mot"},
    {"svg", "SVG image", Category::image, "svg"},
    {"takx", "TAK-X audio", Category::audio, "takx"},
    {"tar", "TAR archive", Category::archive, "tar"},
    {"tex", "Markup text (.tex)", Category::text, "tex"},
    {"text", "Plain text", Category::text, "txt"},
    {"text-utf16", "UTF-16 text", Category::text, ""},
    {"tga", "Truevision TGA image", Category::image, "tga icb vda vst"},
    {"tiff", "TIFF image", Category::image, "tif tiff"},
    {"toml", "Configuration text (.toml)", Category::structured, "toml"},
    {"tsv", "Tab-separated values", Category::structured, "tsv"},
    {"ttc", "TrueType font collection", Category::firmware, "ttc"},
    {"uefi-fv", "UEFI firmware volume", Category::firmware, "fv fd"},
    {"uimage", "U-Boot image", Category::firmware, ""},
    {"vhd", "Virtual hard disk image", Category::archive, "vhd"},
    {"vhdx", "Hyper-V virtual hard disk image (VHDX)", Category::archive, "vhdx avhdx"},
    {"wasm", "WebAssembly module", Category::executable, "wasm"},
    {"wav", "WAVE audio", Category::audio, "wav"},
    {"webm", "WebM video", Category::video, "webm"},
    {"webp", "WebP image", Category::image, "webp"},
    {"wim", "Windows imaging file", Category::archive, "wim"},
    {"woff", "WOFF web font", Category::firmware, "woff"},
    {"woff2", "WOFF2 web font", Category::firmware, "woff2"},
    {"xar", "XAR archive", Category::archive, "xar pkg"},
    {"xml", "XML document", Category::structured, "xml"},
    {"xz", "xz-compressed data", Category::compressed, "xz"},
    {"yaml", "Configuration text (.yaml)", Category::structured, "yaml yml"},
    {"zip", "ZIP archive", Category::archive, "zip jar"},
    {"zlib", "zlib-compressed data", Category::compressed, "zz"},
    {"zstd", "Zstandard-compressed data", Category::compressed, "zst"},
};

int hex_digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

struct Clause {
    std::uint32_t offset = 0, end = 0; // end > offset: search window [offset, end)
    std::uint32_t first_fixed = 0;     // index of first byte with mask == 0xff
    Bytes bytes, mask;                 // mask 0: any byte
};

std::optional<std::vector<Clause>> parse(std::string_view pattern) {
    std::vector<Clause> out;
    while (!pattern.empty()) {
        const auto semi = pattern.find(';');
        const std::string_view c = pattern.substr(0, semi);
        pattern = semi == std::string_view::npos ? std::string_view{} : pattern.substr(semi + 1);
        const auto eq = c.find('=');
        if (eq == std::string_view::npos || eq == 0)
            return std::nullopt;
        Clause cl;
        std::string_view where = c.substr(0, eq), hex = c.substr(eq + 1);
        auto number = [](std::string_view s, std::uint32_t& v) {
            if (s.empty() || s.size() > 5)
                return false;
            v = 0;
            for (char ch : s) {
                if (ch < '0' || ch > '9')
                    return false;
                v = v * 10 + static_cast<std::uint32_t>(ch - '0');
            }
            return true;
        };
        if (const auto tilde = where.find('~'); tilde != std::string_view::npos) {
            if (!number(where.substr(0, tilde), cl.offset) || !number(where.substr(tilde + 1), cl.end) ||
                cl.end <= cl.offset || cl.end - cl.offset > 4096)
                return std::nullopt;
        } else if (!number(where, cl.offset)) {
            return std::nullopt;
        }
        if (hex.empty() || hex.size() % 2)
            return std::nullopt;
        for (std::size_t i = 0; i < hex.size(); i += 2) {
            if (hex[i] == '?' && hex[i + 1] == '?') {
                cl.bytes.push_back(0);
                cl.mask.push_back(0);
                continue;
            }
            const int hi = hex_digit(hex[i]), lo = hex_digit(hex[i + 1]);
            if (hi < 0 || lo < 0)
                return std::nullopt;
            cl.bytes.push_back(static_cast<std::uint8_t>(hi * 16 + lo));
            cl.mask.push_back(0xff);
        }
        const std::uint32_t last = std::max(cl.offset, cl.end ? cl.end - 1 : cl.offset);
        if (std::uint64_t{last} + cl.bytes.size() > kHeadBytes)
            return std::nullopt;
        if (cl.end && cl.end - cl.offset < cl.bytes.size())
            return std::nullopt;
        const auto first_ff = std::find(cl.mask.begin(), cl.mask.end(), 0xff);
        if (first_ff == cl.mask.end())
            return std::nullopt;
        cl.first_fixed = static_cast<std::uint32_t>(first_ff - cl.mask.begin());
        out.push_back(std::move(cl));
    }
    if (out.empty())
        return std::nullopt;
    return out;
}

bool at(ByteSpan h, std::size_t off, const Clause& c) {
    if (off > h.size() || c.bytes.size() > h.size() - off)
        return false;
    for (std::size_t i = 0; i < c.bytes.size(); ++i)
        if ((h[off + i] & c.mask[i]) != c.bytes[i])
            return false;
    return true;
}

bool matches(ByteSpan h, const Clause& c) {
    if (!c.end)
        return at(h, c.offset, c);
    const std::size_t last = std::min<std::size_t>(c.end, h.size());
    if (last < c.bytes.size())
        return false;
    // Candidates are the positions of the first fixed byte.
    const std::size_t j = c.first_fixed;
    for (std::size_t off = c.offset; off + c.bytes.size() <= last;) {
        const auto* p = static_cast<const std::uint8_t*>(
            std::memchr(h.data() + off + j, c.bytes[j], last - c.bytes.size() - off + 1));
        if (!p)
            return false;
        off = static_cast<std::size_t>(p - h.data()) - j;
        if (at(h, off, c))
            return true;
        ++off;
    }
    return false;
}

// Fewer than 8 fixed bytes, all printable text.
bool textual(const std::vector<Clause>& clauses) {
    std::size_t fixed = 0;
    for (const auto& cl : clauses)
        for (std::size_t i = 0; i < cl.bytes.size(); ++i) {
            if (!cl.mask[i])
                continue;
            ++fixed;
            const std::uint8_t b = cl.bytes[i];
            if (!((b >= 0x20 && b < 0x7f) || b == '\t' || b == '\n' || b == '\r'))
                return false;
        }
    return fixed < 8;
}

struct Compiled {
    const Signature* s;
    std::vector<Clause> clauses;
    std::size_t fixed = 0;
    std::uint32_t min_len = 0;
    std::uint32_t fast_off = 0;
    std::uint8_t byte0 = 0;
    std::uint8_t fast_byte = 0;
    bool has_byte0 = false;
    bool has_fast = false;
    bool textual = false; // fewer than 8 fixed bytes, all printable text
};

// Compact 16-byte pre-filter entry stored in contiguous byte0 buckets so
// non-matching heads avoid chasing per-signature clause vectors.
struct FastEntry {
    std::uint32_t idx;
    std::uint32_t min_len;
    std::uint32_t fast_off;
    std::uint8_t fast_byte;
    std::uint8_t flags; // bit 0: has_fast, bit 1: textual
};

struct ParentGroup {
    std::vector<Compiled> entries; // sorted by descending fixed (stable_sort)
    std::array<std::vector<FastEntry>, 256> for_byte0;
    std::vector<FastEntry> fallback; // entries without a fixed byte at offset 0
};

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct Index {
    std::map<std::string_view, ParentGroup, std::less<>> by_parent;
    const ParentGroup* standalone = nullptr;
    std::array<bool, std::size(kSignatures)> is_textual{};
    std::map<std::string, const Signature*, std::less<>> by_extension;
    std::map<std::pair<std::string, std::string_view>, const TextFormat*, std::less<>> text;
};

std::vector<std::string_view> words(std::string_view s) {
    std::vector<std::string_view> v;
    while (!s.empty()) {
        const auto sp = s.find(' ');
        if (sp != 0)
            v.push_back(s.substr(0, sp));
        if (sp == std::string_view::npos)
            break;
        s = s.substr(sp + 1);
    }
    return v;
}

const Index& index() {
    static const Index ix = [] {
        Index x;
        for (std::size_t si = 0; si < std::size(kSignatures); ++si) {
            const auto& s = kSignatures[si];
            auto clauses = parse(s.pattern);
            if (!clauses)
                continue;
            Compiled c{&s, std::move(*clauses)};
            for (const auto& cl : c.clauses) {
                c.fixed += static_cast<std::size_t>(std::count(cl.mask.begin(), cl.mask.end(), 0xff));
                const auto need = static_cast<std::uint32_t>(cl.offset + cl.bytes.size());
                if (need > c.min_len)
                    c.min_len = need;
                if (cl.end == 0 && cl.offset == 0 && !cl.mask.empty() && cl.mask[0] == 0xff && !c.has_byte0) {
                    c.has_byte0 = true;
                    c.byte0 = cl.bytes[0];
                }
            }
            c.textual = textual(c.clauses);
            x.is_textual[si] = c.textual;
            // Exact clauses first: they reject most heads at once.
            std::stable_partition(c.clauses.begin(), c.clauses.end(),
                                  [](const Clause& cl) { return cl.end == 0; });
            // Pick one fixed byte from an exact clause (preferring offset != 0
            // when byte0 is already bucketed) as an O(1) inline rejection check.
            for (const auto& cl : c.clauses) {
                if (cl.end != 0)
                    continue;
                for (std::size_t i = 0; i < cl.bytes.size(); ++i) {
                    if (cl.mask[i] != 0xff)
                        continue;
                    const auto pos = static_cast<std::uint32_t>(cl.offset + i);
                    if (c.has_byte0 && pos == 0)
                        continue;
                    c.has_fast = true;
                    c.fast_off = pos;
                    c.fast_byte = cl.bytes[i];
                    break;
                }
                if (c.has_fast)
                    break;
            }
            x.by_parent[s.refines].entries.push_back(std::move(c));
        }
        for (auto& [parent, g] : x.by_parent) {
            std::stable_sort(g.entries.begin(), g.entries.end(),
                             [](const Compiled& a, const Compiled& b) { return a.fixed > b.fixed; });
            for (std::uint32_t idx = 0; idx < static_cast<std::uint32_t>(g.entries.size()); ++idx) {
                const auto& c = g.entries[idx];
                const FastEntry fe{idx, c.min_len, c.fast_off, c.fast_byte,
                                   static_cast<std::uint8_t>((c.has_fast ? 1u : 0u) | (c.textual ? 2u : 0u))};
                if (c.has_byte0) {
                    g.for_byte0[c.byte0].push_back(fe);
                } else {
                    g.fallback.push_back(fe);
                    for (auto& bucket : g.for_byte0)
                        bucket.push_back(fe);
                }
            }
        }
        if (const auto sit = x.by_parent.find(""); sit != x.by_parent.end())
            x.standalone = &sit->second;
        // An extension hint only when exactly one format claims the extension.
        std::set<std::string_view> taken, ambiguous;
        for (const auto& d : kDetectorFormats)
            for (auto e : words(d.extensions))
                taken.insert(e);
        for (const auto& t : kTextFormats)
            for (auto e : words(t.extensions))
                taken.insert(e);
        std::map<std::string_view, const Signature*> one;
        for (const auto& s : kSignatures) {
            if (!s.refines.empty())
                continue;
            for (auto e : words(s.extensions)) {
                if (taken.contains(e) || ambiguous.contains(e))
                    continue;
                if (const auto it = one.find(e); it != one.end()) {
                    if (it->second->key != s.key) {
                        one.erase(it);
                        ambiguous.insert(e);
                    }
                } else {
                    one[e] = &s;
                }
            }
        }
        for (const auto& [e, s] : one)
            x.by_extension.emplace(std::string(e), s);
        for (const auto& t : kTextFormats)
            for (auto e : words(t.extensions))
                x.text.emplace(std::pair{std::string(e), t.content}, &t);
        return x;
    }();
    return ix;
}

} // namespace

std::span<const Signature> signatures() noexcept {
    return kSignatures;
}
std::span<const TextFormat> text_formats() noexcept {
    return kTextFormats;
}

bool pattern_valid(std::string_view pattern) {
    return parse(pattern).has_value();
}

const Signature* match_signature(ByteSpan head, std::string_view parent, bool head_is_text) {
    const auto& ix = index();
    const ParentGroup* g = nullptr;
    if (parent.empty()) {
        g = ix.standalone;
    } else {
        const auto it = ix.by_parent.find(parent);
        if (it != ix.by_parent.end())
            g = &it->second;
    }
    if (!g)
        return nullptr;
    const auto& candidates = head.empty() ? g->fallback : g->for_byte0[head[0]];
    const std::size_t n = head.size();
    const std::uint8_t* p = head.data();
    for (const FastEntry& fe : candidates) {
        if (head_is_text && (fe.flags & 2u))
            continue;
        if (n < fe.min_len)
            continue;
        if ((fe.flags & 1u) && p[fe.fast_off] != fe.fast_byte)
            continue;
        const auto& c = g->entries[fe.idx];
        bool ok = true;
        for (const auto& cl : c.clauses) {
            if (!matches(head, cl)) {
                ok = false;
                break;
            }
        }
        if (ok)
            return c.s;
    }
    return nullptr;
}

bool textual_signature(const Signature& s) {
    const auto& ix = index();
    if (&s >= std::begin(kSignatures) && &s < std::end(kSignatures))
        return ix.is_textual[static_cast<std::size_t>(&s - std::begin(kSignatures))];
    const auto clauses = parse(s.pattern);
    return clauses && textual(*clauses);
}

const TextFormat* text_format_for(std::string_view ext, std::string_view content) {
    const auto& t = index().text;
    const auto it = t.find(std::pair{std::string(ext), content});
    return it == t.end() ? nullptr : it->second;
}

const Signature* signature_for_extension(std::string_view ext) {
    const auto& e = index().by_extension;
    const auto it = e.find(ext);
    return it == e.end() ? nullptr : it->second;
}

Bytes apply_pattern(Bytes base, std::string_view pattern, std::uint8_t fill) {
    const auto clauses = parse(pattern);
    if (!clauses)
        return base;
    for (const auto& c : *clauses) {
        if (base.size() < c.offset + c.bytes.size())
            base.resize(c.offset + c.bytes.size(), fill);
        for (std::size_t i = 0; i < c.bytes.size(); ++i)
            if (c.mask[i])
                base[c.offset + i] = c.bytes[i];
    }
    return base;
}

std::vector<FormatInfo> known_formats() {
    // One row per key: the first entry's description, category, and basis,
    // and the extensions of every entry of that key.
    std::vector<FormatInfo> v;
    std::map<std::string_view, std::size_t> row;
    auto add = [&](std::string_view key, std::string_view description, Category category, std::string basis,
                   std::string_view extensions) {
        auto [it, inserted] = row.try_emplace(key, v.size());
        if (inserted)
            v.push_back({std::string(key), std::string(description), category, std::move(basis), ""});
        std::string& exts = v[it->second].extensions;
        for (std::size_t i = 0; i < extensions.size();) {
            const std::size_t j = std::min(extensions.find(' ', i), extensions.size());
            const std::string_view e = extensions.substr(i, j - i);
            if (!e.empty() && (" " + exts + " ").find(" " + std::string(e) + " ") == std::string::npos)
                exts += (exts.empty() ? "" : " ") + std::string(e);
            i = j + 1;
        }
    };
    for (const auto& d : kDetectorFormats)
        add(d.key, d.description, d.category, "detector", d.extensions);
    for (const auto& s : kSignatures)
        add(s.key, s.description, s.category,
            s.refines.empty() ? "signature" : "refinement of " + std::string(s.refines), s.extensions);
    for (const auto& t : kTextFormats)
        add(t.key, t.description, t.category, "text by extension (" + std::string(t.content) + " content)",
            t.extensions);
    // Extension-hint and fallback keys returned by classify().
    add("database", "Database file", Category::database, "extension hint", "db");
    add("bin", "Binary data", Category::binary, "extension hint", "bin");
    add("firmware", "Disk or firmware image", Category::firmware, "extension hint", "img");
    add("raw", "Raw data", Category::binary, "extension hint", "raw");
    add("unknown", "Unidentified binary data", Category::binary, "fallback", "");
    return v;
}

} // namespace packer::analysis
