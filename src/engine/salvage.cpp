#include "engine/salvage.hpp"

#include "archive/codec.hpp"
#include "archive/crypto.hpp"
#include "archive/format.hpp"
#include "core/checked.hpp"
#include "core/hash.hpp"
#include "core/unicode.hpp"
#include "filesystem/file.hpp"
#include "filesystem/metadata.hpp"
#include "filesystem/os.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <map>
#include <set>
#include <unordered_map>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace packer::engine {
namespace {

using namespace archive;
using Native = std::filesystem::path::string_type;

constexpr std::uint64_t kScanChunk = 4ull << 20;
constexpr std::uint64_t kScanOverlap = 64;
constexpr std::uint64_t kMaxSpliceBytes = 64ull << 20;

std::uint32_t read_le32(const std::uint8_t* p) noexcept {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
           (std::uint32_t{p[3]} << 24);
}

std::uint64_t read_le64(const std::uint8_t* p) noexcept {
    return std::uint64_t{read_le32(p)} | (std::uint64_t{read_le32(p + 4)} << 32);
}

Result<Bytes> read_exact(const fs::InputFile& f, std::uint64_t off, std::uint64_t size) {
    const auto n = to_size(size);
    if (!n)
        return make_error(ErrorCode::limit_exceeded, "read too large");
    Bytes buf(*n);
    PACKER_TRY_STATUS(f.read_exact_at(off, buf));
    return buf;
}

bool is_all_zero(const std::uint8_t* p, std::size_t n) noexcept {
    for (std::size_t i = 0; i < n; ++i)
        if (p[i] != 0)
            return false;
    return true;
}

std::string sanitize_component(std::string n) {
    if (n.empty() || n == ".")
        return "_";
    if (n == "..")
        return "__";
    for (char& c : n) {
        const auto u = static_cast<unsigned char>(c);
        bool bad = u == '/' || u == 0;
#if defined(_WIN32)
        bad = bad || u == '\\' || u < 0x20 || u == ':' || u == '<' || u == '>' || u == '"' || u == '|' ||
              u == '?' || u == '*';
#endif
        if (bad)
            c = '_';
    }
#if defined(_WIN32)
    while (!n.empty() && (n.back() == '.' || n.back() == ' '))
        n.back() = '_';
    if (!fs::invalid_component_reason(n).empty()) {
        const auto dot = n.find('.');
        n.insert(dot == std::string::npos ? n.size() : dot, "_");
    }
#endif
    return n;
}

Native to_native(std::string_view utf8) {
#if defined(_WIN32)
    return unicode::wtf8_to_wide(utf8);
#else
    return Native(utf8);
#endif
}

Native collision_key(const Native& n) {
#if defined(_WIN32)
    if (n.empty())
        return n;
    Native out(n.size(), L'\0');
    const int got =
        LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, n.data(), static_cast<int>(n.size()),
                      out.data(), static_cast<int>(out.size()), nullptr, nullptr, 0);
    return got == static_cast<int>(n.size()) ? out : n;
#else
    return n;
#endif
}

std::string with_counter(std::string_view n, unsigned k, bool dir) {
    const auto dot = dir ? std::string_view::npos : n.rfind('.');
    const std::string tag = "_" + std::to_string(k);
    if (dot == std::string_view::npos || dot == 0)
        return std::string(n) + tag;
    return std::string(n.substr(0, dot)) + tag + std::string(n.substr(dot));
}

bool ensure_safe_dir_chain(const std::filesystem::path& root, const std::filesystem::path& dir,
                           std::string& err_out) {
    std::error_code ec;
    const auto root_kind = fs::probe(root);
    if (root_kind == fs::PathKind::redirect) {
        err_out = "destination root is a symbolic link or junction";
        return false;
    }
    if (root_kind == fs::PathKind::none) {
        if (!std::filesystem::create_directories(root, ec) && ec) {
            err_out = "cannot create destination directory: " + ec.message();
            return false;
        }
    } else if (root_kind != fs::PathKind::directory) {
        err_out = "destination root is not a directory";
        return false;
    }
    if (dir == root)
        return true;
    const auto rel = dir.lexically_relative(root);
    if (rel.empty() || rel.native().starts_with(std::filesystem::path("..").native())) {
        err_out = "path escapes destination directory";
        return false;
    }
    std::filesystem::path cur = root;
    for (const auto& part : rel) {
        if (part.empty() || part == ".")
            continue;
        if (part == "..") {
            err_out = "path escapes destination directory";
            return false;
        }
        cur /= part;
        const auto pk = fs::probe(cur);
        if (pk == fs::PathKind::directory)
            continue;
        if (pk == fs::PathKind::redirect) {
            err_out = "refusing to write through an existing symbolic link or junction";
            return false;
        }
        if (pk != fs::PathKind::none) {
            err_out = "a non-directory exists at directory path";
            return false;
        }
        if (auto cs = fs::create_directory(cur); !cs) {
            err_out = cs.error().message;
            return false;
        }
    }
    return true;
}

