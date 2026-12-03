// Container decomposition (Section 11, D-0033). Separates pieces of a stream
// so that each can be identified, transformed, and compressed on its own:
// regular TAR members, stored (method 0) ZIP entries, ar members, or the
// sub-streams a caller names. The derived stream's parts are the skeleton (every byte
// outside the pieces, in order) followed by the pieces; its parameters are
// the number of pieces and, for each, the skeleton bytes before it
// (docs/format/methods.md "container-split"). The inverse only interleaves,
// so the format depends on no container parser.

#include "transforms/transforms.hpp"

#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"

#include <algorithm>
#include <cstring>
#include <format>

namespace packer::transforms {
namespace {

constexpr std::uint64_t kMaxPieces = 65536;
constexpr std::uint64_t kMinPiece = 64;
constexpr std::uint64_t kMaxInput = 2ull << 30;

std::uint32_t le16(ByteSpan b, std::uint64_t at) {
    return b[static_cast<std::size_t>(at)] | (std::uint32_t{b[static_cast<std::size_t>(at + 1)]} << 8);
}
std::uint32_t le32(ByteSpan b, std::uint64_t at) { return le16(b, at) | (le16(b, at + 2) << 16); }

// TAR: octal (or base-256) numeric field.
std::optional<std::uint64_t> tar_number(ByteSpan f) {
    if (f[0] & 0x80) {
        if (f[0] != 0x80) return std::nullopt; // negative or too large
        std::uint64_t v = 0;
        for (std::size_t i = 1; i < f.size(); ++i) {
            if (v >> 56) return std::nullopt;
            v = (v << 8) | f[i];
        }
        return v;
    }
    std::uint64_t v = 0;
    std::size_t i = 0;
    while (i < f.size() && f[i] == ' ') ++i;
    bool any = false;
    for (; i < f.size() && f[i] >= '0' && f[i] <= '7'; ++i) {
        if (v >> 60) return std::nullopt;
        v = v * 8 + (f[i] - '0');
        any = true;
    }
    for (; i < f.size(); ++i)
        if (f[i] != ' ' && f[i] != 0) return std::nullopt;
    return any ? std::optional<std::uint64_t>(v) : std::nullopt;
}

bool tar_header_ok(ByteSpan h) {
    const auto stored = tar_number(h.subspan(148, 8));
    if (!stored) return false;
    std::uint64_t u = 0;
    std::int64_t s = 0;
    for (std::size_t i = 0; i < 512; ++i) {
        const std::uint8_t c = (i >= 148 && i < 156) ? ' ' : h[i];
        u += c;
        s += static_cast<std::int8_t>(c);
    }
    return *stored == u || static_cast<std::int64_t>(*stored) == s;
}

std::optional<ContainerLayout> tar_layout(ByteSpan in) {
    ContainerLayout l;
    l.kind = "TAR";
    std::uint64_t pos = 0;
    while (pos + 512 <= in.size()) {
        const ByteSpan h = in.subspan(static_cast<std::size_t>(pos), 512);
        if (std::all_of(h.begin(), h.end(), [](std::uint8_t c) { return c == 0; })) break; // end of archive
        if (!tar_header_ok(h)) break;
        const auto size = tar_number(h.subspan(124, 12));
        if (!size) break;
        const std::uint64_t data = pos + 512;
        const std::uint64_t blocks = (*size + 511) / 512 * 512;
        if (*size > in.size() || blocks > in.size() - data) break;
        const std::uint8_t type = h[156];
        if ((type == '0' || type == 0 || type == '7') && *size >= kMinPiece) l.pieces.push_back({data, *size});
        pos = data + blocks;
    }
    if (pos == 0) return std::nullopt;
    return l;
}

std::optional<ContainerLayout> zip_layout(ByteSpan in) {
    if (in.size() < 22) return std::nullopt;
    // End of central directory: the last signature within the comment range.
    const std::uint64_t lo = in.size() > 22 + 65535 ? in.size() - 22 - 65535 : 0;
    std::optional<std::uint64_t> eocd;
    for (std::uint64_t p = in.size() - 22 + 1; p-- > lo;)
        if (le32(in, p) == 0x06054B50 && p + 22 + le16(in, p + 20) == in.size()) {
            eocd = p;
            break;
        }
    if (!eocd) return std::nullopt;
    const std::uint64_t entries = le16(in, *eocd + 10), cd_size = le32(in, *eocd + 12), cd_off = le32(in, *eocd + 16);
    if (cd_size == 0xFFFFFFFF || cd_off == 0xFFFFFFFF || entries == 0xFFFF) return std::nullopt; // ZIP64
    if (cd_size > *eocd || cd_off > *eocd - cd_size) return std::nullopt;
    const std::uint64_t cd = *eocd - cd_size;
    const std::uint64_t base = cd - cd_off; // bytes prepended to the archive (self-extracting stubs)
    ContainerLayout l;
    l.kind = "ZIP";
    for (std::uint64_t p = cd, n = 0; n < entries; ++n) {
        if (p + 46 > *eocd || le32(in, p) != 0x02014B50) return std::nullopt;
        const std::uint32_t flags = le16(in, p + 8), method = le16(in, p + 10);
        const std::uint64_t csize = le32(in, p + 20), usize = le32(in, p + 24);
        const std::uint64_t name = le16(in, p + 28), extra = le16(in, p + 30), comment = le16(in, p + 32);
        const std::uint64_t local = base + le32(in, p + 42);
        p += 46 + name + extra + comment;
        if (p > *eocd) return std::nullopt;
        if (method == 8) {
            l.deflated_entries = true;
            l.skeleton_transform = "deflate-rebuild";
        } else if (l.skeleton_transform.empty()) {
            if (method == 93) l.skeleton_transform = "zstd-rebuild";
            else if (method == 12) l.skeleton_transform = "bzip2-rebuild";
            else if (method == 95) l.skeleton_transform = "xz-rebuild";
        }
        if (method != 0 || (flags & 1) || csize != usize || csize < kMinPiece || csize == 0xFFFFFFFF) continue;
        if (local + 30 > cd || le32(in, local) != 0x04034B50) continue;
        const std::uint64_t data = local + 30 + le16(in, local + 26) + le16(in, local + 28);
        if (data > cd || csize > cd - data) continue;
        l.pieces.push_back({data, csize});
    }
    std::sort(l.pieces.begin(), l.pieces.end(), [](const Piece& a, const Piece& b) { return a.offset < b.offset; });
    std::vector<Piece> disjoint;
    for (const auto& pc : l.pieces)
        if (disjoint.empty() || pc.offset >= disjoint.back().offset + disjoint.back().length) disjoint.push_back(pc);
    l.pieces = std::move(disjoint);
    return l;
}

// ar (static libraries and Debian packages): 60-byte member headers after
// "!<arch>\n", each member padded to an even size. Static libraries separate
// object members >= 512 bytes for deduplication; Debian packages ("debian-binary"
// first) separate control/data tar archives >= 64 bytes for nested transforms.
std::optional<ContainerLayout> ar_layout(ByteSpan in) {
    const bool deb = in.size() >= 68 && std::memcmp(in.data() + 8, "debian-binary   ", 16) == 0;
    const std::uint64_t min_member = deb ? kMinPiece : std::uint64_t{512};
    ContainerLayout l;
    l.kind = deb ? "deb" : "ar";
    l.for_deduplication = !deb;
    std::uint64_t pos = 8;
    while (pos + 60 <= in.size()) {
        const ByteSpan h = in.subspan(static_cast<std::size_t>(pos), 60);
        if (h[58] != '`' || h[59] != '\n') break;
        std::uint64_t size = 0;
        std::size_t i = 48;
        while (i < 58 && h[i] == ' ') ++i;
        const std::size_t digits = i;
        for (; i < 58 && h[i] >= '0' && h[i] <= '9'; ++i) size = size * 10 + (h[i] - '0');
        bool ok = i > digits;
        for (; i < 58; ++i) ok = ok && h[i] == ' ';
        if (!ok) break;
        const std::uint64_t data = pos + 60;
        if (size > in.size() - data) break;
        const bool table = h[0] == '/' && !(h[1] >= '0' && h[1] <= '9');
        const bool import = size >= 6 && le16(in, data) == 0 && le16(in, data + 2) == 0xFFFF &&
                            le16(in, data + 4) < 2;
        if (!table && !import && size >= min_member) l.pieces.push_back({data, size});
        pos = data + size + (size & 1);
    }
    if (pos == 8) return std::nullopt;
    return l;
}

class ContainerSplit final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::container_split;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "container-split";
            m.display_name = "Container decomposition";
            m.family = "structural decomposition: skeleton plus separated pieces";
            m.license = "LicenseRef-Packer-First-Party";
            m.tier = Tier::core;
            m.speed_note = "one pass over the container in each direction";
            m.memory_note = "whole stream in memory: input, skeleton, and pieces";
            m.suitable_for = "TAR members, stored ZIP entries (ZIP-based documents), ar members (static "
                             "libraries), and nested streams";
            m.decoder_note = "interleaves the skeleton and the pieces; layout in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = false;
            m.stable_public_format = true;
            m.max_input = kMaxInput;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input, const TransformContext& ctx) const override {
        if (input.size() > kMaxInput) return std::optional<TransformOutput>{};
        const auto l = container_layout(input);
        if (!l || l->pieces.empty()) return std::optional<TransformOutput>{};
        if (ctx.stop.stop_requested()) return make_error(ErrorCode::cancelled, "cancelled");
        if (ctx.max_expansion && input.size() > ctx.max_expansion) return std::optional<TransformOutput>{};
        PACKER_TRY_ASSIGN(TransformOutput out, container_split_output(input, l->pieces));
        out.note = l->kind + ": " + out.note;
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](std::string what) { return make_error(ErrorCode::corrupt, "container-split: " + what); };
        Reader r(params, "container-split parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t n, r.varint_max(kMaxPieces, "piece count"));
        if (n == 0) return corrupt("no pieces");
        if (parts.size() != n + 1) return corrupt("part count differs from the piece count");
        std::uint64_t total = parts[0].size();
        for (std::size_t i = 1; i < parts.size(); ++i) {
            const auto t = checked_add(total, parts[i].size());
            if (!t) return corrupt("size overflow");
            total = *t;
        }
        if (total != expected_size) return corrupt("parts do not add up to the recorded size");
        const ByteSpan skeleton = parts[0];
        Bytes out;
        out.reserve(static_cast<std::size_t>(expected_size));
        std::uint64_t sp = 0;
        for (std::uint64_t i = 1; i <= n; ++i) {
            if ((i & 1023) == 0 && ctx.stop.stop_requested()) return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            if (gap > skeleton.size() - sp) return corrupt("gap beyond the skeleton");
            out.insert(out.end(), skeleton.begin() + static_cast<std::ptrdiff_t>(sp),
                       skeleton.begin() + static_cast<std::ptrdiff_t>(sp + gap));
            sp += gap;
            const ByteSpan piece = parts[static_cast<std::size_t>(i)];
            out.insert(out.end(), piece.begin(), piece.end());
        }
        PACKER_TRY_STATUS(r.expect_end());
        out.insert(out.end(), skeleton.begin() + static_cast<std::ptrdiff_t>(sp), skeleton.end());
        return out;
    }
};

} // namespace

