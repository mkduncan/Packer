#include "registry/registry.hpp"

#include "codecs/codecs.hpp"
#include "core/build_info.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

namespace packer {

std::string_view availability_name(Availability a) noexcept {
    switch (a) {
    case Availability::available:
        return "available";
    case Availability::not_compiled:
        return "not_compiled";
    case Availability::excluded_license:
        return "excluded_license";
    }
    return "unknown";
}

std::string_view capability_kind_name(CapabilityKind k) noexcept {
    switch (k) {
    case CapabilityKind::encoder:
        return "encoder";
    case CapabilityKind::decoder:
        return "decoder";
    case CapabilityKind::precompressor:
        return "precompressor";
    case CapabilityKind::transform:
        return "transform";
    case CapabilityKind::parser:
        return "parser";
    case CapabilityKind::detector:
        return "detector";
    case CapabilityKind::dictionary_trainer:
        return "dictionary_trainer";
    case CapabilityKind::chunker:
        return "chunker";
    case CapabilityKind::integrity:
        return "integrity";
    case CapabilityKind::archive_reader:
        return "archive_reader";
    case CapabilityKind::archive_writer:
        return "archive_writer";
    }
    return "unknown";
}

namespace {

void add_block(Registry& r, const BlockMethod& m) {
    MethodEntry e;
    e.info = m.info();
    e.block = &m;
    r.add(e);
}

void add_transform(Registry& r, const StreamTransform& t) {
    MethodEntry e;
    e.info = t.info();
    e.transform = &t;
    r.add(e);
}

void add_unavailable(Registry& r, std::uint16_t id, std::string_view key, std::string_view name,
                     MethodKind kind, std::string_view license, Availability a, std::string_view reason) {
    MethodEntry e;
    e.info.id = id;
    e.info.kind = kind;
    e.info.key = key;
    e.info.display_name = name;
    e.info.license = license;
    e.info.has_encoder = false;
    e.info.has_decoder = false;
    e.availability = a;
    e.unavailable_reason = reason;
    r.add(e);
}

} // namespace

const Registry& Registry::instance() {
    static const Registry reg = [] {
        Registry r;
        // ---- compiled modules (explicit list) ----
        add_block(r, codecs::store());
        add_block(r, codecs::zstd());
        add_block(r, codecs::lz4());
        add_block(r, codecs::deflate());
        add_block(r, codecs::snappy());
        add_block(r, codecs::brotli());
        add_block(r, codecs::lzma2());
        add_block(r, codecs::bzip2());
        add_block(r, codecs::bsc());
        add_block(r, codecs::ppmd());
        add_block(r, codecs::zpaq());
        // Later codecs are appended (fuzz inputs select codecs by index).
        add_block(r, codecs::deflate64());
        add_block(r, codecs::zopfli());
        add_block(r, codecs::lzfse());
        add_block(r, codecs::kanzi());
        add_block(r, codecs::lzma());
        add_block(r, codecs::delta());
        add_block(r, codecs::delta_of_delta());
        add_block(r, codecs::byte_shuffle());
        add_block(r, codecs::bit_shuffle());
        add_block(r, codecs::rle());
        add_block(r, codecs::bcj_x86());
        add_block(r, codecs::bcj_arm());
        add_block(r, codecs::bcj_armthumb());
        add_block(r, codecs::bcj_arm64());
        add_block(r, codecs::bcj_riscv());
        add_block(r, codecs::xor_delta());
        add_block(r, codecs::int_delta());
        add_block(r, codecs::bcj_ppc());
        add_block(r, codecs::bcj_sparc());
        add_block(r, codecs::bcj_ia64());
        add_block(r, codecs::endian_swap());
        add_transform(r, transforms::deflate_rebuild());
        add_transform(r, transforms::jpeg_brunsli());
        add_transform(r, transforms::container_split());
        add_transform(r, transforms::bcj2_x86());
        add_transform(r, transforms::png_unfilter());
        add_transform(r, transforms::bzip2_rebuild());
        add_transform(r, transforms::wav_flac());
        add_transform(r, transforms::zstd_rebuild());
        add_transform(r, transforms::lz4_rebuild());
        add_transform(r, transforms::xz_rebuild());
        add_transform(r, transforms::brotli_rebuild());
        add_transform(r, transforms::snappy_rebuild());
        add_transform(r, transforms::lzma_rebuild());
        add_transform(r, transforms::image_filter());
        add_transform(r, transforms::jpeg_jxl());
        add_transform(r, transforms::webp_rebuild());
        add_transform(r, transforms::jxl_rebuild());
        add_transform(r, transforms::wav_takx());
        add_transform(r, transforms::gif_rebuild());
        add_transform(r, transforms::base64_split());
        add_transform(r, transforms::column_split());
        // ---- known, not compiled into this build ----
        add_unavailable(r, method_id::bzip3_reserved, "bzip3", "BZip3", MethodKind::codec, "LGPL-3.0",
                        Availability::excluded_license,
                        "LGPL-3.0; not part of the permissive distribution (L-004)");
        add_unavailable(r, method_id::preflate_reserved, "preflate",
                        "Preflate (diff-based DEFLATE reconstruction)", MethodKind::transform, "Apache-2.0",
                        Availability::not_compiled, "preflate-rs requires a Rust toolchain; see L-003");
        add_unavailable(r, method_id::mp3_packmp3_reserved, "packmp3", "packMP3", MethodKind::transform,
                        "LGPL-3.0", Availability::excluded_license, "LGPL-3.0 (L-005)");
        add_unavailable(r, method_id::jpeg_packjpg_reserved, "packjpg", "packJPG", MethodKind::transform,
                        "LGPL-3.0", Availability::excluded_license, "LGPL-3.0 (L-005)");
        return r;
    }();
    return reg;
}

const MethodEntry* Registry::find(std::uint16_t id) const noexcept {
    for (const auto& e : methods_)
        if (e.info.id == id)
            return &e;
    return nullptr;
}

const MethodEntry* Registry::find(std::string_view key) const noexcept {
    for (const auto& e : methods_)
        if (e.info.key == key)
            return &e;
    return nullptr;
}

const BlockMethod* Registry::block_method(std::uint16_t id) const noexcept {
    const auto* e = find(id);
    return e && e->availability == Availability::available ? e->block : nullptr;
}

const StreamTransform* Registry::transform(std::uint16_t id) const noexcept {
    const auto* e = find(id);
    return e && e->availability == Availability::available ? e->transform : nullptr;
}

bool Registry::can_decode(std::uint16_t id, std::uint16_t version) const noexcept {
    const auto* e = find(id);
    // A decoder for version N decodes every version 1..N of the same method.
    return e && e->availability == Availability::available && e->info.has_decoder && version >= 1 &&
           version <= e->info.version;
}

std::vector<Capability> Registry::capabilities() const {
    std::vector<Capability> caps;
    for (const auto& e : methods_) {
        const bool avail = e.availability == Availability::available;
        if (e.info.kind == MethodKind::transform) {
            caps.push_back({CapabilityKind::precompressor, e.info.key, e.info.library_version,
                            avail ? e.info.display_name : e.unavailable_reason, avail && e.info.has_encoder});
            caps.push_back({CapabilityKind::transform, e.info.key, e.info.library_version,
                            e.info.display_name, avail && e.info.has_decoder});
        } else {
            caps.push_back({CapabilityKind::encoder, e.info.key, e.info.library_version,
                            avail ? e.info.display_name : e.unavailable_reason, avail && e.info.has_encoder});
            caps.push_back({CapabilityKind::decoder, e.info.key, e.info.library_version, e.info.display_name,
                            avail && e.info.has_decoder});
        }
    }
    caps.push_back({CapabilityKind::chunker, "fastcdc", "native",
                    "content-defined chunks (deduplication.chunking)", true});
    caps.push_back({CapabilityKind::chunker, "fixed", "native", "equal-size chunks", true});
    caps.push_back({CapabilityKind::chunker, "whole-file", "native", "identical streams only", true});
    if (const MethodEntry* z = find("zstd")) {
        const bool avail = z->availability == Availability::available;
        caps.push_back({CapabilityKind::dictionary_trainer, "zdict-fastcover", z->info.library_version,
                        "zstd FastCover trainer (dictionaries.training_effort 1)", avail});
        caps.push_back({CapabilityKind::dictionary_trainer, "zdict-cover", z->info.library_version,
                        "zstd COVER trainer, fixed or searched parameters (training_effort 2, 3)", avail});
    }
    caps.push_back({CapabilityKind::integrity, "blake3-256", "1.8.2", "content digests", true});
    caps.push_back({CapabilityKind::integrity, "xxh3-64", "0.8.3", "structure checksums", true});
    caps.push_back({CapabilityKind::archive_writer, "pkra", "1.0", "Packer archive format v1", true});
    caps.push_back({CapabilityKind::archive_reader, "pkra", "1.0", "Packer archive format v1", true});
    return caps;
}

} // namespace packer