bool verify_block_payload(const fs::InputFile& f, std::uint64_t payload_off, std::uint64_t stored_size,
                          std::uint64_t seed, std::uint64_t expected_checksum, const std::stop_token& stop,
                          bool& cancelled) {
    cancelled = false;
    Xxh3Stream h(seed);
    Bytes buf(static_cast<std::size_t>(std::min<std::uint64_t>(stored_size, kScanChunk)));
    for (std::uint64_t done = 0; done < stored_size;) {
        if (stop.stop_requested()) {
            cancelled = true;
            return false;
        }
        const std::size_t n =
            static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), stored_size - done));
        if (!f.read_exact_at(payload_off + done, MutableByteSpan(buf).first(n)))
            return false;
        h.update(ByteSpan(buf).first(n));
        done += n;
    }
    return h.digest() == expected_checksum;
}

std::optional<Index> try_decode_index(const Bytes& rec, std::uint64_t seed, std::uint64_t max_raw,
                                      std::uint64_t max_refs, std::uint64_t begin, std::uint64_t data_end,
                                      const ArchiveKeys* keys) {
    auto decoded = decode_index_record(rec, seed, max_raw, keys);
    if (!decoded)
        return std::nullopt;
    if (chunk_references(*decoded) > max_refs)
        return std::nullopt;
    if (!validate_index(*decoded, begin, data_end))
        return std::nullopt;
    return std::move(*decoded);
}

std::optional<Bytes> splice_index_copies(const Bytes& a, const Bytes& b, std::size_t grain) {
    if (a.size() != b.size() || grain == 0)
        return std::nullopt;
    Bytes out(a.size());
    bool used_a = false;
    bool used_b = false;
    for (std::size_t off = 0; off < a.size(); off += grain) {
        const std::size_t len = std::min(grain, a.size() - off);
        const bool za = is_all_zero(a.data() + off, len);
        const bool zb = is_all_zero(b.data() + off, len);
        if (za && !zb) {
            std::memcpy(out.data() + off, b.data() + off, len);
            used_b = true;
        } else {
            std::memcpy(out.data() + off, a.data() + off, len);
            if (!za && zb)
                used_a = true;
        }
    }
    if (!used_a && !used_b)
        return std::nullopt;
    return out;
}

void collect_missing_blocks(const Index& idx, std::uint64_t stream_id,
                            const std::vector<std::uint8_t>& block_decodable,
                            std::vector<std::uint8_t>& visited_streams,
                            std::vector<std::uint8_t>& visited_blocks, std::set<std::uint64_t>& out) {
    if (stream_id >= idx.streams.size() || visited_streams[static_cast<std::size_t>(stream_id)])
        return;
    visited_streams[static_cast<std::size_t>(stream_id)] = 1;
    const StreamDesc& s = idx.streams[static_cast<std::size_t>(stream_id)];
    if (s.kind == StreamKind::stored) {
        for (const auto& r : s.chunks) {
            for (std::uint64_t k = 0; k < r.count; ++k) {
                const std::uint64_t cid = r.first + k;
                if (cid >= idx.chunks.size())
                    continue;
                const std::uint64_t bid = idx.chunks[static_cast<std::size_t>(cid)].block;
                if (bid >= idx.blocks.size() || block_decodable[static_cast<std::size_t>(bid)])
                    continue;
                if (visited_blocks[static_cast<std::size_t>(bid)])
                    continue;
                visited_blocks[static_cast<std::size_t>(bid)] = 1;
                const auto& deps = idx.blocks[static_cast<std::size_t>(bid)].dependencies;
                bool dep_missing = false;
                for (const std::uint64_t dep : deps) {
                    const std::size_t before = out.size();
                    collect_missing_blocks(idx, dep, block_decodable, visited_streams, visited_blocks, out);
                    if (out.size() > before)
                        dep_missing = true;
                }
                if (!dep_missing)
                    out.insert(bid);
            }
        }
    } else {
        for (const std::uint64_t in_id : s.inputs)
            collect_missing_blocks(idx, in_id, block_decodable, visited_streams, visited_blocks, out);
    }
}