std::optional<ContainerLayout> container_layout(ByteSpan input) {
    if (input.size() >= 4 && le32(input, 0) == 0x04034B50) return zip_layout(input);
    if (input.size() >= 8 && std::memcmp(input.data(), "!<arch>\n", 8) == 0) return ar_layout(input);
    if (input.size() >= 512 && tar_header_ok(input.first(512))) return tar_layout(input);
    return zip_layout(input); // ZIP after a prefix (self-extracting archives)
}

Result<TransformOutput> container_split_output(ByteSpan input, std::span<const Piece> pieces) {
    if (pieces.empty()) return make_error(ErrorCode::invalid_argument, "container-split: no pieces");
    Bytes skeleton;
    std::vector<Bytes> separated_parts;
    std::uint64_t at = 0, separated = 0;
    Writer gaps;
    for (const auto& p : pieces) {
        if (p.offset < at || p.length > input.size() || p.offset > input.size() - p.length)
            return make_error(ErrorCode::invalid_argument, "container-split: pieces overlap or exceed the input");
        // The parameters stay within the format's 64 KiB; later pieces stay in
        // the skeleton.
        if (separated_parts.size() == kMaxPieces || gaps.size() + 20 > (64u << 10)) break;
        gaps.varint(p.offset - at);
        skeleton.insert(skeleton.end(), input.begin() + static_cast<std::ptrdiff_t>(at),
                        input.begin() + static_cast<std::ptrdiff_t>(p.offset));
        separated_parts.emplace_back(input.begin() + static_cast<std::ptrdiff_t>(p.offset),
                                     input.begin() + static_cast<std::ptrdiff_t>(p.offset + p.length));
        at = p.offset + p.length;
        separated += p.length;
    }
    skeleton.insert(skeleton.end(), input.begin() + static_cast<std::ptrdiff_t>(at), input.end());
    const std::size_t n = separated_parts.size();
    Writer w;
    w.varint(n);
    Bytes params = w.take();
    const Bytes g = gaps.take();
    params.insert(params.end(), g.begin(), g.end());
    TransformOutput out;
    out.params = std::move(params);
    out.note = std::format("{} piece{} separated ({} bytes), skeleton {} bytes", n, n == 1 ? "" : "s", separated,
                           skeleton.size());
    out.parts.reserve(n + 1);
    out.parts.push_back(std::move(skeleton));
    for (auto& p : separated_parts) out.parts.push_back(std::move(p));
    return out;
}

const StreamTransform& container_split() {
    static const ContainerSplit t;
    return t;
}

} // namespace packer::transforms
