#include "analysis/identify.hpp"

#include "analysis/signatures.hpp"
#include "codecs/alloc.hpp"
#include "core/hash.hpp"
#include "core/unicode.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <brotli/decode.h>
#include <cctype>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>

namespace packer::analysis {

std::string_view category_name(Category c) noexcept {
    switch (c) {
    case Category::text:
        return "text";
    case Category::source_code:
        return "source code";
    case Category::structured:
        return "structured data";
    case Category::document:
        return "document";
    case Category::image:
        return "image";
    case Category::audio:
        return "audio";
    case Category::video:
        return "video";
    case Category::archive:
        return "archive";
    case Category::compressed:
        return "compressed";
    case Category::executable:
        return "executable";
    case Category::database:
        return "database";
    case Category::scientific:
        return "scientific data";
    case Category::firmware:
        return "firmware or binary resource";
    case Category::binary:
        return "binary";
    }
    return "binary";
}

std::string_view confidence_name(Confidence c) noexcept {
    switch (c) {
    case Confidence::hint:
        return "hint (extension only)";
    case Confidence::low:
        return "low";
    case Confidence::medium:
        return "medium";
    case Confidence::high:
        return "high";
    }
    return "low";
}

std::string_view compressibility_name(Compressibility c) noexcept {
    switch (c) {
    case Compressibility::high:
        return "high";
    case Compressibility::medium:
        return "medium";
    case Compressibility::low:
        return "low";
    case Compressibility::none:
        return "none";
    }
    return "medium";
}

std::string_view risk_name(Risk r) noexcept {
    switch (r) {
    case Risk::low:
        return "low";
    case Risk::medium:
        return "medium";
    case Risk::high:
        return "high";
    }
    return "low";
}

double entropy(ByteSpan data) noexcept {
    if (data.empty())
        return 0;
    std::array<std::uint64_t, 256> f{};
    for (auto b : data)
        ++f[b];
    double h = 0;
    const double n = static_cast<double>(data.size());
    for (auto c : f)
        if (c) {
            const double p = static_cast<double>(c) / n;
            h -= p * std::log2(p);
        }
    return h;
}

namespace {

// ---- byte access (all bounds-checked; out-of-range reads yield 0) ----

bool has(ByteSpan b, std::size_t off, std::string_view s) {
    return off <= b.size() && s.size() <= b.size() - off &&
           std::memcmp(b.data() + off, s.data(), s.size()) == 0;
}
bool has(ByteSpan b, std::size_t off, std::initializer_list<std::uint8_t> s) {
    if (off > b.size() || s.size() > b.size() - off)
        return false;
    return std::equal(s.begin(), s.end(), b.begin() + static_cast<std::ptrdiff_t>(off));
}
std::uint8_t u8(ByteSpan b, std::size_t off) {
    return off < b.size() ? b[off] : 0;
}
std::uint16_t le16(ByteSpan b, std::size_t o) {
    return static_cast<std::uint16_t>(u8(b, o) | (u8(b, o + 1) << 8));
}
std::uint16_t be16(ByteSpan b, std::size_t o) {
    return static_cast<std::uint16_t>((u8(b, o) << 8) | u8(b, o + 1));
}
std::uint32_t le32(ByteSpan b, std::size_t o) {
    return static_cast<std::uint32_t>(le16(b, o)) | (static_cast<std::uint32_t>(le16(b, o + 2)) << 16);
}
std::uint32_t be32(ByteSpan b, std::size_t o) {
    return (static_cast<std::uint32_t>(be16(b, o)) << 16) | static_cast<std::uint32_t>(be16(b, o + 2));
}
bool contains(ByteSpan b, std::string_view s, std::size_t limit = kHeadBytes) {
    const std::size_t n = std::min(b.size(), limit);
    if (s.empty() || s.size() > n)
        return false;
    const auto* first = reinterpret_cast<const char*>(b.data());
    return std::string_view(first, n).find(s) != std::string_view::npos;
}

std::uint32_t crc32(ByteSpan data) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t c = 0xFFFFFFFFu;
    for (auto b : data)
        c = table[(c ^ b) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::string lower(std::string_view s) {
    std::string r(s);
    for (auto& ch : r)
        ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
    return r;
}

std::string extension_of(std::string_view name) {
    const auto slash = name.find_last_of("/\\");
    if (slash != std::string_view::npos)
        name = name.substr(slash + 1);
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 == name.size())
        return {};
    return lower(name.substr(dot + 1));
}

// ---- match description ----

struct Match {
    std::string key, description, mime;
    Category category = Category::binary;
    Confidence confidence = Confidence::medium;
    std::string evidence, structure;
    std::string compression = "none";
    std::vector<std::string> transforms;
    bool damaged = false; // signature matched but the structure check failed
    bool encrypted = false;
};

Match make(std::string key, std::string description, std::string mime, Category cat, Confidence conf,
           std::string evidence, std::string compression = "none", std::string structure = {}) {
    Match m;
    m.key = std::move(key);
    m.description = std::move(description);
    m.mime = std::move(mime);
    m.category = cat;
    m.confidence = conf;
    m.evidence = std::move(evidence);
    m.compression = std::move(compression);
    m.structure = std::move(structure);
    return m;
}

Match damaged(Match m, const std::string& why) {
    m.confidence = Confidence::medium;
    m.damaged = true;
    m.evidence += "; structure check failed: " + why;
    return m;
}

// ---- containers ----

std::optional<Match> detect_zip(ByteSpan h, std::uint64_t size) {
    if (has(h, 0, {'P', 'K', 5, 6}) && size >= 22)
        return make("zip", "ZIP archive (empty)", "application/zip", Category::archive, Confidence::high,
                    "end-of-central-directory signature at 0", "none", "ZIP central directory only");
    if (!has(h, 0, {'P', 'K', 3, 4}))
        return std::nullopt;
    Match m = make("zip", "ZIP archive", "application/zip", Category::archive, Confidence::high,
                   "local file header at 0", "deflate (per member)", "ZIP members with local headers");
    m.transforms = {"container-decompose", "deflate-recompress"};
    const std::uint16_t flags = le16(h, 6), method = le16(h, 8), name_len = le16(h, 26),
                        extra_len = le16(h, 28);
    constexpr std::uint16_t known_methods[] = {0, 1, 6, 8, 9, 12, 14, 93, 95, 98, 99};
    if (name_len == 0 ||
        std::find(std::begin(known_methods), std::end(known_methods), method) == std::end(known_methods))
        return damaged(m, "first local header has no name or an unknown method");
    if (flags & 1) {
        m.encrypted = true;
        m.evidence += "; first member encrypted";
    }
    if (method == 0)
        m.compression = "stored members (first member uncompressed)";
    if (method == 12) {
        m.compression = "bzip2 (per member)";
        m.transforms = {"container-decompose", "bzip2-recompress", "deflate-recompress"};
    }
    if (method == 14) {
        m.compression = "LZMA (per member)";
        m.transforms = {"container-decompose", "lzma-recompress", "deflate-recompress"};
    }
    if (method == 93) {
        m.compression = "Zstandard (per member)";
        m.transforms = {"container-decompose", "zstd-recompress", "deflate-recompress"};
    }
    if (method == 95) {
        m.compression = "XZ (per member)";
        m.transforms = {"container-decompose", "xz-recompress", "deflate-recompress"};
    }
    const std::size_t name_end = 30u + name_len;
    if (name_end > h.size())
        return m;
    const std::string_view name(reinterpret_cast<const char*>(h.data()) + 30, name_len);
    m.structure += "; first member '" + unicode::to_display_utf8(name) + "'";
    const std::size_t data = name_end + extra_len;
    if (name == "mimetype" && method == 0) {
        if (has(h, data, "application/epub+zip")) {
            m.key = "epub";
            m.description = "EPUB e-book (ZIP container)";
            m.mime = "application/epub+zip";
            m.category = Category::document;
        } else if (has(h, data, "application/vnd.oasis.opendocument.")) {
            m.key = "odf";
            m.description = "OpenDocument file (ZIP container)";
            m.mime = "application/vnd.oasis.opendocument";
            m.category = Category::document;
        }
        m.evidence += "; 'mimetype' member names the container type";
    } else if (name == "[Content_Types].xml" || contains(h, "[Content_Types].xml")) {
        m.key = "ooxml";
        m.description = "Office Open XML document (ZIP container)";
        m.mime = "application/vnd.openxmlformats-officedocument";
        m.category = Category::document;
        if (contains(h, "word/"))
            m.description = "Word document (.docx, ZIP container)";
        if (contains(h, "xl/"))
            m.description = "Excel workbook (.xlsx, ZIP container)";
        if (contains(h, "ppt/"))
            m.description = "PowerPoint presentation (.pptx, ZIP container)";
        m.evidence += "; [Content_Types].xml member";
    } else if (contains(h, "AndroidManifest.xml") || contains(h, "classes.dex")) {
        m.key = "apk";
        m.description = "Android package (ZIP container)";
        m.mime = "application/vnd.android.package-archive";
        m.category = Category::executable;
        m.evidence += "; Android manifest or dex member";
    } else if (name.starts_with("META-INF/")) {
        m.key = "jar";
        m.description = "Java archive (ZIP container)";
        m.mime = "application/java-archive";
        m.category = Category::executable;
        m.evidence += "; META-INF/ member";
    }
    return m;
}

bool tar_checksum_ok(ByteSpan h) {
    if (h.size() < 512)
        return false;
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < 512; ++i)
        sum += (i >= 148 && i < 156) ? ' ' : h[i];
    std::uint32_t recorded = 0;
    bool digits = false;
    for (std::size_t i = 148; i < 156; ++i) {
        const auto c = h[i];
        if (c >= '0' && c <= '7') {
            recorded = recorded * 8 + (c - '0');
            digits = true;
        } else if (c != ' ' && c != 0) {
            return false;
        } else if (digits) {
            break;
        }
    }
    return digits && recorded == sum;
}

// ---- executables ----

std::string pe_machine(std::uint16_t m) {
    switch (m) {
    case 0x014c:
        return "x86";
    case 0x0200:
        return "IA-64";
    case 0x8664:
        return "x64";
    case 0xaa64:
        return "ARM64";
    case 0x01c4:
        return "ARM";
    default:
        return "machine 0x" + std::format("{:04x}", m);
    }
}

std::string elf_machine(std::uint16_t m) {
    switch (m) {
    case 2:
    case 0x12:
    case 0x2b:
        return "SPARC";
    case 3:
        return "x86";
    case 0x32:
        return "IA-64";
    case 0x3e:
        return "x86-64";
    case 0xb7:
        return "AArch64";
    case 0x28:
        return "ARM";
    case 0xf3:
        return "RISC-V";
    case 0x08:
        return "MIPS";
    case 0x14:
    case 0x15:
        return "PowerPC";
    default:
        return "machine " + std::to_string(m);
    }
}

std::vector<std::string> branch_filter_for(std::string_view machine, bool big_endian = false) {
    if (machine == "x86" || machine == "x64" || machine == "x86-64")
        return {"bcj2-x86", "bcj-x86"};
    if (machine == "ARM64" || machine == "AArch64")
        return {"bcj-arm64"};
    if (machine == "ARM")
        return {"bcj-armthumb", "bcj-arm"}; // Thumb-2 is the common ARM32 encoding
    if (machine == "RISC-V")
        return {"bcj-riscv"};
    if (machine == "PowerPC" && big_endian)
        return {"bcj-ppc"};
    if (machine == "SPARC" && big_endian)
        return {"bcj-sparc"};
    if (machine == "IA-64" && !big_endian)
        return {"bcj-ia64"};
    return {};
}

// COFF object files (MSVC .obj): a file header without an optional header,
// or the /bigobj header (version 2 or later with its class identifier). The
// machine field, section count, symbol table extent, and the first section
// name are checked, as the header has no magic number.
std::optional<Match> detect_coff(ByteSpan h, std::uint64_t file_size) {
    static constexpr std::uint8_t kBigObj[16] = {0xc7, 0xa1, 0xba, 0xd1, 0xee, 0xba, 0xa9, 0x4b,
                                                 0xaf, 0x20, 0xfa, 0xf6, 0x6a, 0xa4, 0xdc, 0xb8};
    auto known = [](std::uint16_t m) { return m == 0x014c || m == 0x8664 || m == 0xaa64 || m == 0x01c4; };
    auto printable = [](std::uint8_t c) { return c >= 0x20 && c < 0x7f; };
    if (h.size() >= 56 && le16(h, 0) == 0 && le16(h, 2) == 0xFFFF && le16(h, 4) >= 2 && known(le16(h, 6)) &&
        std::equal(std::begin(kBigObj), std::end(kBigObj), h.begin() + 12)) {
        const std::uint64_t sections = le32(h, 44);
        if (sections == 0 || 56 + sections * 40 > file_size)
            return std::nullopt;
        if (h.size() > 56 && !printable(h[56]))
            return std::nullopt;
        return make("coff", "COFF object file (/bigobj, " + pe_machine(le16(h, 6)) + ")",
                    "application/x-coff", Category::executable, Confidence::medium,
                    "bigobj header with its class identifier", "none", "COFF sections and symbol table");
    }
    if (h.size() < 60 || !known(le16(h, 0)) || le16(h, 16) != 0 || (le16(h, 18) & 0x0002))
        return std::nullopt;
    const std::uint64_t sections = le16(h, 2), symbols = le32(h, 8), count = le32(h, 12);
    if (sections == 0 || 20 + sections * 40 > file_size || symbols + count * 18 > file_size)
        return std::nullopt;
    if (!printable(h[20]))
        return std::nullopt;
    return make("coff", "COFF object file (" + pe_machine(le16(h, 0)) + ")", "application/x-coff",
                Category::executable, Confidence::medium,
                "COFF file header without an optional header; sections and symbol table within the file",
                "none", "COFF sections and symbol table");
}

std::optional<Match> detect_executable(ByteSpan h, bool head_is_text) {
    if (has(h, 0, "MZ")) {
        const std::uint32_t pe = le32(h, 0x3c);
        if (pe >= 0x40 && static_cast<std::size_t>(pe) + 24 <= h.size() && has(h, pe, {'P', 'E', 0, 0})) {
            const std::string mach = pe_machine(le16(h, pe + 4));
            const bool dll = (le16(h, pe + 22) & 0x2000) != 0;
            Match m =
                make("pe", std::string(dll ? "Windows DLL" : "Windows executable") + " (PE, " + mach + ")",
                     "application/vnd.microsoft.portable-executable", Category::executable, Confidence::high,
                     "MZ header with PE signature at e_lfanew", "none", "PE/COFF sections");
            m.transforms = branch_filter_for(mach);
            return m;
        }
        if (!head_is_text)
            return make("mz", "DOS executable (MZ)", "application/x-dosexec", Category::executable,
                        Confidence::medium, "MZ signature without a PE header in the inspected bytes");
    }
    if (has(h, 0, {0x7f, 'E', 'L', 'F'})) {
        const auto cls = u8(h, 4), data = u8(h, 5), ver = u8(h, 6);
        Match m = make("elf", "ELF binary", "application/x-elf", Category::executable, Confidence::high,
                       "ELF identification bytes", "none", "ELF sections and segments");
        if ((cls != 1 && cls != 2) || (data != 1 && data != 2) || ver != 1)
            return damaged(m, "invalid class, byte order, or version");
        const bool le = data == 1;
        const std::uint16_t type = le ? le16(h, 16) : be16(h, 16);
        const std::string mach = elf_machine(le ? le16(h, 18) : be16(h, 18));
        const char* kind = type == 1   ? "relocatable object"
                           : type == 2 ? "executable"
                           : type == 3 ? "shared object"
                           : type == 4 ? "core dump"
                                       : "file";
        m.description = std::string("ELF ") + (cls == 2 ? "64-bit " : "32-bit ") + kind + " (" + mach + ")";
        m.transforms = branch_filter_for(mach, !le);
        // An executable with an even entry point starts in ARM code; that of Thumb code is odd.
        if (mach == "ARM" && type == 2 && h.size() >= 28 && (le ? u8(h, 24) : u8(h, 27)) % 2 == 0)
            std::ranges::reverse(m.transforms);
        return m;
    }
    const std::uint32_t magic_be = be32(h, 0);
    if (magic_be == 0xfeedface || magic_be == 0xfeedfacf || magic_be == 0xcefaedfe ||
        magic_be == 0xcffaedfe) {
        Match m = make("macho", "Mach-O binary", "application/x-mach-binary", Category::executable,
                       Confidence::high, "Mach-O magic number", "none", "Mach-O load commands and segments");
        if (h.size() >= 8) {
            const bool be = magic_be == 0xfeedface || magic_be == 0xfeedfacf;
            const std::uint32_t cpu = (be ? be32(h, 4) : le32(h, 4)) & 0x00ffffffu;
            const bool is64 = magic_be == 0xfeedfacf || magic_be == 0xcffaedfe;
            if (cpu == 7)
                m.transforms = branch_filter_for(is64 ? "x86-64" : "x86", be);
            else if (cpu == 12)
                m.transforms = branch_filter_for(is64 ? "ARM64" : "ARM", be);
            else if (cpu == 18)
                m.transforms = branch_filter_for("PowerPC", be);
        }
        return m;
    }
    if (magic_be == 0xcafebabe && h.size() >= 8) {
        const std::uint32_t n = be32(h, 4);
        if (n >= 1 && n <= 30)
            return make("macho-fat", "Mach-O universal binary", "application/x-mach-binary",
                        Category::executable, Confidence::high,
                        "fat header with " + std::to_string(n) + " architectures");
        if (be16(h, 6) >= 45)
            return make("java-class", "Java class file", "application/java-vm", Category::executable,
                        Confidence::high, "CAFEBABE with class-file version " + std::to_string(be16(h, 6)));
    }
    if (has(h, 0, {0, 'a', 's', 'm'}) && le32(h, 4) == 1)
        return make("wasm", "WebAssembly module", "application/wasm", Category::executable, Confidence::high,
                    "\\0asm magic, version 1");
    if (has(h, 0, "dex\n") && u8(h, 7) == 0)
        return make("dex", "Android Dalvik executable", "application/vnd.android.dex", Category::executable,
                    Confidence::high, "dex magic with version");
    if (has(h, 0, {'B', 'C', 0xc0, 0xde}))
        return make("llvm-bc", "LLVM bitcode", "application/x-llvm-bitcode", Category::executable,
                    Confidence::high, "bitcode magic");
    return std::nullopt;
}

// ---- media ----

std::optional<Match> detect_image(ByteSpan h, std::uint64_t size) {
    if (has(h, 0, {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a})) {
        Match m = make("png", "PNG image", "image/png", Category::image, Confidence::high,
                       "PNG signature; IHDR chunk CRC valid", "deflate (zlib image data)", "PNG chunks");
        m.transforms = {"deflate-recompress"};
        if (be32(h, 8) != 13 || !has(h, 12, "IHDR") || h.size() < 33 ||
            crc32(h.subspan(12, 17)) != be32(h, 29))
            return damaged(make("png", "PNG image", "image/png", Category::image, Confidence::medium,
                                "PNG signature", "deflate (zlib image data)", "PNG chunks"),
                           "IHDR missing or its CRC does not match");
        return m;
    }
    if (has(h, 0, {0xff, 0xd8, 0xff})) {
        const auto marker = u8(h, 3);
        const bool known = (marker >= 0xe0 && marker <= 0xef) || marker == 0xdb || marker == 0xc0 ||
                           marker == 0xc2 || marker == 0xc4 || marker == 0xfe || marker == 0xdd ||
                           marker == 0xee;
        Match m = make("jpeg", "JPEG image", "image/jpeg", Category::image, Confidence::high,
                       "SOI marker followed by a valid segment", "lossy (JPEG Huffman-coded DCT)",
                       "JPEG marker segments");
        m.transforms = {"jpeg-recompress", "jpeg-jxl"};
        if (!known || be16(h, 4) < 2)
            return damaged(m, "first segment marker or length invalid");
        if (has(h, 6, "JFIF"))
            m.description = "JPEG image (JFIF)";
        if (has(h, 6, "Exif"))
            m.description = "JPEG image (Exif)";
        return m;
    }
    if (has(h, 0, "GIF87a") || has(h, 0, "GIF89a")) {
        Match m = make("gif", "GIF image", "image/gif", Category::image, Confidence::high,
                       "GIF signature with non-zero screen size", "LZW", "GIF blocks");
        if (le16(h, 6) == 0 || le16(h, 8) == 0)
            return damaged(m, "zero logical screen size");
        m.transforms = {"gif-recompress"};
        return m;
    }
    if (has(h, 0, "BM") && h.size() >= 34) {
        const std::uint32_t dib = le32(h, 14);
        if (dib == 12 || dib == 40 || dib == 52 || dib == 56 || dib == 64 || dib == 108 || dib == 124) {
            const std::uint32_t comp = dib >= 40 ? le32(h, 30) : 0;
            Match m = make("bmp", "BMP image", "image/bmp", Category::image,
                           le32(h, 2) == size ? Confidence::high : Confidence::medium,
                           le32(h, 2) == size ? "BM signature; header size and file size field agree"
                                              : "BM signature; valid DIB header size",
                           comp == 0 || comp == 3 ? "none"
                           : comp == 4            ? "embedded JPEG"
                           : comp == 5            ? "embedded PNG"
                                                  : "RLE",
                           "bitmap pixel rows");
            if (comp == 0 || comp == 3)
                m.transforms = {"image-recompress", "delta"};
            return m;
        }
    }
    if ((has(h, 0, {'I', 'I', 42, 0}) && le32(h, 4) >= 8 && le32(h, 4) < size) ||
        (has(h, 0, {'M', 'M', 0, 42}) && be32(h, 4) >= 8 && be32(h, 4) < size)) {
        Match m = make("tiff", "TIFF image", "image/tiff", Category::image, Confidence::high,
                       "TIFF byte-order mark, magic 42, IFD offset inside the file",
                       "varies (none, LZW, deflate, JPEG)", "TIFF IFDs and strips");
        if (has(h, 8, "CR"))
            m.description = "Canon raw image (TIFF-based)";
        return m;
    }
    if (has(h, 0, "RIFF") && has(h, 8, "WEBP")) {
        const bool size_ok = static_cast<std::uint64_t>(le32(h, 4)) + 8 <= size + 1;
        bool lossless = has(h, 12, "VP8L");
        bool animated = false;
        if (has(h, 12, "VP8X") && h.size() >= 30 && le32(h, 16) == 10) {
            animated = (u8(h, 20) & 0x02) != 0;
            if (!animated) {
                for (std::size_t p = 30; p + 8 <= h.size();) {
                    if (has(h, p, "VP8L")) {
                        lossless = true;
                        break;
                    }
                    if (has(h, p, "VP8 ") || has(h, p, "ALPH"))
                        break;
                    const std::uint64_t clen = le32(h, p + 4);
                    const std::uint64_t step = 8 + clen + (clen & 1u);
                    if (step > h.size() - p)
                        break;
                    p += static_cast<std::size_t>(step);
                }
            }
        }
        Match m = make("webp", "WebP image", "image/webp", Category::image,
                       size_ok ? Confidence::high : Confidence::medium, "RIFF WEBP header",
                       lossless   ? "lossless (VP8L)"
                       : animated ? "animated WebP"
                                  : "lossy (VP8)",
                       "RIFF chunks");
        if (!size_ok)
            return damaged(m, "RIFF size exceeds the file size");
        if (lossless && !animated)
            m.transforms = {"webp-recompress"};
        return m;
    }
    if (has(h, 0, "8BPS") && (be16(h, 4) == 1 || be16(h, 4) == 2))
        return make("psd", "Photoshop document", "image/vnd.adobe.photoshop", Category::image,
                    Confidence::high, "8BPS signature with version", "none or RLE per channel",
                    "PSD sections");
    if (has(h, 0, {0, 0, 0, 0x0c, 'J', 'X', 'L', ' ', 0x0d, 0x0a, 0x87, 0x0a})) {
        Match m = make("jxl", "JPEG XL image (container)", "image/jxl", Category::image, Confidence::high,
                       "JPEG XL signature box", "JPEG XL", "ISOBMFF boxes");
        m.transforms = {"jxl-recompress"};
        return m;
    }
    if (has(h, 0, {0xff, 0x0a})) {
        Match m = make("jxl", "JPEG XL image (codestream)", "image/jxl", Category::image, Confidence::low,
                       "2-byte JPEG XL codestream signature", "JPEG XL", "JPEG XL frames");
        m.transforms = {"jxl-recompress"};
        return m;
    }
    if (has(h, 0, {0, 0, 0, 0x0c, 'j', 'P', ' ', ' ', 0x0d, 0x0a, 0x87, 0x0a}))
        return make("jp2", "JPEG 2000 image", "image/jp2", Category::image, Confidence::high,
                    "JP2 signature box", "wavelet (JPEG 2000)");
    if ((has(h, 0, {0, 0, 1, 0}) || has(h, 0, {0, 0, 2, 0})) && le16(h, 4) >= 1 && le16(h, 4) <= 256 &&
        u8(h, 9) == 0)
        return make("ico", "Windows icon or cursor", "image/vnd.microsoft.icon", Category::image,
                    Confidence::medium, "ICONDIR header with a plausible image count",
                    "none or PNG per image");
    if (has(h, 0, "DDS ") && le32(h, 4) == 124)
        return make("dds", "DirectDraw surface texture", "image/vnd-ms.dds", Category::image,
                    Confidence::high, "DDS magic and header size", "varies (often block-compressed)");
    if (has(h, 0, {0x76, 0x2f, 0x31, 0x01}))
        return make("exr", "OpenEXR image", "image/x-exr", Category::image, Confidence::high, "OpenEXR magic",
                    "varies (often zip or PIZ)");
    return std::nullopt;
}

std::optional<Match> detect_av(ByteSpan h, std::uint64_t size, bool head_is_text) {
    if (has(h, 0, "RIFF") && h.size() >= 12) {
        const std::uint64_t riff = static_cast<std::uint64_t>(le32(h, 4)) + 8;
        const bool size_ok = riff <= size + 1;
        if (has(h, 8, "WAVE")) {
            const std::uint16_t fmt = has(h, 12, "fmt ") ? le16(h, 20) : 0;
            Match m =
                make("wav", "WAVE audio", "audio/wav", Category::audio,
                     size_ok ? Confidence::high : Confidence::medium,
                     size_ok ? "RIFF WAVE header; RIFF size within the file" : "RIFF WAVE header",
                     fmt == 1 || fmt == 3 || fmt == 0xfffe ? "none (PCM)" : "codec-specific", "RIFF chunks");
            if (fmt == 1 || fmt == 0xfffe)
                m.transforms = {"wav-takx", "wav-flac", "delta"};
            return size_ok ? m : damaged(m, "RIFF size exceeds the file size");
        }
        if (has(h, 8, "AVI "))
            return make("avi", "AVI video", "video/x-msvideo", Category::video,
                        size_ok ? Confidence::high : Confidence::medium, "RIFF AVI header",
                        "video codec (varies)", "RIFF chunks");
    }
    if (has(h, 4, "ftyp") && be32(h, 0) >= 8 && be32(h, 0) <= size) {
        const std::string brand(reinterpret_cast<const char*>(h.data()) + 8,
                                std::min<std::size_t>(4, h.size() - 8));
        const std::string ev = "ISO base media 'ftyp' box, brand '" + unicode::to_display_utf8(brand) + "'";
        if (brand == "heic" || brand == "heix" || brand == "mif1" || brand == "msf1" || brand == "heim" ||
            brand == "heis" || brand == "hevc")
            return make("heif", "HEIF image", "image/heif", Category::image, Confidence::high, ev, "HEVC");
        if (brand == "avif" || brand == "avis")
            return make("avif", "AVIF image", "image/avif", Category::image, Confidence::high, ev, "AV1");
        if (brand == "M4A " || brand == "M4B " || brand == "M4P ")
            return make("m4a", "MPEG-4 audio", "audio/mp4", Category::audio, Confidence::high, ev,
                        "AAC or ALAC", "ISO BMFF boxes");
        if (brand == "crx ")
            return make("cr3", "Canon raw image (CR3)", "image/x-canon-cr3", Category::image,
                        Confidence::high, ev, "lossless or lossy raw");
        if (brand == "qt  ")
            return make("mov", "QuickTime video", "video/quicktime", Category::video, Confidence::high, ev,
                        "video codec (varies)", "QuickTime atoms");
        return make("mp4", "MPEG-4 video", "video/mp4", Category::video, Confidence::high, ev,
                    "video codec (varies)", "ISO BMFF boxes");
    }
    if (has(h, 0, {0x1a, 0x45, 0xdf, 0xa3})) {
        const bool webm = contains(h, "webm", 64);
        return make(webm ? "webm" : "mkv", webm ? "WebM video" : "Matroska video",
                    webm ? "video/webm" : "video/x-matroska", Category::video, Confidence::high,
                    "EBML header" + std::string(webm ? " with DocType webm" : ""), "video codec (varies)",
                    "EBML elements");
    }
    if (has(h, 0, "FLV") && u8(h, 3) == 1)
        return make("flv", "Flash video", "video/x-flv", Category::video, Confidence::high,
                    "FLV header version 1", "video codec (varies)");
    if (!head_is_text && h.size() > 376 && h[0] == 0x47 && h[188] == 0x47 && h[376] == 0x47 &&
        (h.size() <= 564 || h[564] == 0x47)) {
        // Every TS packet header has a non-zero adaptation_field_control (bits 5..4 of byte 3).
        const bool ts_ok = ((h[3] >> 4) & 3u) != 0 && ((h[191] >> 4) & 3u) != 0 && ((h[379] >> 4) & 3u) != 0;
        if (ts_ok)
            return make("mpeg-ts", "MPEG transport stream", "video/mp2t", Category::video, Confidence::medium,
                        "sync byte at consecutive 188-byte packets with valid TS headers",
                        "video codec (varies)", "188-byte TS packets");
    }
    if (has(h, 0, {0, 0, 1, 0xba}))
        return make("mpeg-ps", "MPEG program stream", "video/mpeg", Category::video, Confidence::medium,
                    "pack start code", "MPEG video");
    if (has(h, 0, {0x30, 0x26, 0xb2, 0x75, 0x8e, 0x66, 0xcf, 0x11}))
        return make("asf", "ASF/WMV/WMA media", "video/x-ms-asf", Category::video, Confidence::high,
                    "ASF header GUID", "Windows Media codec");
    if (has(h, 0, "fLaC") && !head_is_text) {
        Match m = make("flac", "FLAC audio", "audio/flac", Category::audio, Confidence::high,
                       "fLaC signature with a STREAMINFO block", "lossless (FLAC)",
                       "FLAC metadata blocks and frames");
        if ((u8(h, 4) & 0x7f) != 0 || ((u8(h, 5) << 16) | (u8(h, 6) << 8) | u8(h, 7)) != 34)
            return damaged(m, "first metadata block is not STREAMINFO");
        return m;
    }
    if (has(h, 0, "TKX2") && u8(h, 4) == 2)
        return make("takx", "TAK-X audio", "audio/x-takx", Category::audio, Confidence::high,
                    "TKX2 signature with container version 2", "lossless or lossy (TAK-X)", "TKX2 chunks");
    if (has(h, 0, "OggS") && u8(h, 4) == 0) {
        if (contains(h, "OpusHead", 128))
            return make("opus", "Opus audio (Ogg)", "audio/ogg", Category::audio, Confidence::high,
                        "Ogg page with OpusHead", "lossy (Opus)", "Ogg pages");
        if (contains(h, "theora", 128))
            return make("ogv", "Theora video (Ogg)", "video/ogg", Category::video, Confidence::high,
                        "Ogg page with Theora header", "lossy (Theora)", "Ogg pages");
        if (contains(h, "FLAC", 128))
            return make("oga", "FLAC audio (Ogg)", "audio/ogg", Category::audio, Confidence::high,
                        "Ogg page with FLAC header", "lossless (FLAC)", "Ogg pages");
        return make("ogg", "Ogg Vorbis audio", "audio/ogg", Category::audio, Confidence::high,
                    "Ogg page version 0", "lossy (Vorbis)", "Ogg pages");
    }
    if (has(h, 0, "FORM") && (has(h, 8, "AIFF") || has(h, 8, "AIFC"))) {
        const bool aifc = has(h, 8, "AIFC");
        const bool pcm = !aifc || contains(h, "NONE", 128) || contains(h, "twos", 128) ||
                         contains(h, "sowt", 128) || contains(h, "raw ", 128);
        Match m = make("aiff", "AIFF audio", "audio/aiff", Category::audio, Confidence::high,
                       "IFF FORM AIFF header", pcm ? "none (PCM)" : "codec-specific", "IFF chunks");
        if (pcm)
            m.transforms = {"wav-takx", "wav-flac", "delta"};
        return m;
    }
    if (has(h, 0, "MThd") && be32(h, 4) == 6)
        return make("midi", "MIDI sequence", "audio/midi", Category::audio, Confidence::high,
                    "MThd chunk with length 6", "none", "MIDI tracks");
    if (has(h, 0, "ID3") && u8(h, 3) >= 2 && u8(h, 3) <= 4 && (u8(h, 5) & 0x0f) == 0)
        return make("mp3", "MP3 audio (ID3v2 tag)", "audio/mpeg", Category::audio, Confidence::high,
                    "ID3v2 tag header", "lossy (MPEG audio)", "ID3 tag then MPEG audio frames");
    if (h.size() >= 4 && h[0] == 0xff && (h[1] & 0xe0) == 0xe0) {
        const unsigned version = (h[1] >> 3) & 3, layer = (h[1] >> 1) & 3;
        const unsigned bitrate = h[2] >> 4, rate = (h[2] >> 2) & 3;
        if (layer == 0 && (h[1] & 0xf6) == 0xf0)
            return make("aac", "AAC audio (ADTS)", "audio/aac", Category::audio, Confidence::medium,
                        "ADTS frame header", "lossy (AAC)", "ADTS frames");
        // Layer I (layer bits 11) is excluded: FF FE is also the UTF-16LE byte-order mark.
        if (version != 1 && (layer == 1 || layer == 2) && bitrate != 0 && bitrate != 15 && rate != 3) {
            Match m = make("mp3", "MPEG audio", "audio/mpeg", Category::audio, Confidence::medium,
                           "MPEG audio frame header", "lossy (MPEG audio)", "MPEG audio frames");
            if (version == 3 && layer == 1) { // MPEG-1 Layer III: confirm the next frame header
                static constexpr unsigned kbps[] = {0,   32,  40,  48,  56,  64,  80, 96,
                                                    112, 128, 160, 192, 224, 256, 320};
                static constexpr unsigned hz[] = {44100, 48000, 32000};
                const std::size_t len = 144000u * kbps[bitrate] / hz[rate] + ((h[2] >> 1) & 1);
                if (len + 1 < h.size() && h[len] == 0xff && (h[len + 1] & 0xe0) == 0xe0) {
                    m.confidence = Confidence::high;
                    m.evidence += "; next frame header at the computed length";
                }
            }
            return m;
        }
    }
    return std::nullopt;
}

// ---- archives, compression, documents, databases, science, firmware ----

std::optional<Match> detect_other(ByteSpan h, std::uint64_t size, bool head_is_text) {
    if (has(h, 0, {0x9f, 'P', 'K', 'R', 'A', 0x0d, 0x0a, 0x1a}))
        return make("pkra", "Packer archive", "application/x-packer-archive", Category::archive,
                    Confidence::high, "Packer archive header magic", "per-block (see 'packer inspect')",
                    "Packer format v1");
    if (has(h, 0, {'7', 'z', 0xbc, 0xaf, 0x27, 0x1c})) {
        Match m =
            make("7z", "7-Zip archive", "application/x-7z-compressed", Category::archive, Confidence::high,
                 "7z signature with major version 0", "LZMA/LZMA2 (typical)", "7z packed streams and header");
        if (u8(h, 6) != 0)
            return damaged(m, "unsupported major version");
        return m;
    }
    if (has(h, 0, {'R', 'a', 'r', '!', 0x1a, 0x07}))
        return make("rar", u8(h, 6) == 1 ? "RAR 5 archive" : "RAR archive", "application/vnd.rar",
                    Category::archive, Confidence::high, "RAR marker block", "RAR (proprietary)");
    if (h.size() >= 512 && has(h, 257, "ustar")) {
        Match m = make("tar", "TAR archive", "application/x-tar", Category::archive, Confidence::high,
                       "ustar magic; header checksum valid", "none", "512-byte headers and member data");
        m.transforms = {"container-decompose"};
        if (!tar_checksum_ok(h))
            return damaged(m, "header checksum mismatch");
        return m;
    }
    if (tar_checksum_ok(h) && h[0] != 0) {
        Match m =
            make("tar", "TAR archive (pre-POSIX)", "application/x-tar", Category::archive, Confidence::medium,
                 "header checksum valid without ustar magic", "none", "512-byte headers and member data");
        m.transforms = {"container-decompose"};
        return m;
    }
    if (has(h, 0, "MSCF") && le32(h, 4) == 0)
        return make("cab", "Microsoft Cabinet", "application/vnd.ms-cab-compressed", Category::archive,
                    Confidence::high, "MSCF signature with zero reserved field", "MSZIP/LZX (typical)");
    if (has(h, 32769, "CD001")) {
        Match m =
            make("iso9660", "ISO 9660 disc image", "application/x-iso9660-image", Category::archive,
                 Confidence::high, "CD001 volume descriptor at sector 16", "none", "ISO 9660 file system");
        m.transforms = {"container-decompose"};
        return m;
    }
    if (has(h, 0, "!<arch>\n")) {
        const bool deb = has(h, 8, "debian-binary");
        Match m = make(deb ? "deb" : "ar", deb ? "Debian package" : "ar archive (static library)",
                       deb ? "application/vnd.debian.binary-package" : "application/x-archive",
                       deb ? Category::archive : Category::executable, Confidence::high, "ar global header",
                       "none", "ar members");
        m.transforms = {"container-decompose"};
        return m;
    }
    if (has(h, 0, "070701") || has(h, 0, "070702") || has(h, 0, "070707") || le16(h, 0) == 0x71c7) {
        const bool bin_cpio = !has(h, 0, "070701") && !has(h, 0, "070702") && !has(h, 0, "070707");
        Match m = make("cpio", "cpio archive", "application/x-cpio", Category::archive,
                       bin_cpio ? Confidence::low : Confidence::medium, "cpio magic", "none", "cpio members");
        if (has(h, 0, "070701") || has(h, 0, "070702"))
            m.transforms = {"container-decompose"};
        return m;
    }
    if (has(h, 0, "xar!") && !head_is_text) {
        Match m = make("xar", "XAR archive", "application/x-xar", Category::archive, Confidence::high,
                       "xar magic", "zlib (table of contents)");
        m.transforms = {"deflate-recompress"};
        return m;
    }
    if (has(h, 0, {0xed, 0xab, 0xee, 0xdb})) {
        Match m = make("rpm", "RPM package", "application/x-rpm", Category::archive, Confidence::high,
                       "RPM lead magic", "gzip/xz/zstd/lzma payload");
        m.transforms = {"container-decompose", "zstd-recompress",  "xz-recompress",
                        "deflate-recompress",  "bzip2-recompress", "lzma-recompress"};
        return m;
    }
    if (h.size() >= 12 && has(h, 0, "PACK")) {
        // Git packfiles begin with "PACK" followed by a big-endian version (2 or 3:
        // 00 00 00 02 / 00 00 00 03), which as little-endian reads 32 MiB / 48 MiB.
        // Exclude Git packfiles and structurally verify visible Quake PAK entries (D-10).
        const bool looks_like_git_pack = h[4] == 0 && h[5] == 0 && h[6] == 0 && (h[7] == 2 || h[7] == 3);
        const std::uint64_t dir_off = le32(h, 4);
        const std::uint64_t dir_len = le32(h, 8);
        bool struct_ok = !looks_like_git_pack && dir_off >= 12 && dir_len >= 64 && dir_len % 64 == 0 &&
                         dir_off <= size && dir_len <= size - dir_off;
        if (struct_ok && dir_off <= h.size() && h.size() - dir_off >= 64) {
            const std::size_t off = static_cast<std::size_t>(dir_off);
            const std::uint64_t e_off = le32(h, off + 56);
            const std::uint64_t e_len = le32(h, off + 60);
            std::size_t name_len = 0;
            while (name_len < 56 && h[off + name_len] != 0) {
                const std::uint8_t c = h[off + name_len];
                if (c < 0x20 || c > 0x7E) {
                    struct_ok = false;
                    break;
                }
                ++name_len;
            }
            if (name_len == 0 || name_len == 56 || e_off > size || e_len > size - e_off)
                struct_ok = false;
        }
        if (struct_ok) {
            Match m = make("quake-pak", "Quake PAK archive", "application/octet-stream", Category::archive,
                           Confidence::medium, "PACK magic with valid directory offset and size", "none",
                           "Quake PAK directory and entries");
            m.transforms = {"container-decompose"};
            return m;
        }
    }
    if (has(h, 0, std::string_view("MSWIM\0\0\0", 8)))
        return make("wim", "Windows imaging file", "application/x-ms-wim", Category::archive,
                    Confidence::high, "MSWIM magic", "XPRESS/LZX/LZMS");
    if (has(h, 0, "vhdxfile"))
        return make("vhdx", "Hyper-V virtual hard disk image (VHDX)", "application/x-vhdx", Category::archive,
                    Confidence::high, "VHDX file type identifier", "none");
    if (has(h, 0, "conectix"))
        return make("vhd", "Virtual hard disk image", "application/x-vhd", Category::archive,
                    Confidence::high, "VHD footer copy", "none");

    // single-stream compression
    if (has(h, 0, {0x1f, 0x8b, 8})) {
        Match m =
            make("gzip", "gzip-compressed data", "application/gzip", Category::compressed, Confidence::high,
                 "gzip magic, method deflate, reserved flags clear", "deflate", "gzip member");
        m.transforms = {"deflate-recompress"};
        if (u8(h, 3) & 0xe0)
            return damaged(m, "reserved flag bits set");
        return m;
    }
    if (has(h, 0, "BZh") && u8(h, 3) >= '1' && u8(h, 3) <= '9') {
        Match m = make("bzip2", "bzip2-compressed data", "application/x-bzip2", Category::compressed,
                       Confidence::high, "BZh header and block magic", "bzip2 (BWT)");
        m.transforms = {"bzip2-recompress"};
        if (!has(h, 4, {0x31, 0x41, 0x59, 0x26, 0x53, 0x59}) &&
            !has(h, 4, {0x17, 0x72, 0x45, 0x38, 0x50, 0x90}))
            return damaged(m, "no block or end-of-stream magic after the header");
        return m;
    }
    if (has(h, 0, {0xfd, '7', 'z', 'X', 'Z', 0})) {
        Match m = make("xz", "xz-compressed data", "application/x-xz", Category::compressed, Confidence::high,
                       "xz magic; stream flags CRC32 valid", "LZMA2");
        m.transforms = {"xz-recompress"};
        if (h.size() < 12 || u8(h, 6) != 0 || crc32(h.subspan(6, 2)) != le32(h, 8))
            return damaged(m, "stream flags or their CRC32 invalid");
        return m;
    }
    if (has(h, 0, {0x28, 0xb5, 0x2f, 0xfd})) {
        Match m = make("zstd", "Zstandard-compressed data", "application/zstd", Category::compressed,
                       Confidence::high, "zstd frame magic; frame header reserved bit clear", "Zstandard");
        m.transforms = {"zstd-recompress"};
        if (u8(h, 4) & 0x08)
            return damaged(m, "frame header reserved bit set");
        return m;
    }
    if (has(h, 0, {0x04, 0x22, 0x4d, 0x18})) {
        Match m = make("lz4", "LZ4 frame", "application/x-lz4", Category::compressed, Confidence::high,
                       "LZ4 frame magic with version 01", "LZ4");
        m.transforms = {"lz4-recompress"};
        if ((u8(h, 4) >> 6) != 1)
            return damaged(m, "frame version is not 01");
        return m;
    }
    if (has(h, 0, {0xff, 0x06, 0, 0, 's', 'N', 'a', 'P', 'p', 'Y'})) {
        Match m = make("snappy-framed", "Snappy framed data", "application/x-snappy-framed",
                       Category::compressed, Confidence::high, "Snappy stream identifier chunk", "Snappy");
        m.transforms = {"snappy-recompress"};
        return m;
    }
    if (has(h, 0, "LZIP") && u8(h, 4) == 1) {
        Match m = make("lzip", "lzip-compressed data", "application/x-lzip", Category::compressed,
                       Confidence::high, "LZIP magic, version 1", "LZMA");
        m.transforms = {"lzma-recompress"};
        return m;
    }
    if (h.size() >= 3 && has(h, 0, {0x1f, 0x9d}) && (h[2] & 0x60u) == 0 && (h[2] & 0x1fu) >= 9 &&
        (h[2] & 0x1fu) <= 16)
        return make("compress", "Unix compress (.Z) data", "application/x-compress", Category::compressed,
                    Confidence::low, "LZW magic and flags", "LZW");
    if (h.size() >= 13 && h[0] == 0x5d && h[1] == 0 && h[2] == 0) {
        Match m = make("lzma", "LZMA-alone compressed data", "application/x-lzma", Category::compressed,
                       Confidence::low, "typical LZMA properties byte and dictionary size", "LZMA");
        m.transforms = {"lzma-recompress"};
        return m;
    }

    // documents
    if (has(h, 0, "%PDF-") && u8(h, 5) >= '1' && u8(h, 5) <= '9' && u8(h, 6) == '.') {
        Match m = make("pdf", "PDF document", "application/pdf", Category::document, Confidence::high,
                       "%PDF- header with version", "deflate streams (typical)", "PDF objects and streams");
        m.transforms = {"container-decompose", "deflate-recompress"};
        return m;
    }
    if (has(h, 0, {0xd0, 0xcf, 0x11, 0xe0, 0xa1, 0xb1, 0x1a, 0xe1})) {
        Match m = make("ole", "OLE compound file (legacy Office document, MSI)", "application/x-ole-storage",
                       Category::document, Confidence::high, "CFB signature, version and byte-order mark",
                       "none", "FAT-organized sectors");
        if ((le16(h, 26) != 3 && le16(h, 26) != 4) || le16(h, 28) != 0xfffe)
            return damaged(m, "unknown major version or byte-order mark");
        m.transforms = {"container-decompose", "deflate-recompress"};
        return m;
    }
    if (has(h, 0, "AT&TFORM") && has(h, 12, "DJV"))
        return make("djvu", "DjVu document", "image/vnd.djvu", Category::document, Confidence::high,
                    "AT&T FORM with DjVu type", "wavelet/JB2");
    if (has(h, 0, "ITSF") && !head_is_text)
        return make("chm", "Compiled HTML help", "application/vnd.ms-htmlhelp", Category::document,
                    Confidence::high, "ITSF signature", "LZX");

    // databases
    if (has(h, 0, std::string_view("SQLite format 3\0", 16))) {
        const std::uint16_t ps = be16(h, 16);
        Match m =
            make("sqlite", "SQLite database", "application/vnd.sqlite3", Category::database, Confidence::high,
                 "SQLite header; page size is a power of two", "none", "B-tree pages");
        if (!(ps == 1 || (ps >= 512 && (ps & (ps - 1)) == 0)))
            return damaged(m, "invalid page size");
        return m;
    }
    if (has(h, 4, "Standard Jet DB") || has(h, 4, "Standard ACE DB"))
        return make("access", "Microsoft Access database", "application/x-msaccess", Category::database,
                    Confidence::high, "Jet/ACE database signature", "none", "database pages");

    // scientific
    if (has(h, 0, {0x89, 'H', 'D', 'F', 0x0d, 0x0a, 0x1a, 0x0a})) {
        Match m = make("hdf5", "HDF5 data", "application/x-hdf5", Category::scientific, Confidence::high,
                       "HDF5 signature", "per dataset (none or filters)", "HDF5 objects");
        m.transforms = {"deflate-recompress"};
        return m;
    }
    if (has(h, 0, {0x0e, 0x03, 0x13, 0x01}))
        return make("hdf4", "HDF4 data", "application/x-hdf", Category::scientific, Confidence::medium,
                    "HDF4 magic");
    if (has(h, 0, "CDF") && (u8(h, 3) == 1 || u8(h, 3) == 2 || u8(h, 3) == 5))
        return make("netcdf", "NetCDF data (classic)", "application/x-netcdf", Category::scientific,
                    Confidence::high, "CDF magic with version", "none", "header then variables");
    if (has(h, 0, "\x93NUMPY") && u8(h, 6) >= 1 && u8(h, 6) <= 3) {
        Match m = make("npy", "NumPy array", "application/x-npy", Category::scientific, Confidence::high,
                       "NumPy magic with version", "none", "header then array data");
        m.transforms = {"delta"};
        return m;
    }
    if (has(h, 0, "MATLAB 5.0 MAT-file") || has(h, 0, "MATLAB 7.3 MAT-file")) {
        Match m = make("mat", "MATLAB data file", "application/x-matlab-data", Category::scientific,
                       Confidence::high, "MAT-file text header", "per variable (zlib optional)");
        m.transforms = {"deflate-recompress"};
        return m;
    }
    if (has(h, 0, "PAR1") && !head_is_text) {
        Match m =
            make("parquet", "Apache Parquet data", "application/vnd.apache.parquet", Category::scientific,
                 Confidence::medium, "PAR1 magic", "per column chunk (snappy/zstd/gzip typical)");
        m.transforms = {"snappy-recompress", "zstd-recompress", "deflate-recompress", "lz4-recompress"};
        return m;
    }
    if (has(h, 0, std::string_view("ARROW1\0\0", 8))) {
        Match m = make("arrow", "Apache Arrow IPC file", "application/vnd.apache.arrow.file",
                       Category::scientific, Confidence::high, "ARROW1 magic", "none or LZ4/zstd buffers");
        m.transforms = {"zstd-recompress", "lz4-recompress"};
        return m;
    }
    if (has(h, 0, "GRIB") && !head_is_text)
        return make("grib", "GRIB meteorological data", "application/x-grib", Category::scientific,
                    Confidence::medium, "GRIB magic", "packed values");

    // firmware and binary resources
    if (has(h, 0, {0x27, 0x05, 0x19, 0x56}) && h.size() >= 64) {
        std::array<std::uint8_t, 64> hdr{};
        std::copy_n(h.begin(), 64, hdr.begin());
        std::fill_n(hdr.begin() + 4, 4, std::uint8_t{0});
        Match m = make("uimage", "U-Boot image", "application/x-uboot-image", Category::firmware,
                       Confidence::high, "uImage magic; header CRC32 valid", "varies (none, gzip, lzma)");
        m.transforms = {"deflate-recompress", "xz-recompress", "zstd-recompress", "lz4-recompress",
                        "bzip2-recompress"};
        if (crc32(hdr) != be32(h, 4))
            return damaged(m, "header CRC32 mismatch");
        return m;
    }
    if (has(h, 0, {0xd0, 0x0d, 0xfe, 0xed}) && be32(h, 4) >= 40 && be32(h, 4) <= size)
        return make("dtb", "Flattened device tree", "application/x-dtb", Category::firmware, Confidence::high,
                    "FDT magic with total size inside the file");
    if (has(h, 0, "ANDROID!")) {
        Match m = make("android-boot", "Android boot image", "application/x-android-boot", Category::firmware,
                       Confidence::high, "ANDROID! magic", "kernel/ramdisk compression varies");
        m.transforms = {"deflate-recompress", "lz4-recompress", "zstd-recompress", "xz-recompress"};
        return m;
    }
    if ((has(h, 0, "hsqs") || has(h, 0, "sqsh")) && !head_is_text) {
        Match m = make("squashfs", "SquashFS file system image", "application/x-squashfs", Category::firmware,
                       Confidence::medium, "SquashFS magic", "gzip/xz/zstd/lz4 blocks");
        m.transforms = {"zstd-recompress", "xz-recompress", "deflate-recompress", "lz4-recompress"};
        return m;
    }
    if (has(h, 0, {0x45, 0x3d, 0xcd, 0x28})) {
        Match m = make("cramfs", "CramFS file system image", "application/x-cramfs", Category::firmware,
                       Confidence::medium, "CramFS magic", "zlib blocks");
        m.transforms = {"deflate-recompress"};
        return m;
    }
    if (has(h, 40, "_FVH"))
        return make("uefi-fv", "UEFI firmware volume", "application/x-uefi-fv", Category::firmware,
                    Confidence::medium, "_FVH signature at offset 40", "varies");
    if (has(h, 0, "wOFF") || has(h, 0, "wOF2")) {
        const bool woff2 = has(h, 3, "2");
        Match m = make(woff2 ? "woff2" : "woff", "Web font (WOFF)", "font/woff", Category::firmware,
                       Confidence::high, "WOFF signature", woff2 ? "Brotli" : "zlib per table");
        if (!woff2)
            m.transforms = {"deflate-recompress"};
        return m;
    }
    if ((has(h, 0, {0, 1, 0, 0}) || has(h, 0, "OTTO") || has(h, 0, "true")) && be16(h, 4) >= 1 &&
        be16(h, 4) <= 64)
        return make("font", "TrueType/OpenType font", "font/ttf", Category::firmware, Confidence::medium,
                    "sfnt version with a plausible table count", "none", "sfnt tables");
    if (has(h, 0, "ttcf") && !head_is_text)
        return make("ttc", "TrueType font collection", "font/collection", Category::firmware,
                    Confidence::high, "ttcf tag");
    if (has(h, 36, "acsp"))
        return make("icc", "ICC color profile", "application/vnd.iccprofile", Category::firmware,
                    Confidence::medium, "acsp signature at offset 36");
    return std::nullopt;
}

// Checked after standalone signatures: Truevision TGA has no offset-0 magic, so
// we validate the 18-byte header plus either the TGA v2 footer or an exact v1
// raster size.
std::optional<Match> detect_tga(ByteSpan h, std::uint64_t size) {
    if (h.size() < 34)
        return std::nullopt;
    const std::uint8_t id_len = h[0], cmap_type = h[1], img_type = h[2];
    const bool rle = img_type == 10 || img_type == 11;
    if (cmap_type > 1 || (img_type != 2 && img_type != 3 && !rle))
        return std::nullopt;
    const std::uint16_t cmap_first = le16(h, 3), cmap_len = le16(h, 5);
    const std::uint8_t cmap_depth = h[7];
    if (cmap_type == 0) {
        if (cmap_first != 0 || cmap_len != 0 || cmap_depth != 0)
            return std::nullopt;
    } else if (cmap_depth != 15 && cmap_depth != 16 && cmap_depth != 24 && cmap_depth != 32) {
        return std::nullopt;
    }
    const std::uint16_t width = le16(h, 12), height = le16(h, 14);
    const std::uint8_t bpp = h[16], desc = h[17];
    if (width < 4 || height < 4 || (desc & 0xC0u) != 0)
        return std::nullopt;
    if (img_type == 3 || img_type == 11) {
        if (cmap_type != 0 || bpp != 8 || (desc & 0x0Fu) != 0)
            return std::nullopt;
    } else {
        if (bpp != 24 && bpp != 32)
            return std::nullopt;
        const std::uint8_t alpha = desc & 0x0Fu;
        if ((bpp == 24 && alpha != 0) || (bpp == 32 && alpha != 0 && alpha != 8))
            return std::nullopt;
    }
    const std::uint64_t cmap_bytes = cmap_type ? std::uint64_t{cmap_len} * ((cmap_depth + 7u) / 8u) : 0;
    const std::uint64_t data_off = 18ull + id_len + cmap_bytes;
    const std::uint64_t pix_bytes = std::uint64_t{width} * std::uint64_t{height} * (bpp / 8u);
    const bool v2_footer = h.size() == size && h.size() >= 44 &&
                           has(h, h.size() - 18, std::string_view("TRUEVISION-XFILE.\0", 18));
    // Files larger than the 64 KiB head cannot be checked for the tail footer
    // directly; accept uncompressed TGA v2 sizes (26-byte footer + optional
    // developer/extension area) so image-filter can validate the real footer.
    const bool large_v2_size = !rle && h.size() < size && size >= data_off + pix_bytes + 26 &&
                               size - (data_off + pix_bytes) <= (64u << 10);
    if (!v2_footer && !large_v2_size && (rle || data_off + pix_bytes != size))
        return std::nullopt;
    Match m = make("tga", "Truevision TGA image", "image/x-tga", Category::image,
                   v2_footer ? Confidence::high : Confidence::medium,
                   v2_footer       ? "TGA header and TRUEVISION-XFILE footer"
                   : large_v2_size ? "TGA header matching uncompressed raster plus TGA v2 footer"
                                   : "TGA header matching exact file size",
                   rle ? "RLE" : "none", "TGA raster");
    if (!rle)
        m.transforms = {"image-recompress", "delta"};
    return m;
}

// Checked after text and zlib: Brotli has no magic bytes, so probe-decode
// under a small memory cap to detect raw Brotli streams (including unnamed
// container parts).
std::optional<Match> detect_brotli(ByteSpan h, std::uint64_t size) {
    if (h.size() < 8)
        return std::nullopt;
    codecs::CappedAllocator cap(2u << 20);
    struct DecDel {
        void operator()(BrotliDecoderState* s) const noexcept { BrotliDecoderDestroyInstance(s); }
    };
    std::unique_ptr<BrotliDecoderState, DecDel> s(BrotliDecoderCreateInstance(
        &codecs::CappedAllocator::alloc_cb, &codecs::CappedAllocator::free_cb, &cap));
    if (!s)
        return std::nullopt;
    std::array<std::uint8_t, 4096> buf{};
    std::size_t avail_in = h.size();
    const std::uint8_t* next_in = h.data();
    std::size_t produced = 0;
    BrotliDecoderResult res = BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT;
    for (int iters = 0; iters < 4 && res == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT; ++iters) {
        std::size_t avail_out = buf.size();
        std::uint8_t* next_out = buf.data();
        res = BrotliDecoderDecompressStream(s.get(), &avail_in, &next_in, &avail_out, &next_out, nullptr);
        produced += buf.size() - avail_out;
    }
    if (res == BROTLI_DECODER_RESULT_ERROR)
        return std::nullopt;
    const std::size_t consumed = h.size() - avail_in;
    // Require genuine compression gain and non-trivial output so random binary
    // inputs that happen to begin with valid Brotli bits are not misclassified (D-9).
    const bool whole_ok = h.size() == size && res == BROTLI_DECODER_RESULT_SUCCESS && avail_in == 0 &&
                          produced >= 64 && produced > h.size();
    const bool prefix_ok =
        h.size() < size &&
        (res == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT || res == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT) &&
        produced >= 4096 && consumed >= 64 && produced * 10 >= consumed * 11;
    if (!whole_ok && !prefix_ok)
        return std::nullopt;
    Match m = make("brotli", "Brotli-compressed data", "application/x-brotli", Category::compressed,
                   whole_ok ? Confidence::medium : Confidence::low, "Brotli stream decode probe", "brotli");
    m.transforms = {"brotli-recompress"};
    return m;
}

// Checked after text: only two header bytes to go on.
std::optional<Match> detect_zlib(ByteSpan h) {
    if (h.size() >= 2 && h[0] == 0x78 && ((h[0] << 8) | h[1]) % 31 == 0 && !(h[1] & 0x20)) {
        Match m = make("zlib", "zlib-compressed data", "application/zlib", Category::compressed,
                       Confidence::low, "2-byte zlib header with a valid check value", "deflate");
        m.transforms = {"deflate-recompress"};
        return m;
    }
    return std::nullopt;
}

// ---- text ----

struct TextInfo {
    bool is_text = false;
    std::string encoding;
};

TextInfo text_info(ByteSpan h, bool truncated) {
    TextInfo t;
    if (h.empty())
        return t;
    if (has(h, 0, {0xef, 0xbb, 0xbf}))
        t.encoding = "UTF-8 with BOM";
    if (has(h, 0, {0xff, 0xfe}) || has(h, 0, {0xfe, 0xff})) {
        t.is_text = h.size() % 2 == 0 || truncated;
        t.encoding = h[0] == 0xff ? "UTF-16LE" : "UTF-16BE";
        return t;
    }
    // UTF-16 without BOM: mostly zero bytes at one parity.
    if (h.size() >= 64) {
        std::size_t even0 = 0, odd0 = 0;
        for (std::size_t i = 0; i + 1 < h.size(); i += 2) {
            even0 += h[i] == 0;
            odd0 += h[i + 1] == 0;
        }
        const std::size_t pairs = h.size() / 2;
        if (odd0 * 10 >= pairs * 9 && even0 * 50 < pairs)
            return {true, "UTF-16LE (no BOM)"};
        if (even0 * 10 >= pairs * 9 && odd0 * 50 < pairs)
            return {true, "UTF-16BE (no BOM)"};
    }
    // One NUL terminating a whole file (Windows writes one after the text of
    // its RTF license files) is not part of the text.
    std::size_t end = h.size();
    if (!truncated && end > 1 && h[end - 1] == 0)
        --end;
    std::size_t bad = 0, high = 0;
    for (std::size_t i = 0; i < end;) {
        const std::uint8_t c = h[i];
        if (c < 0x80) {
            if (c == 0)
                return t;
            if (c < 0x20 && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v' && c != 0x1b)
                ++bad;
            ++i;
            continue;
        }
        const std::size_t n = (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0;
        if (n == 0 || (n == 2 && c < 0xc2) || c > 0xf4) {
            ++bad;
            ++i;
            continue;
        }
        if (i + n > end) {
            if (!truncated)
                ++bad; // sequence cut off by the end of the file
            break;
        }
        bool ok = true;
        for (std::size_t k = 1; k < n; ++k)
            ok = ok && (h[i + k] & 0xc0) == 0x80;
        if (ok) {
            ++high;
            i += n;
        } else {
            ++bad;
            ++i;
        }
    }
    t.is_text = bad * 100 <= end;
    if (t.is_text) {
        if (t.encoding.empty())
            t.encoding = high ? "UTF-8" : "ASCII";
        return t;
    }
    // Legacy single-byte 8-bit text (CP1252, ISO-8859-1, CP1251, KOI8-R, ...):
    // no NUL (already returned above), <= 1% non-whitespace C0 controls,
    // high bytes present, whitespace/punctuation consistent with prose, and
    // entropy below compressed/random binary data.
    std::size_t c0_bad = 0, high_bytes = 0, ws = 0, ascii_print = 0;
    for (std::size_t i = 0; i < end; ++i) {
        const std::uint8_t c = h[i];
        if (c == 0)
            return t;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f')
            ++ws;
        else if (c < 0x20 || c == 0x7f)
            ++c0_bad;
        else if (c < 0x7f)
            ++ascii_print;
        else
            ++high_bytes;
    }
    const bool plausible_8bit = high_bytes > 0 && c0_bad * 100 <= end &&
                                (end < 32 ? (c0_bad == 0 && ws >= 1)
                                          : (ws * 100 >= end * 2 && (ws + ascii_print) * 100 >= end * 5 &&
                                             entropy(h.first(end)) < 7.2));
    if (plausible_8bit) {
        t.is_text = true;
        t.encoding = "8-bit text";
    }
    return t;
}

std::size_t skip_ws(ByteSpan h, std::size_t i) {
    if (has(h, 0, {0xef, 0xbb, 0xbf}) && i == 0)
        i = 3;
    while (i < h.size() && (h[i] == ' ' || h[i] == '\t' || h[i] == '\r' || h[i] == '\n'))
        ++i;
    return i;
}

bool istarts(ByteSpan h, std::size_t i, std::string_view s) {
    if (i > h.size() || s.size() > h.size() - i)
        return false;
    for (std::size_t k = 0; k < s.size(); ++k) {
        char c = static_cast<char>(h[i + k]);
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        if (c != s[k])
            return false;
    }
    return true;
}

bool consistent_delimiters(ByteSpan h, char delim) {
    std::vector<std::size_t> counts;
    std::size_t n = 0;
    for (std::size_t i = 0; i < h.size() && counts.size() < 10; ++i) {
        if (h[i] == static_cast<std::uint8_t>(delim))
            ++n;
        if (h[i] == '\n') {
            counts.push_back(n);
            n = 0;
        }
    }
    if (counts.size() < 2 || counts[0] == 0)
        return false;
    return std::all_of(counts.begin(), counts.end(), [&](std::size_t c) { return c == counts[0]; });
}

// UTF-16 text as one byte per code unit, so the 8-bit text rules apply to
// it: code units below 0x80 keep their value, others become '?'.
Bytes narrow_utf16(ByteSpan h, std::string_view encoding) {
    const bool le = encoding.starts_with("UTF-16LE");
    std::size_t i = has(h, 0, {0xff, 0xfe}) || has(h, 0, {0xfe, 0xff}) ? 2 : 0;
    Bytes out;
    out.reserve(h.size() / 2);
    for (; i + 1 < h.size(); i += 2) {
        const unsigned u = le ? h[i] | (h[i + 1] << 8) : (h[i] << 8) | h[i + 1];
        out.push_back(u < 0x80 ? static_cast<std::uint8_t>(u) : static_cast<std::uint8_t>('?'));
    }
    return out;
}

std::optional<Match> detect_text(ByteSpan h, std::uint64_t size, const std::string& ext) {
    const bool truncated = size > h.size();
    const TextInfo t = text_info(h, truncated);
    if (!t.is_text)
        return std::nullopt;
    const std::string enc = t.encoding;
    auto text = [&](std::string key, std::string desc, std::string mime, Category cat, Confidence conf,
                    const std::string& evidence) {
        return make(std::move(key), std::move(desc), std::move(mime), cat, conf,
                    evidence + "; " + enc + " text");
    };
    if (enc.starts_with("UTF-16"))
        return text("text-utf16", "UTF-16 text", "text/plain", Category::text, Confidence::medium,
                    "byte-order mark or zero-byte pattern");
    const std::size_t i = skip_ws(h, 0);
    if (has(h, 0, "SIMPLE  ="))
        return text("fits", "FITS scientific data", "application/fits", Category::scientific,
                    u8(h, 29) == 'T' ? Confidence::high : Confidence::medium, "FITS primary header card");
    if (has(h, i, "{\\rtf"))
        return text("rtf", "Rich Text Format document", "application/rtf", Category::document,
                    Confidence::high, "{\\rtf header");
    if (has(h, i, "%!PS"))
        return text("postscript", "PostScript document", "application/postscript", Category::document,
                    Confidence::high, "%!PS header");
    if (has(h, i, "<?xml") || has(h, i, "<svg") || istarts(h, i, "<!doctype html") ||
        istarts(h, i, "<html")) {
        // HTML before SVG: a page may contain inline svg elements.
        if (istarts(h, i, "<!doctype html") || istarts(h, i, "<html") || contains(h, "<html", 1024))
            return text("html", "HTML document", "text/html", Category::structured, Confidence::high,
                        "HTML markup");
        if (contains(h, "<svg", 4096))
            return text("svg", "SVG image", "image/svg+xml", Category::image, Confidence::high,
                        "XML with an svg root");
        return text("xml", "XML document", "application/xml", Category::structured, Confidence::high,
                    "XML declaration");
    }
    if (i < h.size() && (h[i] == '{' || h[i] == '[')) {
        const std::size_t j = skip_ws(h, i + 1);
        auto json_kw = [&](std::string_view kw) {
            if (!has(h, j, kw))
                return false;
            const std::size_t after = j + kw.size();
            if (after >= h.size())
                return true;
            const std::uint8_t c = h[after];
            return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == ']' || c == '}' ||
                   c == ':';
        };
        const bool plausible = j < h.size() && (h[j] == '"' || h[j] == '{' || h[j] == '[' || h[j] == ']' ||
                                                h[j] == '}' || (h[j] >= '0' && h[j] <= '9') || h[j] == '-' ||
                                                json_kw("true") || json_kw("false") || json_kw("null"));
        if (plausible && ext != "c" && ext != "cpp")
            return text("json", "JSON data", "application/json", Category::structured, Confidence::medium,
                        "begins with a JSON value");
    }
    if (h.size() > 11 && h[0] == ':') {
        bool hex = true;
        for (std::size_t k = 1; k < 11; ++k)
            hex = hex && std::isxdigit(h[k]) != 0;
        if (hex)
            return text("ihex", "Intel HEX firmware image", "text/x-hex", Category::firmware,
                        Confidence::medium, "Intel HEX record syntax");
    }
    if (h.size() > 4 && h[0] == 'S' && h[1] >= '0' && h[1] <= '9' && std::isxdigit(h[2]) != 0 &&
        std::isxdigit(h[3]) != 0)
        return text("srec", "Motorola S-record firmware image", "text/x-srecord", Category::firmware,
                    Confidence::low, "S-record syntax");
    if (has(h, 0, "#!"))
        return text("script", "Script (shebang)", "text/x-script", Category::source_code, Confidence::medium,
                    "#! interpreter line");
    if (const TextFormat* f = text_format_for(ext, "text"))
        return text(std::string(f->key), std::string(f->description), std::string(f->mime), f->category,
                    Confidence::medium, "text content with the ." + ext + " extension");
    for (char d : {',', '\t', ';'})
        if (consistent_delimiters(h, d))
            return text(d == '\t' ? "tsv" : "csv",
                        d == '\t' ? "Tab-separated values" : "Delimiter-separated values",
                        d == '\t' ? "text/tab-separated-values" : "text/csv", Category::structured,
                        Confidence::medium, "consistent field delimiters on the first lines");
    if (ext == "yaml" || ext == "yml" || ext == "toml" || ext == "ini" || ext == "cfg" || ext == "conf")
        return text(ext == "yml" ? "yaml" : ext, "Configuration text (." + ext + ")", "text/plain",
                    Category::structured, Confidence::medium, "text content with a configuration extension");
    if (ext == "md" || ext == "markdown" || ext == "rst" || ext == "tex")
        return text(ext, "Markup text (." + ext + ")", "text/plain", Category::text, Confidence::medium,
                    "text content with a markup extension");
    // Markup without an XML declaration: an element or comment first, and an
    // end tag or empty-element tag in the head.
    if (i + 1 < h.size() && h[i] == '<' && (std::isalpha(h[i + 1]) != 0 || has(h, i, "<!--")) &&
        (contains(h, "</") || contains(h, "/>"))) {
        if (ext == "html" || ext == "htm")
            return text("html", "HTML document", "text/html", Category::structured, Confidence::medium,
                        "markup with the ." + ext + " extension");
        return text("xml", "XML document", "application/xml", Category::structured, Confidence::medium,
                    "markup beginning with an element, without an XML declaration");
    }
    return text("text", "Plain text", "text/plain", Category::text, Confidence::medium,
                "printable characters with valid encoding");
}

// Extension hints, used only when the content is inconclusive and to flag
// disagreement with the content.
struct ExtHint {
    std::string_view ext, key, description;
    Category category;
};
constexpr ExtHint kExtHints[] = {
    {"mp3", "mp3", "MP3 audio", Category::audio},
    {"aac", "aac", "AAC audio", Category::audio},
    {"jpg", "jpeg", "JPEG image", Category::image},
    {"jpeg", "jpeg", "JPEG image", Category::image},
    {"png", "png", "PNG image", Category::image},
    {"gif", "gif", "GIF image", Category::image},
    {"mp4", "mp4", "MPEG-4 video", Category::video},
    {"mkv", "mkv", "Matroska video", Category::video},
    {"zip", "zip", "ZIP archive", Category::archive},
    {"7z", "7z", "7-Zip archive", Category::archive},
    {"gz", "gzip", "gzip data", Category::compressed},
    {"xz", "xz", "xz data", Category::compressed},
    {"zst", "zstd", "Zstandard data", Category::compressed},
    {"br", "brotli", "Brotli data", Category::compressed},
    {"bz2", "bzip2", "bzip2 data", Category::compressed},
    {"exe", "pe", "Windows executable", Category::executable},
    {"dll", "pe", "Windows DLL", Category::executable},
    {"so", "elf", "shared object", Category::executable},
    {"obj", "coff", "COFF object file", Category::executable},
    {"lib", "ar", "static library", Category::executable},
    {"pdf", "pdf", "PDF document", Category::document},
    {"db", "database", "database file", Category::database},
    {"sqlite", "sqlite", "SQLite database", Category::database},
    {"bin", "bin", "binary data", Category::binary},
    {"img", "firmware", "disk or firmware image", Category::firmware},
    {"raw", "raw", "raw data", Category::binary},
    {"txt", "text", "Plain text", Category::text},
    {"json", "json", "JSON data", Category::structured},
    {"xml", "xml", "XML document", Category::structured},
    {"csv", "csv", "CSV data", Category::structured},
    {"html", "html", "HTML document", Category::structured},
};

bool textual(Category c) {
    return c == Category::text || c == Category::source_code || c == Category::structured;
}

std::vector<std::string> codecs_for(const Classification& c) {
    std::vector<std::string> out;
    if (c.compressibility == Compressibility::none)
        out.emplace_back("store");
    for (const std::string_view k : codec_preference(content_group(c)))
        out.emplace_back(k);
    return out;
}

void append_unique(std::vector<std::string>& v, std::string_view key) {
    if (std::find(v.begin(), v.end(), key) == v.end())
        v.emplace_back(key);
}

// Scans the inspected head of non-text binary, archive, firmware, scientific,
// and database containers for embedded Zstandard, LZ4, XZ, bzip2, and gzip
// frames using multi-byte headers and structural/checksum checks so binary
// containers (.pak, .bundle, .wad, RPM, Parquet, SquashFS, etc.) are routed
// to the corresponding stream rebuilders (D-0085).
void append_embedded_streams(ByteSpan h, Category cat, std::vector<std::string>& transforms) {
    if (cat != Category::binary && cat != Category::archive && cat != Category::firmware &&
        cat != Category::scientific && cat != Category::database)
        return;
    for (std::size_t pos = 1; pos + 6 <= h.size(); ++pos) {
        const std::uint8_t b0 = h[pos];
        if (b0 == 0x28 && has(h, pos, {0x28, 0xb5, 0x2f, 0xfd}) && (h[pos + 4] & 0x0b) == 0 &&
            ((h[pos + 4] & 0x20) != 0 || (h[pos + 5] >> 3) <= 23)) {
            append_unique(transforms, "zstd-recompress");
        } else if (b0 == 0x04 && pos + 7 <= h.size() && has(h, pos, {0x04, 0x22, 0x4d, 0x18})) {
            const std::uint8_t flg = h[pos + 4], bd = h[pos + 5];
            const std::size_t hlen = 2 + ((flg & 0x08) ? 8 : 0);
            if ((flg >> 6) == 1 && (flg & 0x03) == 0 && (bd & 0x8f) == 0 && ((bd >> 4) & 0x07) >= 4 &&
                pos + 4 + hlen + 1 <= h.size() &&
                ((xxh32(h.subspan(pos + 4, hlen), 0) >> 8) & 0xffu) == h[pos + 4 + hlen]) {
                append_unique(transforms, "lz4-recompress");
            }
        } else if (b0 == 0xfd && pos + 12 <= h.size() && has(h, pos, {0xfd, '7', 'z', 'X', 'Z', 0}) &&
                   h[pos + 6] == 0 && (h[pos + 7] & 0xf0) == 0 &&
                   crc32(h.subspan(pos + 6, 2)) == le32(h, pos + 8)) {
            append_unique(transforms, "xz-recompress");
        } else if (b0 == 'B' && pos + 10 <= h.size() && has(h, pos, "BZh") && h[pos + 3] >= '1' &&
                   h[pos + 3] <= '9' &&
                   (has(h, pos + 4, {0x31, 0x41, 0x59, 0x26, 0x53, 0x59}) ||
                    has(h, pos + 4, {0x17, 0x72, 0x45, 0x38, 0x50, 0x90}))) {
            append_unique(transforms, "bzip2-recompress");
        } else if (b0 == 0x1f && pos + 18 <= h.size() && has(h, pos, {0x1f, 0x8b, 8}) &&
                   (h[pos + 3] & 0xe0) == 0 && (h[pos + 8] == 0 || h[pos + 8] == 2 || h[pos + 8] == 4) &&
                   (h[pos + 9] <= 19 || h[pos + 9] == 255)) {
            append_unique(transforms, "deflate-recompress");
        } else if (b0 == 0xff && pos + 14 <= h.size() &&
                   has(h, pos, {0xff, 0x06, 0, 0, 's', 'N', 'a', 'P', 'p', 'Y'})) {
            append_unique(transforms, "snappy-recompress");
        } else if (b0 == 'L' && pos + 26 <= h.size() && has(h, pos, "LZIP") && h[pos + 4] == 1 &&
                   (h[pos + 5] & 0x1fu) >= 12 && (h[pos + 5] & 0x1fu) <= 28) {
            append_unique(transforms, "lzma-recompress");
        }
    }
}

bool compression_varies(const Classification& c) noexcept {
    return c.existing_compression.starts_with("varies");
}

// The width in bytes of `bits`, when a compressor can make something of it.
std::uint8_t unit_of_bits(std::uint64_t bits) {
    return bits % 8 == 0 && bits >= 8 && bits <= 128 ? static_cast<std::uint8_t>(bits / 8) : std::uint8_t{0};
}

// Classification::unit and unit_bytes of plain data in `format`.
std::pair<Classification::Unit, std::uint8_t> unit_of(std::string_view format, ByteSpan h) {
    using Unit = Classification::Unit;
    constexpr std::pair<Unit, std::uint8_t> none{Unit::none, std::uint8_t{0}};
    if (format == "wav")
        return {Unit::sample,
                has(h, 12, "fmt ") && h.size() >= 36 ? unit_of_bits(le16(h, 34)) : std::uint8_t{0}};
    if (format == "aiff") {
        for (std::size_t i = 12; i + 16 <= std::min<std::size_t>(h.size(), 4096); i += 2)
            if (has(h, i, "COMM"))
                return {Unit::sample, unit_of_bits(be16(h, i + 14))};
        return none;
    }
    if (format == "bmp")
        return {Unit::pixel, le32(h, 14) >= 40 ? unit_of_bits(le16(h, 28)) : std::uint8_t{0}};
    if (format == "tga")
        return {Unit::pixel, unit_of_bits(u8(h, 16))};
    if (format == "ppm-binary")
        return {Unit::pixel, has(h, 0, "P6") ? std::uint8_t{3} : std::uint8_t{0}};
    if (format == "npy") {
        // The header names the type like 'descr': '<f8'; a record of several fields has a list there.
        const std::size_t n = std::min<std::size_t>(h.size(), 256);
        const std::string_view s(reinterpret_cast<const char*>(h.data()), n);
        const std::size_t at = s.find("'descr': '");
        if (at == std::string_view::npos || at + 13 > n ||
            std::string_view("iufc").find(s[at + 11]) == s.npos)
            return none;
        const std::string_view digits = s.substr(at + 12, 2);
        const unsigned tens = static_cast<unsigned>(digits[0]) - '0';
        const unsigned ones = digits.size() > 1 ? static_cast<unsigned>(digits[1]) - '0' : 10;
        return {s[at + 11] == 'i' || s[at + 11] == 'u' ? Unit::integer : Unit::real,
                tens > 9 ? std::uint8_t{0} : unit_of_bits(8ull * (ones > 9 ? tens : tens * 10 + ones))};
    }
    return none;
}

} // namespace

Classification classify(ByteSpan head, std::uint64_t file_size, std::string_view name) {
    const ByteSpan h = head.first(std::min(head.size(), kHeadBytes));
    const std::string ext = extension_of(name);
    Classification c;
    c.inspected_bytes = h.size();
    c.entropy = entropy(h);

    std::optional<Match> m;
    std::string base_key;
    bool text_content = false, utf16_text = false;
    if (h.empty()) {
        m = make("empty", "Empty file", "application/x-empty", Category::binary, Confidence::high,
                 "zero length");
    } else {
        const TextInfo ti = text_info(h, file_size > h.size());
        const bool head_is_text = ti.is_text;
        m = detect_executable(h, head_is_text);
        if (!m)
            m = detect_zip(h, file_size);
        if (!m)
            m = detect_image(h, file_size);
        if (!m)
            m = detect_av(h, file_size, head_is_text);
        if (!m)
            m = detect_other(h, file_size, head_is_text);
        if (!m)
            m = detect_coff(h, file_size);
        if (!m)
            if (const Signature* s = match_signature(h, "")) {
                if (head_is_text && textual_signature(*s))
                    s = match_signature(h, "", true);
                if (s) {
                    text_content = head_is_text;
                    m = make(std::string(s->key), std::string(s->description), std::string(s->mime),
                             s->category, s->confidence, "signature " + std::string(s->pattern),
                             std::string(s->compression));
                }
            }
        if (!m)
            m = detect_tga(h, file_size);
        const bool by_text = !m;
        // The bytes the text rules read: the head, or UTF-16 text narrowed
        // to one byte per code unit.
        Bytes narrowed;
        ByteSpan th = h;
        if (!m) {
            if (ti.is_text && ti.encoding.starts_with("UTF-16")) {
                narrowed = narrow_utf16(h, ti.encoding);
                if (auto n = detect_text(narrowed, file_size / 2, ext)) {
                    th = narrowed;
                    if (n->key != "text") {
                        n->evidence =
                            n->evidence.substr(0, n->evidence.rfind("; ")) + "; " + ti.encoding + " text";
                        m = std::move(n);
                    }
                }
            }
        }
        if (!m)
            m = detect_text(h, file_size, ext);
        text_content = text_content || (by_text && m);
        utf16_text = by_text && m && ti.encoding.starts_with("UTF-16");
        // Text that no structure-specific branch claimed: plain text,
        // delimited text, and the text formats chosen by extension.
        static constexpr std::string_view kTextStructures[] = {"json", "xml",        "html", "svg",  "script",
                                                               "rtf",  "postscript", "fits", "ihex", "srec"};
        const bool plain_text = by_text && m &&
                                std::find(std::begin(kTextStructures), std::end(kTextStructures), m->key) ==
                                    std::end(kTextStructures);
        if (!m)
            m = detect_zlib(h);
        if (!m)
            m = detect_brotli(h, file_size);
        if (m)
            base_key = m->key;
        // A signature or text format that names the detected container or
        // text more exactly.
        if (m && !m->damaged) {
            const Signature* s = match_signature(th, m->key);
            if (!s && plain_text && m->key != "text")
                s = match_signature(th, "text");
            if (s) {
                m->key = s->key;
                m->description = s->description;
                m->mime = s->mime;
                m->category = s->category;
                m->confidence = std::min(m->confidence, s->confidence);
                if (s->compression != "none")
                    m->compression = s->compression;
                m->evidence += "; signature " + std::string(s->pattern);
            } else if (m->key == "json" || m->key == "xml") {
                if (const TextFormat* f = text_format_for(ext, m->key)) {
                    m->key = f->key;
                    m->description = f->description;
                    m->mime = f->mime;
                    m->category = f->category;
                    m->evidence += "; ." + ext + " extension";
                }
            }
        }
    }
    struct Hint {
        std::string key, description;
        Category category;
    };
    std::optional<Hint> hint;
    for (const auto& e : kExtHints)
        if (e.ext == ext)
            hint = Hint{std::string(e.key), std::string(e.description), e.category};
    if (!hint)
        if (const Signature* s = signature_for_extension(ext))
            hint = Hint{std::string(s->key), std::string(s->description), s->category};
    if (!m && hint) {
        m = make(hint->key, hint->description + " (by extension)", "application/octet-stream", hint->category,
                 Confidence::hint, "no content signature matched; extension ." + ext);
        if (hint->category == Category::compressed || hint->category == Category::audio ||
            hint->category == Category::video)
            m->compression = "assumed (by extension)";
    }
    if (m) {
        if (!m->damaged && !m->encrypted && m->transforms.empty()) {
            if (m->key == "quake-pak" || m->key == "doom-iwad" || m->key == "godot-pck")
                m->transforms = {"container-decompose"};
            else if (m->key == "pgm-binary" || m->key == "ppm-binary")
                m->transforms = {"image-recompress", "delta"};
            else if (m->key == "brotli")
                m->transforms = {"brotli-recompress"};
            else if (m->key == "lzma" || m->key == "lzip")
                m->transforms = {"lzma-recompress"};
            else if (m->key == "snappy-framed")
                m->transforms = {"snappy-recompress"};
        }
        c.format = m->key;
        c.base_format = base_key.empty() ? m->key : base_key;
        c.description = m->description;
        c.mime = m->mime;
        c.category = m->category;
        c.confidence = m->confidence;
        c.evidence = m->evidence;
        c.structure = m->structure;
        c.existing_compression = m->compression;
        c.recommended_transforms = m->transforms;
        c.text_content = text_content;
        if (!m->damaged && !m->encrypted && m->compression.starts_with("none"))
            std::tie(c.unit, c.unit_bytes) = unit_of(base_key.empty() ? m->key : base_key, h);
        if (utf16_text)
            std::tie(c.unit, c.unit_bytes) = std::pair{Classification::Unit::utf16, std::uint8_t{2}};
        if (c.unit_bytes == 0)
            c.unit = Classification::Unit::none;
        if (c.text_content && c.unit == Classification::Unit::none && (ext == "csv" || ext == "tsv"))
            c.unit = Classification::Unit::cell;
    } else {
        c.evidence = "no signature, structure, or text pattern matched";
        c.existing_compression = "unknown";
    }
    if (!h.empty() && c.format != "empty" && c.format != "pkra" && !c.text_content &&
        !(m && (m->damaged || m->encrypted))) {
        append_embedded_streams(h, c.category, c.recommended_transforms);
    }
    if (c.text_content && !(m && (m->damaged || m->encrypted)) &&
        transforms::has_base64_run(head.first(std::min(head.size(), kBase64HeadBytes))))
        append_unique(c.recommended_transforms, "base64-decode");
    if ((c.base_format == "csv" || c.base_format == "tsv" || c.base_format == "json") &&
        transforms::has_columns(head, file_size))
        append_unique(c.recommended_transforms, "columns");
    if (hint && m && m->confidence != Confidence::hint && hint->category != c.category &&
        !(textual(hint->category) && (textual(c.category) || c.text_content)) && c.format != "empty") {
        c.extension_mismatch = true;
        c.evidence += "; content contradicts the ." + ext + " extension";
    }

    // Compressibility from order-0 entropy, adjusted for existing compression.
    const bool precompressed =
        c.existing_compression != "none" && !c.existing_compression.starts_with("none") &&
        c.existing_compression != "unknown" && !c.existing_compression.starts_with("stored");
    // A TIFF or DICOM file may hold plain pixels: only its bytes can tell.
    const bool settled = precompressed && !compression_varies(c);
    const double e = c.entropy;
    if (c.format == "empty" || e >= 7.9 || (settled && e >= 7.5)) {
        c.compressibility = Compressibility::none;
    } else if (settled || e >= 7.2) {
        c.compressibility = Compressibility::low;
    } else if (e >= 5.5) {
        c.compressibility = Compressibility::medium;
    } else {
        c.compressibility = Compressibility::high;
    }
    // Heuristic ratio: order-0 entropy scaled by how much context modeling
    // typically adds for the category. Labeled heuristic wherever shown.
    const double factor = textual(c.category) || c.text_content ? 0.55
                          : c.category == Category::executable  ? 0.75
                                                                : 0.85;
    c.estimated_ratio = c.compressibility == Compressibility::none ? 1.0
                        : settled                                  ? 0.97
                                                                   : std::clamp(e / 8.0 * factor, 0.02, 1.0);
    c.candidate_codecs = codecs_for(c);

    auto has_transform = [&](std::string_view key) {
        return std::find(c.recommended_transforms.begin(), c.recommended_transforms.end(), key) !=
               c.recommended_transforms.end();
    };
    if (m && m->encrypted) {
        c.risk = Risk::medium;
        c.risk_reason = "encrypted content: transformations cannot apply; generic compression gains nothing";
    } else if (m && m->damaged) {
        c.risk = Risk::medium;
        c.risk_reason = "signature matched but the structure check failed (truncated or damaged); generic "
                        "compression only";
    } else if (c.extension_mismatch) {
        c.risk = Risk::medium;
        c.risk_reason = "content does not match the extension; classified by content";
    } else if (has_transform("container-decompose") && precompressed) {
        c.risk = Risk::high;
        c.risk_reason = "nested compressed content: decomposition must bound expansion and depth";
    } else if (has_transform("deflate-recompress") || has_transform("jpeg-recompress") ||
               has_transform("bzip2-recompress") || has_transform("zstd-recompress") ||
               has_transform("lz4-recompress") || has_transform("xz-recompress") ||
               has_transform("brotli-recompress") || has_transform("snappy-recompress") ||
               has_transform("lzma-recompress") || has_transform("webp-recompress") ||
               has_transform("jxl-recompress")) {
        c.risk = Risk::medium;
        c.risk_reason = "gains depend on exact re-encoding of existing compressed streams";
    } else {
        c.risk = Risk::low;
        c.risk_reason = "generic compression";
    }
    return c;
}

std::string_view content_group(const Classification& c) noexcept {
    const bool varies = compression_varies(c);
    if (c.compressibility == Compressibility::none ||
        (c.compressibility == Compressibility::low && c.existing_compression != "none" &&
         !c.existing_compression.starts_with("none") && !varies))
        return "compressed";
    // A small one is not worth a block of its own.
    if (varies && c.inspected_bytes >= kHeadBytes)
        return "mixed";
    if (c.format == "columns")
        return "columns";
    if (textual(c.category) || c.text_content)
        return "text";
    if (c.format == "coff" || c.format == "ar")
        return "object";
    if (c.category == Category::executable)
        return "executable";
    if (c.format == "pixels")
        return "pixels";
    return "binary";
}

bool holds_text(std::string_view group) noexcept {
    return group == "text" || group == "columns";
}

Classification pixel_classification() {
    Classification c;
    c.format = c.base_format = "pixels";
    c.description = "Palette indices of a picture";
    c.confidence = Confidence::high;
    c.evidence = "unpacked by a transform";
    c.existing_compression = "none";
    return c;
}

std::span<const std::string_view> codec_preference(std::string_view group) noexcept {
    static constexpr std::string_view text[] = {"ppmd",      "bsc",     "lzma2", "lzma", "kanzi",
                                                "brotli",    "zstd",    "bzip2", "zpaq", "zopfli",
                                                "deflate64", "deflate", "lzfse", "lz4",  "snappy"};
    static constexpr std::string_view exe[] = {"lzma2", "lzma", "zstd",   "brotli",    "bsc",
                                               "kanzi", "zpaq", "zopfli", "deflate64", "deflate",
                                               "lzfse", "lz4",  "snappy", "ppmd",      "bzip2"};
    static constexpr std::string_view packed[] = {"lz4",       "zstd",   "snappy", "lzfse", "deflate",
                                                  "deflate64", "brotli", "lzma2",  "lzma",  "bzip2",
                                                  "bsc",       "ppmd",   "kanzi",  "zpaq",  "zopfli"};
    static constexpr std::string_view general[] = {"lzma2",     "lzma",    "zstd",  "bsc",   "ppmd",
                                                   "kanzi",     "brotli",  "zpaq",  "bzip2", "zopfli",
                                                   "deflate64", "deflate", "lzfse", "lz4",   "snappy"};
    if (holds_text(group))
        return text;
    if (group == "executable" || group == "object")
        return exe;
    if (group == "compressed")
        return packed;
    return general;
}

std::string_view transform_method(std::string_view t) noexcept {
    if (t == "deflate-recompress")
        return "deflate-rebuild";
    if (t == "bzip2-recompress")
        return "bzip2-rebuild";
    if (t == "zstd-recompress")
        return "zstd-rebuild";
    if (t == "lz4-recompress")
        return "lz4-rebuild";
    if (t == "xz-recompress")
        return "xz-rebuild";
    if (t == "brotli-recompress")
        return "brotli-rebuild";
    if (t == "snappy-recompress")
        return "snappy-rebuild";
    if (t == "lzma-recompress")
        return "lzma-rebuild";
    if (t == "webp-recompress")
        return "webp-rebuild";
    if (t == "jxl-recompress")
        return "jxl-rebuild";
    if (t == "gif-recompress")
        return "gif-rebuild";
    if (t == "base64-decode")
        return "base64-split";
    if (t == "columns")
        return "column-split";
    if (t == "image-recompress")
        return "image-filter";
    if (t == "jpeg-recompress")
        return "jpeg-brunsli";
    if (t == "container-decompose")
        return "container-split";
    return t;
}

std::string transform_status(std::string_view t) {
    if (const auto* e = Registry::instance().find(transform_method(t));
        e && e->availability == Availability::available)
        return "available (" + std::string(e->info.display_name) + ")";
    if (t == "stream-recompress")
        return "format-specific rebuilders available (deflate, bzip2, zstd, lz4, xz, brotli, snappy, lzma, "
               "webp, jxl; other codecs stored as is, docs/known-limitations.md L-015)";
    return "not available in this build";
}

} // namespace packer::analysis