bool try_probe_decode(std::string_view key, ByteSpan payload, std::uint64_t raw_size,
                      std::uint64_t max_block_memory, const std::stop_token& stop, Bytes& decoded) {
    const auto* entry = Registry::instance().find(key);
    if (!entry || entry->availability != Availability::available || !entry->block)
        return false;
    const ParamValues params = default_params(entry->info);
    if (entry->block->decode_memory(params, raw_size) > max_block_memory)
        return false;
    const auto sz = to_size(raw_size);
    if (!sz || *sz > max_block_memory)
        return false;
    decoded.resize(*sz);
    BlockContext ctx;
    ctx.stop = stop;
    if (!entry->block->decode(payload, decoded, params, ctx)) {
        decoded.clear();
        return false;
    }
    return true;
}

} // namespace

Result<SalvageReport> salvage_archive(const SalvageOptions& opts, Progress& pr, const std::stop_token& stop) {
    const auto t_start = std::chrono::steady_clock::now();
    pr.reset(JobPhase::verifying);

    SalvageReport rep;
    rep.archive = opts.archive;
    rep.destination = opts.destination;
    rep.dry_run = opts.dry_run;

    PACKER_TRY_ASSIGN(fs::InputFile file, fs::InputFile::open(opts.archive));
    PACKER_TRY_ASSIGN(const fs::FileStamp st, file.stamp());
    const std::uint64_t file_size = st.size;
    rep.archive_bytes = file_size;
    if (file_size == 0) {
        rep.notes.push_back("archive is empty");
        rep.seconds = seconds_since(t_start);
        return rep;
    }

    // 1. Recover header, trailer, and UUID-derived checksum seed.
    std::optional<Header> header;
    std::optional<Trailer> trailer;
    std::array<std::uint8_t, 16> uuid{};
    bool seed_known = false;
    std::uint64_t seed = 0;

    if (file_size >= kHeaderSize) {
        if (auto hb = read_exact(file, 0, kHeaderSize)) {
            if (auto h = decode_header(*hb)) {
                header = *h;
                rep.header_ok = true;
                uuid = h->uuid;
                seed = uuid_seed(uuid);
                seed_known = true;
            }
        }
    }
    if (file_size >= kTrailerSize) {
        if (auto tb = read_exact(file, file_size - kTrailerSize, kTrailerSize)) {
            if (auto t = decode_trailer(*tb)) {
                trailer = *t;
                rep.trailer_ok = true;
                if (!seed_known) {
                    uuid = t->uuid;
                    seed = uuid_seed(uuid);
                    seed_known = true;
                    rep.warnings.push_back("header damaged; recovered archive UUID/seed from trailer");
                } else if (t->uuid != uuid) {
                    rep.warnings.push_back(
                        "header and trailer UUIDs differ; using header UUID for checksum verification");
                }
            }
        }
    }
    if (!rep.header_ok && seed_known)
        rep.warnings.push_back("archive header at offset 0 is damaged or missing");
    if (!rep.trailer_ok && seed_known)
        rep.warnings.push_back("archive trailer at end of file is damaged or missing");

    // If neither fixed header nor fixed trailer survived, scan for embedded copies.
    if (!seed_known) {
        Bytes buf(static_cast<std::size_t>(std::min<std::uint64_t>(file_size, kScanChunk + kScanOverlap)));
        for (std::uint64_t pos = 0; pos < file_size && !seed_known;) {
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const std::size_t n =
                static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), file_size - pos));
            if (!file.read_exact_at(pos, MutableByteSpan(buf).first(n)))
                break;
            for (std::size_t i = 0; i + kTrailerSize <= n; ++i) {
                if (std::memcmp(buf.data() + i, kTrailerMagic.data(), kTrailerMagic.size()) == 0) {
                    if (auto t = decode_trailer(ByteSpan(buf.data() + i, kTrailerSize))) {
                        trailer = *t;
                        uuid = t->uuid;
                        seed = uuid_seed(uuid);
                        seed_known = true;
                        rep.warnings.push_back(
                            std::format("recovered trailer UUID/seed at offset {}", pos + i));
                        break;
                    }
                }
                if (std::memcmp(buf.data() + i, kHeaderMagic.data(), kHeaderMagic.size()) == 0) {
                    if (auto h = decode_header(ByteSpan(buf.data() + i, kHeaderSize))) {
                        header = *h;
                        uuid = h->uuid;
                        seed = uuid_seed(uuid);
                        seed_known = true;
                        rep.warnings.push_back(
                            std::format("recovered header UUID/seed at offset {}", pos + i));
                        break;
                    }
                }
            }
            if (pos + n >= file_size)
                break;
            pos += kScanChunk;
        }
    }
    rep.seed_known = seed_known;

    const bool encrypted = header && (header->mandatory_features & mandatory::encryption) != 0;
    rep.encrypted = encrypted;
    std::shared_ptr<const ArchiveKeys> keys;
    if (encrypted && seed_known && file_size >= kHeaderSize + kEncryptionRecordSize) {
        if (auto eb = read_exact(file, kHeaderSize, kEncryptionRecordSize)) {
            if (auto rec = decode_encryption_record(*eb, seed)) {
                if (opts.password) {
                    auto pw = opts.password();
                    if (!pw) {
                        rep.warnings.push_back("password unavailable: " + pw.error().message);
                    } else {
                        auto k = ArchiveKeys::open(pw->view(), *rec, uuid, opts.limits.max_kdf_memory);
                        if (k)
                            keys = std::make_shared<const ArchiveKeys>(std::move(*k));
                        else
                            rep.warnings.push_back("cannot unlock encrypted archive: " + k.error().message);
                    }
                } else {
                    rep.warnings.push_back("archive is encrypted and no password was given; only block "
                                           "checksums can be checked");
                }
            } else {
                rep.warnings.push_back("encryption record is damaged: " + rec.error().message);
            }
        }
    }

    const std::uint64_t begin = data_begin(encrypted ? mandatory::encryption : 0);
    const std::uint64_t max_index_raw = std::min(opts.limits.max_index_raw, limits::max_index_raw);
    const std::uint64_t max_index_stored =
        checked_add(max_index_raw, std::uint64_t{1} << 20).value_or(max_index_raw);

    // 2. Try to recover an index (primary, secondary, disjoint page splice, then PKIX scan).
    std::optional<Index> index;
    if (seed_known && (!encrypted || keys != nullptr)) {
        if (trailer && trailer->index_record_size >= kIndexHeaderSize &&
            trailer->index_record_size <= max_index_stored) {
            const std::uint64_t irec_sz = trailer->index_record_size;
            std::optional<Bytes> prim_bytes;
            std::optional<Bytes> sec_bytes;
            if (trailer->primary_index_offset >= begin &&
                range_within(trailer->primary_index_offset, irec_sz, file_size)) {
                if (auto rb = read_exact(file, trailer->primary_index_offset, irec_sz)) {
                    prim_bytes = std::move(*rb);
                    if (auto idx = try_decode_index(*prim_bytes, seed, max_index_raw,
                                                    opts.limits.max_chunk_references, begin,
                                                    trailer->primary_index_offset, keys.get())) {
                        index = std::move(*idx);
                        rep.index_source = "primary";
                    }
                }
            }
            if (!index && trailer->secondary_index_offset != 0 && trailer->secondary_index_offset >= begin &&
                range_within(trailer->secondary_index_offset, irec_sz, file_size)) {
                if (auto rb = read_exact(file, trailer->secondary_index_offset, irec_sz)) {
                    sec_bytes = std::move(*rb);
                    const std::uint64_t end_hint = trailer->primary_index_offset >= begin
                                                       ? trailer->primary_index_offset
                                                       : trailer->secondary_index_offset;
                    if (auto idx =
                            try_decode_index(*sec_bytes, seed, max_index_raw,
                                             opts.limits.max_chunk_references, begin, end_hint, keys.get())) {
                        index = std::move(*idx);
                        rep.index_source = "secondary";
                        rep.warnings.push_back("primary index damaged; recovered from secondary copy");
                    }
                }
            }
            if (!index && prim_bytes && sec_bytes && irec_sz <= kMaxSpliceBytes) {
                for (const std::size_t grain : {std::size_t{4096}, std::size_t{512}}) {
                    if (auto spliced = splice_index_copies(*prim_bytes, *sec_bytes, grain)) {
                        if (auto idx = try_decode_index(*spliced, seed, max_index_raw,
                                                        opts.limits.max_chunk_references, begin,
                                                        trailer->primary_index_offset, keys.get())) {
                            index = std::move(*idx);
                            rep.index_source = "spliced";
                            rep.warnings.push_back(std::format(
                                "both index copies had disjoint damage; rebuilt by splicing {}-byte sectors",
                                grain));
                            break;
                        }
                    }
                }
            }
        }
    }

    // 3. Walk the file scanning for PKBL block headers (and PKIX index records if still needed).
    std::unordered_map<std::uint64_t, SalvagedBlock> intact_by_id;
    {
        Bytes buf(static_cast<std::size_t>(std::min<std::uint64_t>(file_size, kScanChunk + kScanOverlap)));
        std::uint64_t pos = 0;
        while (pos < file_size) {
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const std::size_t n =
                static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), file_size - pos));
            if (!file.read_exact_at(pos, MutableByteSpan(buf).first(n)))
                break;
            std::uint64_t jump_to = 0;
            for (std::size_t i = 0; i + kBlockHeaderSize <= n; ++i) {
                const std::uint32_t magic = read_le32(buf.data() + i);
                if (magic == kBlockMagic) {
                    const std::uint64_t off = pos + i;
                    if (seed_known) {
                        auto bh = decode_block_header(ByteSpan(buf.data() + i, kBlockHeaderSize), seed);
                        if (!bh)
                            continue;
                        if (bh->raw_size > limits::max_block_raw ||
                            !range_within(off + kBlockHeaderSize, bh->stored_size, file_size)) {
                            rep.damaged_blocks.push_back(
                                {off, bh->block_id,
                                 "block payload extends past end of file or exceeds limit"});
                            continue;
                        }
                        bool cancelled = false;
                        if (verify_block_payload(file, off + kBlockHeaderSize, bh->stored_size, seed,
                                                 bh->payload_checksum, stop, cancelled)) {
                            SalvagedBlock sb{off,          bh->block_id,         bh->stored_size,
                                             bh->raw_size, bh->payload_checksum, {},
                                             "indexed"};
                            rep.intact_blocks.push_back(sb);
                            intact_by_id.try_emplace(bh->block_id, sb);
                            jump_to = off + kBlockHeaderSize + bh->stored_size;
                            break;
                        }
                        if (cancelled)
                            return make_error(ErrorCode::cancelled, "cancelled");
                        rep.damaged_blocks.push_back({off, bh->block_id, "payload checksum mismatch"});
                    } else if (read_le32(buf.data() + i + 4) == kBlockHeaderSize) {
                        const std::uint64_t bid = read_le64(buf.data() + i + 8);
                        const std::uint64_t ssz = read_le64(buf.data() + i + 16);
                        const std::uint64_t rsz = read_le64(buf.data() + i + 24);
                        if (rsz <= limits::max_block_raw &&
                            range_within(off + kBlockHeaderSize, ssz, file_size)) {
                            rep.damaged_blocks.push_back(
                                {off, bid,
                                 "cannot verify block checksum without archive header/trailer UUID"});
                        }
                    }
                } else if (magic == kIndexMagic && !index && seed_known && (!encrypted || keys != nullptr)) {
                    const std::uint64_t off = pos + i;
                    auto ih = decode_index_header(ByteSpan(buf.data() + i, kIndexHeaderSize), seed);
                    if (!ih || ih->raw_size > max_index_raw || ih->stored_size > max_index_stored)
                        continue;
                    if (!range_within(off + kIndexHeaderSize, ih->stored_size, file_size))
                        continue;
                    if (auto rec = read_exact(file, off, kIndexHeaderSize + ih->stored_size)) {
                        if (auto idx =
                                try_decode_index(*rec, seed, max_index_raw, opts.limits.max_chunk_references,
                                                 begin, off, keys.get())) {
                            index = std::move(*idx);
                            rep.index_source = "scanned";
                            rep.warnings.push_back(
                                std::format("recovered index record by scanning at offset {}", off));
                        }
                    }
                }
            }
            if (jump_to > pos) {
                pos = jump_to;
                continue;
            }
            if (pos + n >= file_size)
                break;
            pos += kScanChunk;
        }
    }

    if (!index) {
        rep.index_recovered = false;
        rep.index_source = "none";
        if (!seed_known) {
            rep.notes.push_back(
                "archive header and trailer UUID/seed were not found; checksum verification is impossible");
        } else {
            rep.notes.push_back(
                "index lost (both primary and secondary copies unreadable); format 1.1 stores filenames, "
                "chunk offsets, codec parameters, and file BLAKE3 digests only in the index");
        }
        if (!rep.intact_blocks.empty()) {
            const std::filesystem::path blk_dir = opts.destination / "_salvaged_blocks";
            std::uint64_t written_total = 0;
            bool dir_ready = opts.dry_run;
            for (auto& sb : rep.intact_blocks) {
                if (stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
                if (opts.max_output_bytes && (sb.stored_size > opts.max_output_bytes ||
                                              written_total > opts.max_output_bytes - sb.stored_size)) {
                    rep.warnings.push_back(
                        std::format("block {}: skipped (max-output limit reached)", sb.block_id));
                    continue;
                }
                if (sb.stored_size > opts.limits.max_block_memory) {
                    rep.warnings.push_back(
                        std::format("block {}: skipped (stored size exceeds memory limit)", sb.block_id));
                    continue;
                }
                if (opts.dry_run) {
                    sb.form = encrypted ? "encrypted-payload"
                                        : (sb.stored_size == sb.raw_size ? "store" : "raw-payload");
                    sb.output_name = std::format("_salvaged_blocks/block-{:06}.{}", sb.block_id,
                                                 sb.form == "store" ? "raw" : "pkbl-payload");
                    continue;
                }
                if (!dir_ready) {
                    std::string derr;
                    if (!ensure_safe_dir_chain(opts.destination, blk_dir, derr))
                        return make_error(ErrorCode::io, derr);
                    dir_ready = true;
                }
                auto payload = read_exact(file, sb.offset + kBlockHeaderSize, sb.stored_size);
                if (!payload) {
                    rep.warnings.push_back(std::format("block {}: {}", sb.block_id, payload.error().message));
                    continue;
                }
                Bytes decoded;
                std::string form = encrypted ? "encrypted-payload" : "raw-payload";
                const Bytes* out_bytes = &*payload;
                if (!encrypted) {
                    if (payload->size() >= 4 && (*payload)[0] == 0x28 && (*payload)[1] == 0xB5 &&
                        (*payload)[2] == 0x2F && (*payload)[3] == 0xFD &&
                        try_probe_decode("zstd", *payload, sb.raw_size, opts.limits.max_block_memory, stop,
                                         decoded)) {
                        form = "zstd";
                        out_bytes = &decoded;
                    } else if (payload->size() >= 3 && (*payload)[0] == 'B' && (*payload)[1] == 'Z' &&
                               (*payload)[2] == 'h' &&
                               try_probe_decode("bzip2", *payload, sb.raw_size, opts.limits.max_block_memory,
                                                stop, decoded)) {
                        form = "bzip2";
                        out_bytes = &decoded;
                    } else if (sb.stored_size == sb.raw_size) {
                        form = "store";
                    }
                }
                if (opts.max_output_bytes && (out_bytes->size() > opts.max_output_bytes ||
                                              written_total > opts.max_output_bytes - out_bytes->size())) {
                    rep.warnings.push_back(
                        std::format("block {}: skipped (max-output limit reached)", sb.block_id));
                    continue;
                }
                const bool is_raw = (form == "store" || form == "zstd" || form == "bzip2");
                const std::string fname =
                    std::format("block-{:06}.{}", sb.block_id, is_raw ? "raw" : "pkbl-payload");
                const std::filesystem::path dst = blk_dir / fname;
                auto of = fs::OutputFile::create_temp_for(dst);
                if (!of) {
                    rep.warnings.push_back(std::format("block {}: {}", sb.block_id, of.error().message));
                    continue;
                }
                if (!out_bytes->empty()) {
                    if (auto ws = of->write_at(0, *out_bytes); !ws) {
                        of->discard();
                        rep.warnings.push_back(std::format("block {}: {}", sb.block_id, ws.error().message));
                        continue;
                    }
                }
                if (auto cs = of->commit(opts.overwrite, false); !cs) {
                    of->discard();
                    rep.warnings.push_back(std::format("block {}: {}", sb.block_id, cs.error().message));
                    continue;
                }
                sb.form = form;
                sb.output_name = "_salvaged_blocks/" + fname;
                written_total += out_bytes->size();
                rep.bytes_written += out_bytes->size();
                ++rep.raw_blocks_written;
            }
            if (rep.raw_blocks_written > 0) {
                rep.notes.push_back(std::format("wrote {} intact verified block(s) to _salvaged_blocks/",
                                                rep.raw_blocks_written));
            }
        }
        rep.seconds = seconds_since(t_start);
        return rep;
    }

    // 4. Index recovered: match intact blocks against index descriptors and compute survivability.
    rep.index_recovered = true;
    const auto& reg = Registry::instance();
    const std::size_t nblocks = index->blocks.size();
    const std::size_t nstreams = index->streams.size();
    std::vector<std::uint8_t> block_matched(nblocks, 0);
    for (std::size_t b = 0; b < nblocks; ++b) {
        auto& bd = index->blocks[b];
        const auto it = intact_by_id.find(b);
        if (it != intact_by_id.end() && it->second.stored_size == bd.stored_size &&
            it->second.raw_size == (encrypted ? 0 : bd.raw_size) &&
            it->second.payload_checksum == bd.payload_checksum) {
            if (it->second.offset != bd.offset) {
                bd.offset = it->second.offset;
                rep.warnings.push_back(std::format("block {}: relocated from offset {}", b, bd.offset));
            }
            block_matched[b] = 1;
        }
    }

    // Record any index block that wasn't already recorded as damaged or intact.
    std::set<std::uint64_t> already_damaged;
    for (const auto& db : rep.damaged_blocks)
        already_damaged.insert(db.block_id);
    for (std::size_t b = 0; b < nblocks; ++b) {
        if (!block_matched[b] && !already_damaged.contains(b)) {
            rep.damaged_blocks.push_back({index->blocks[b].offset, b, "block header missing or corrupted"});
        }
    }

    std::vector<std::uint8_t> block_decodable(nblocks, 0);
    std::vector<std::uint8_t> stream_ok(nstreams, 0);
    auto stages_available = [&](const BlockDesc& bd) {
        for (const auto& s : bd.stages)
            if (!reg.can_decode(s.method.id, s.method.version))
                return false;
        return true;
    };
    const std::size_t max_rounds =
        static_cast<std::size_t>(limits::max_dependency_depth + limits::max_derived_depth + 4);
    for (std::size_t round = 0; round < max_rounds; ++round) {
        bool changed = false;
        for (std::size_t b = 0; b < nblocks; ++b) {
            if (block_decodable[b] || !block_matched[b])
                continue;
            const BlockDesc& bd = index->blocks[b];
            if (!stages_available(bd))
                continue;
            bool deps_ok = true;
            for (const std::uint64_t dep : bd.dependencies) {
                if (dep >= nstreams || !stream_ok[static_cast<std::size_t>(dep)]) {
                    deps_ok = false;
                    break;
                }
            }
            if (deps_ok) {
                block_decodable[b] = 1;
                changed = true;
            }
        }
        for (std::size_t s = 0; s < nstreams; ++s) {
            if (stream_ok[s])
                continue;
            const StreamDesc& sd = index->streams[s];
            bool ok = true;
            if (sd.kind == StreamKind::stored) {
                for (const auto& r : sd.chunks) {
                    for (std::uint64_t k = 0; k < r.count; ++k) {
                        const std::uint64_t cid = r.first + k;
                        if (cid >= index->chunks.size()) {
                            ok = false;
                            break;
                        }
                        const std::uint64_t bid = index->chunks[static_cast<std::size_t>(cid)].block;
                        if (bid >= nblocks || !block_decodable[static_cast<std::size_t>(bid)]) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok)
                        break;
                }
            } else {
                if (!reg.can_decode(sd.method.id, sd.method.version)) {
                    ok = false;
                } else {
                    for (const std::uint64_t in_id : sd.inputs) {
                        if (in_id >= nstreams || !stream_ok[static_cast<std::size_t>(in_id)]) {
                            ok = false;
                            break;
                        }
                    }
                }
            }
            if (ok) {
                stream_ok[s] = 1;
                changed = true;
            }
        }
        if (!changed)
            break;
    }

    Header synth_hdr = header.value_or(Header{});
    synth_hdr.uuid = uuid;
    synth_hdr.mandatory_features = index->mandatory_features;
    Trailer synth_trl = trailer.value_or(Trailer{});
    synth_trl.uuid = uuid;
    synth_trl.archive_size = file_size;
    std::string idx_warn = rep.index_source == "primary" ? "" : ("using " + rep.index_source + " index");
    PACKER_TRY_ASSIGN(ArchiveReader reader,
                      ArchiveReader::open_salvaged(std::move(file), synth_hdr, synth_trl, std::move(*index),
                                                   std::move(keys), opts.limits, std::move(idx_warn)));
    const Index& x = reader.index();
    const std::size_t nentries = x.entries.size();

    // 5. Build safe confined paths for every entry.
    std::vector<std::filesystem::path> dests(nentries);
    std::vector<std::string> displays(nentries);
    std::unordered_map<std::uint64_t, std::map<Native, bool>> taken;
    for (std::size_t i = 0; i < nentries; ++i) {
        const Entry& e = x.entries[i];
        std::string disp = unicode::to_display_utf8(e.name);
        displays[i] = e.parent ? (displays[static_cast<std::size_t>(e.parent - 1)] + "/" + disp) : disp;
        const bool is_dir = e.type == EntryType::directory;
        std::string name = sanitize_component(disp);
        if (name != disp)
            rep.warnings.push_back(std::format("renamed '{}' to '{}' for safe salvage", displays[i], name));
        auto& used = taken[e.parent];
        Native nat = to_native(name);
        if (used.contains(collision_key(nat))) {
            for (unsigned k = 2;; ++k) {
                const std::string cand = with_counter(name, k, is_dir);
                Native cnat = to_native(cand);
                if (!used.contains(collision_key(cnat))) {
                    name = cand;
                    nat = std::move(cnat);
                    break;
                }
            }
        }
        used.emplace(collision_key(nat), true);
        const std::filesystem::path base =
            e.parent == 0 ? opts.destination : dests[static_cast<std::size_t>(e.parent - 1)];
        dests[i] = base / std::filesystem::path(nat);
    }

    // 6. Restore directories and every surviving regular file (verifying BLAKE3-256).
    for (std::size_t i = 0; i < nentries; ++i) {
        if (x.entries[i].type == EntryType::directory) {
            if (!opts.dry_run) {
                std::string derr;
                if (!ensure_safe_dir_chain(opts.destination, dests[i], derr)) {
                    rep.warnings.push_back(std::format("dir '{}': {}", displays[i], derr));
                    continue;
                }
            }
            ++rep.directories;
        }
    }

    for (std::size_t i = 0; i < nentries; ++i) {
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const Entry& e = x.entries[i];
        std::uint64_t sid = e.stream;
        std::uint64_t fsize = e.size;
        Digest256 fdigest = e.digest;
        if (e.type == EntryType::hardlink && e.hardlink_target < nentries) {
            const Entry& tgt = x.entries[static_cast<std::size_t>(e.hardlink_target)];
            if (tgt.type != EntryType::file)
                continue;
            sid = tgt.stream;
            fsize = tgt.size;
            fdigest = tgt.digest;
        } else if (e.type != EntryType::file) {
            continue;
        }

        if (sid >= nstreams || !stream_ok[static_cast<std::size_t>(sid)]) {
            std::vector<std::uint8_t> vs(nstreams, 0);
            std::vector<std::uint8_t> vb(nblocks, 0);
            std::set<std::uint64_t> missing;
            collect_missing_blocks(x, sid, block_decodable, vs, vb, missing);
            std::vector<std::uint64_t> mv(missing.begin(), missing.end());
            std::string reason = mv.empty() ? "required codec/transform unavailable or damaged"
                                            : "depends on damaged or missing block(s)";
            rep.lost_files.push_back({displays[i], fsize, std::move(mv), std::move(reason)});
            continue;
        }
        if (opts.max_output_bytes &&
            (fsize > opts.max_output_bytes || rep.bytes_written > opts.max_output_bytes - fsize)) {
            rep.lost_files.push_back({displays[i], fsize, {}, "max-output limit reached"});
            continue;
        }
        if (auto rc = reader.check_reconstruction(sid); !rc) {
            rep.lost_files.push_back({displays[i], fsize, {}, rc.error().message});
            continue;
        }
        if (opts.dry_run) {
            rep.restored_files.push_back({displays[i], fsize});
            rep.bytes_written += fsize;
            continue;
        }
        std::string derr;
        if (!ensure_safe_dir_chain(opts.destination, dests[i].parent_path(), derr)) {
            rep.lost_files.push_back({displays[i], fsize, {}, derr});
            continue;
        }
        auto of = fs::OutputFile::create_temp_for(dests[i]);
        if (!of) {
            rep.lost_files.push_back({displays[i], fsize, {}, of.error().message});
            continue;
        }
        Blake3 h;
        std::uint64_t written = 0;
        auto rs = reader.read_stream(
            sid,
            [&](ByteSpan chunk) -> Status {
                if (!chunk.empty()) {
                    PACKER_TRY_STATUS(of->write_at(written, chunk));
                    h.update(chunk);
                    written += chunk.size();
                }
                return {};
            },
            stop);
        if (!rs) {
            of->discard();
            if (rs.error().code == ErrorCode::cancelled)
                return make_error(ErrorCode::cancelled, "cancelled");
            rep.lost_files.push_back({displays[i], fsize, {}, rs.error().message});
            continue;
        }
        if (written != fsize || h.finalize() != fdigest) {
            of->discard();
            rep.lost_files.push_back(
                {displays[i], fsize, {}, "decoded content failed BLAKE3-256 check; output removed"});
            continue;
        }
        if (auto cs = of->commit(opts.overwrite, false); !cs) {
            of->discard();
            rep.lost_files.push_back({displays[i], fsize, {}, cs.error().message});
            continue;
        }
        rep.restored_files.push_back({displays[i], fsize});
        rep.bytes_written += fsize;
    }

    rep.seconds = seconds_since(t_start);
    return rep;
}

} // namespace packer::engine
