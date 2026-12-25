#include "engine/salvage.hpp"

#include "archive/codec.hpp"
#include "archive/crypto.hpp"
#include "archive/format.hpp"
#include "archive/pipeline.hpp"
#include "core/checked.hpp"
#include "core/hash.hpp"
#include "core/unicode.hpp"
#include "engine/extract.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "filesystem/metadata.hpp"
#include "filesystem/os.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <unordered_map>
#include <utility>

namespace packer::engine {
namespace {

using namespace archive;

constexpr std::uint64_t kScanChunk = 4ull << 20;
constexpr std::uint64_t kScanOverlap = 64;
constexpr std::uint64_t kMaxMergeBytes = 64ull << 20;
// Records whose checksum fails are read again from their second byte on, so a
// file full of forged headers could make the scan take quadratic time. The scan
// stops checking further records once the failed ones add up to this many times
// the size of the file.
constexpr std::uint64_t kFailedReadFactor = 4;
constexpr std::size_t kMaxDamagedListed = 100'000;
// Steps spent on finding which blocks the lost files miss.
constexpr std::uint64_t kMaxMissingSteps = 16ull << 20;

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

// Creates `dir` directly under `root`, or accepts it when it exists. Never goes
// through a symbolic link or junction.
Status ensure_directory(const std::filesystem::path& root, const std::filesystem::path& dir) {
    if (fs::probe(root) == fs::PathKind::none) {
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        if (ec)
            return make_error(ErrorCode::io, "cannot create destination directory: " + ec.message());
    }
    if (const auto k = fs::probe(root); k != fs::PathKind::directory && k != fs::PathKind::redirect)
        return make_error(ErrorCode::invalid_argument, "the destination is not a directory");
    const auto kind = fs::probe(dir);
    if (kind == fs::PathKind::none)
        return fs::create_directory(dir);
    if (kind != fs::PathKind::directory)
        return make_error(ErrorCode::invalid_argument,
                          "'" + fs::os::display(dir) + "' exists and is not a directory");
    return {};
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

// The offsets in the index are those of the undamaged archive. They may lie
// behind the end of a file that lost some bytes, so only their order is checked:
// the blocks are used where the scan finds them.
std::optional<Index> try_decode_index(const Bytes& rec, std::uint64_t seed, std::uint64_t max_raw,
                                      std::uint64_t max_refs, std::uint64_t begin, const ArchiveKeys* keys) {
    auto decoded = decode_index_record(rec, seed, max_raw, keys);
    if (!decoded)
        return std::nullopt;
    // First the order and range of all references: chunk_references() relies on them.
    if (!validate_index(*decoded, begin, ~std::uint64_t{0}))
        return std::nullopt;
    if (chunk_references(*decoded) > max_refs)
        return std::nullopt;
    return std::move(*decoded);
}

// The encryption record follows the header. Without the header nothing else says
// that the archive is encrypted, and when bytes were cut out or inserted before
// it, the record has moved. Its seeded checksum identifies it.
std::optional<Bytes> find_encryption_record(const fs::InputFile& f, std::uint64_t file_size,
                                            std::uint64_t seed) {
    const auto valid = [&](ByteSpan b) { return decode_encryption_record(b, seed).has_value(); };
    if (range_within(kHeaderSize, kEncryptionRecordSize, file_size))
        if (auto b = read_exact(f, kHeaderSize, kEncryptionRecordSize); b && valid(*b))
            return std::move(*b);
    const auto start = read_exact(f, 0, std::min(file_size, kScanChunk));
    if (!start)
        return std::nullopt;
    for (std::size_t i = 0; i + kEncryptionRecordSize <= start->size(); ++i) {
        const ByteSpan b = ByteSpan(*start).subspan(i, kEncryptionRecordSize);
        if (read_le32(b.data()) == kEncryptionMagic && valid(b))
            return Bytes(b.begin(), b.end());
    }
    return std::nullopt;
}

// Damaged sectors usually read as zeros, so where one copy has a hole the other
// one still has the byte. The holes start at sectors of the disk, not of the
// record, so nothing is assumed about where they are. The caller checks the
// checksum of the result.
std::optional<Bytes> merge_index_copies(const Bytes& a, const Bytes& b) {
    if (a.size() != b.size())
        return std::nullopt;
    Bytes out(a.size());
    for (std::size_t i = 0; i < a.size(); ++i)
        out[i] = static_cast<std::uint8_t>(a[i] | b[i]);
    return out;
}

enum class BlockState : std::uint8_t {
    decodable,
    damaged,    // header or payload missing, or its checksum fails
    no_decoder, // this build has no decoder for one of its methods
    too_large,  // needs more decode memory than the limit allows
    waiting,    // intact, but a stream it depends on cannot be decoded
};

struct Loss {
    std::vector<std::uint64_t> blocks; // damaged blocks, ascending
    std::string reason;
};

// Finds out why a stream cannot be decoded.
class LossFinder {
public:
    LossFinder(const Index& x, const std::vector<BlockState>& states)
        : x_(x), states_(states), seen_streams_(x.streams.size()), seen_blocks_(x.blocks.size()) {}

    [[nodiscard]] bool gave_up() const noexcept { return steps_ == 0; }

    Loss of(std::uint64_t stream) {
        ++round_;
        Loss loss;
        bool no_decoder = false;
        bool too_large = false;
        std::vector<std::uint64_t> todo{stream};
        while (!todo.empty() && spend()) {
            const auto id = static_cast<std::size_t>(todo.back());
            todo.pop_back();
            if (id >= seen_streams_.size() || !first_visit(seen_streams_, id))
                continue;
            const StreamDesc& s = x_.streams[id];
            if (s.kind == StreamKind::derived &&
                !Registry::instance().can_decode(s.method.id, s.method.version))
                no_decoder = true;
            todo.insert(todo.end(), s.inputs.begin(), s.inputs.end());
            for (const auto& r : s.chunks)
                for (std::uint64_t c = r.first; c < r.first + r.count && c < x_.chunks.size() && spend();
                     ++c) {
                    const auto b = static_cast<std::size_t>(x_.chunks[static_cast<std::size_t>(c)].block);
                    if (b >= seen_blocks_.size() || !first_visit(seen_blocks_, b))
                        continue;
                    const auto& deps = x_.blocks[b].dependencies;
                    switch (states_[b]) {
                    case BlockState::decodable:
                        break;
                    case BlockState::damaged:
                        loss.blocks.push_back(b);
                        break;
                    case BlockState::no_decoder:
                        no_decoder = true;
                        break;
                    case BlockState::too_large:
                        too_large = true;
                        break;
                    case BlockState::waiting:
                        todo.insert(todo.end(), deps.begin(), deps.end());
                        break;
                    }
                }
        }
        std::ranges::sort(loss.blocks);
        if (!loss.blocks.empty())
            loss.reason = "depends on damaged or missing blocks";
        else if (no_decoder)
            loss.reason = "needs a codec or transform this build does not have";
        else if (too_large)
            loss.reason = "needs more memory to decode than the limit allows";
        else
            loss.reason = "depends on data that cannot be decoded";
        return loss;
    }

private:
    bool spend() noexcept {
        if (steps_ == 0)
            return false;
        --steps_;
        return true;
    }
    bool first_visit(std::vector<std::uint32_t>& seen, std::size_t id) const {
        return std::exchange(seen[id], round_) != round_;
    }

    const Index& x_;
    const std::vector<BlockState>& states_;
    std::vector<std::uint32_t> seen_streams_;
    std::vector<std::uint32_t> seen_blocks_;
    std::uint32_t round_ = 0;
    std::uint64_t steps_ = kMaxMissingSteps;
};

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

    const bool header_says_encrypted = header && (header->mandatory_features & mandatory::encryption) != 0;
    std::optional<Bytes> key_record;
    if (seed_known && (header_says_encrypted || !header))
        key_record = find_encryption_record(file, file_size, seed);
    const bool encrypted = header_says_encrypted || key_record.has_value();
    rep.encrypted = encrypted;
    std::shared_ptr<const ArchiveKeys> keys;
    if (key_record && !opts.password) {
        rep.warnings.push_back("archive is encrypted and no password was given; only block checksums can be "
                               "checked");
    } else if (key_record) {
        if (auto pw = opts.password(); !pw) {
            rep.warnings.push_back("password unavailable: " + pw.error().message);
        } else if (const auto rec = decode_encryption_record(*key_record, seed)) {
            auto k = ArchiveKeys::open(pw->view(), *rec, uuid, opts.limits.max_kdf_memory);
            if (k)
                keys = std::make_shared<const ArchiveKeys>(std::move(*k));
            else
                rep.warnings.push_back("cannot unlock encrypted archive: " + k.error().message);
        }
    } else if (encrypted) {
        rep.warnings.push_back("encryption record is damaged; the archive cannot be unlocked");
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
                                                    opts.limits.max_chunk_references, begin, keys.get())) {
                        index = std::move(*idx);
                        rep.index_source = "primary";
                        if (trailer->secondary_index_offset != 0) {
                            const auto copy =
                                trailer->secondary_index_offset >= begin &&
                                        range_within(trailer->secondary_index_offset, irec_sz, file_size)
                                    ? read_exact(file, trailer->secondary_index_offset, irec_sz)
                                    : make_error(ErrorCode::corrupt, "outside the file");
                            if (!copy || *copy != *prim_bytes)
                                rep.warnings.push_back("the second copy of the index is damaged");
                        }
                    }
                }
            }
            if (!index && trailer->secondary_index_offset != 0 && trailer->secondary_index_offset >= begin &&
                range_within(trailer->secondary_index_offset, irec_sz, file_size)) {
                if (auto rb = read_exact(file, trailer->secondary_index_offset, irec_sz)) {
                    sec_bytes = std::move(*rb);
                    if (auto idx = try_decode_index(*sec_bytes, seed, max_index_raw,
                                                    opts.limits.max_chunk_references, begin, keys.get())) {
                        index = std::move(*idx);
                        rep.index_source = "secondary";
                        rep.warnings.push_back("primary index damaged; recovered from secondary copy");
                    }
                }
            }
            if (!index && prim_bytes && sec_bytes && irec_sz <= kMaxMergeBytes) {
                if (const auto merged = merge_index_copies(*prim_bytes, *sec_bytes)) {
                    if (auto idx = try_decode_index(*merged, seed, max_index_raw,
                                                    opts.limits.max_chunk_references, begin, keys.get())) {
                        index = std::move(*idx);
                        rep.index_source = "merged";
                        rep.warnings.push_back("both index copies are damaged; rebuilt the index from the "
                                               "parts that each still has");
                    }
                }
            }
        }
    }

    // 3. Walk the file scanning for PKBL block headers (and PKIX index records if still needed).
    std::unordered_map<std::uint64_t, SalvagedBlock> intact_by_id;
    std::uint64_t failed_reads_left = kFailedReadFactor * std::min(file_size, ~std::uint64_t{0} / 8);
    bool scan_limited = false;
    // Whether a record of `size` bytes may still be read; counts it as failed.
    const auto may_read = [&](std::uint64_t size) {
        if (size > failed_reads_left) {
            scan_limited = true;
            return false;
        }
        failed_reads_left -= size;
        return true;
    };
    const auto add_damaged = [&](std::uint64_t offset, std::uint64_t id, std::string reason) {
        if (rep.damaged_blocks.size() < kMaxDamagedListed)
            rep.damaged_blocks.push_back({offset, id, std::move(reason)});
        else
            scan_limited = true;
    };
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
            std::uint64_t next_pos = pos + kScanChunk;
            bool leave_buffer = false;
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
                            add_damaged(off, bh->block_id,
                                        "block payload extends past end of file or exceeds limit");
                            continue;
                        }
                        if (!may_read(bh->stored_size))
                            continue;
                        bool cancelled = false;
                        if (verify_block_payload(file, off + kBlockHeaderSize, bh->stored_size, seed,
                                                 bh->payload_checksum, stop, cancelled)) {
                            failed_reads_left += bh->stored_size;
                            SalvagedBlock sb{off,          bh->block_id,         bh->stored_size,
                                             bh->raw_size, bh->payload_checksum, {},
                                             "indexed"};
                            rep.intact_blocks.push_back(sb);
                            intact_by_id.try_emplace(bh->block_id, sb);
                            // Go on behind the block, in this buffer if the next header can be in it: small
                            // blocks would otherwise each cost another read of the whole buffer.
                            const std::uint64_t end = off + kBlockHeaderSize + bh->stored_size;
                            if (end - pos + kBlockHeaderSize <= n) {
                                next_pos = std::max(next_pos, end);
                                i = static_cast<std::size_t>(end - pos) - 1;
                                continue;
                            }
                            next_pos = end;
                            leave_buffer = true;
                            break;
                        }
                        if (cancelled)
                            return make_error(ErrorCode::cancelled, "cancelled");
                        add_damaged(off, bh->block_id, "payload checksum mismatch");
                    } else if (read_le32(buf.data() + i + 4) == kBlockHeaderSize) {
                        const std::uint64_t bid = read_le64(buf.data() + i + 8);
                        const std::uint64_t ssz = read_le64(buf.data() + i + 16);
                        const std::uint64_t rsz = read_le64(buf.data() + i + 24);
                        if (rsz <= limits::max_block_raw &&
                            range_within(off + kBlockHeaderSize, ssz, file_size)) {
                            add_damaged(off, bid,
                                        "cannot verify block checksum without archive header/trailer UUID");
                        }
                    }
                } else if (magic == kIndexMagic && !index && seed_known && (!encrypted || keys != nullptr)) {
                    const std::uint64_t off = pos + i;
                    auto ih = decode_index_header(ByteSpan(buf.data() + i, kIndexHeaderSize), seed);
                    if (!ih || ih->raw_size > max_index_raw || ih->stored_size > max_index_stored)
                        continue;
                    if (!range_within(off + kIndexHeaderSize, ih->stored_size, file_size) ||
                        !may_read(ih->stored_size))
                        continue;
                    if (auto rec = read_exact(file, off, kIndexHeaderSize + ih->stored_size)) {
                        if (auto idx =
                                try_decode_index(*rec, seed, max_index_raw, opts.limits.max_chunk_references,
                                                 begin, keys.get())) {
                            index = std::move(*idx);
                            rep.index_source = "scanned";
                            rep.warnings.push_back(
                                std::format("recovered index record by scanning at offset {}", off));
                        }
                    }
                }
            }
            if (!leave_buffer && pos + n >= file_size)
                break;
            pos = next_pos;
        }
    }

    if (scan_limited)
        rep.warnings.push_back("the file has more damaged or false block headers than are worth checking; "
                               "some were left out");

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
            if (opts.check_free_space && !opts.dry_run) {
                std::uint64_t need = 0;
                for (const auto& sb : rep.intact_blocks)
                    need += encrypted ? sb.stored_size : std::max(sb.stored_size, sb.raw_size);
                if (opts.max_output_bytes)
                    need = std::min(need, opts.max_output_bytes);
                if (const auto free = fs::available_bytes(opts.destination); free && need > *free)
                    return make_error(ErrorCode::limit_exceeded,
                                      std::format("the intact blocks can need {} bytes, more than the {} "
                                                  "bytes free at the destination",
                                                  need, *free));
            }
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
                if (!dir_ready) {
                    PACKER_TRY_STATUS(ensure_directory(opts.destination, blk_dir));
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
                if (const auto kind = fs::probe(dst); kind != fs::PathKind::none) {
                    const char* reason = nullptr;
                    if (kind == fs::PathKind::directory)
                        reason = "a directory with its name already exists";
                    else if (!opts.overwrite)
                        reason = "a file with its name already exists";
                    else if (fs::is_same_file(dst, st))
                        reason = "its name belongs to the archive that is being read";
                    if (reason) {
                        rep.warnings.push_back(std::format("block {}: not written: {}", sb.block_id, reason));
                        continue;
                    }
                }
                if (!opts.dry_run) {
                    auto of = fs::OutputFile::create_temp_for(dst);
                    if (!of) {
                        rep.warnings.push_back(std::format("block {}: {}", sb.block_id, of.error().message));
                        continue;
                    }
                    if (!out_bytes->empty()) {
                        if (auto ws = of->write_at(0, *out_bytes); !ws) {
                            of->discard();
                            rep.warnings.push_back(
                                std::format("block {}: {}", sb.block_id, ws.error().message));
                            continue;
                        }
                    }
                    if (auto cs = of->commit(opts.overwrite, false); !cs) {
                        of->discard();
                        rep.warnings.push_back(std::format("block {}: {}", sb.block_id, cs.error().message));
                        continue;
                    }
                }
                sb.form = form;
                sb.output_name = "_salvaged_blocks/" + fname;
                written_total += out_bytes->size();
                rep.bytes_written += out_bytes->size();
                ++rep.raw_blocks_written;
            }
            if (rep.raw_blocks_written > 0) {
                rep.notes.push_back(std::format("{} {} intact verified block(s) to _salvaged_blocks/",
                                                opts.dry_run ? "would write" : "wrote",
                                                rep.raw_blocks_written));
            }
        }
        rep.seconds = seconds_since(t_start);
        return rep;
    }

    // 4. Index recovered: find out which blocks and streams can still be decoded.
    rep.index_recovered = true;
    const auto& reg = Registry::instance();
    const std::size_t nblocks = index->blocks.size();
    const std::size_t nstreams = index->streams.size();
    std::vector<BlockState> states(nblocks, BlockState::damaged);
    {
        std::vector<std::uint8_t> listed(nblocks);
        for (const auto& db : rep.damaged_blocks)
            if (db.block_id < nblocks)
                listed[static_cast<std::size_t>(db.block_id)] = 1;
        for (std::size_t b = 0; b < nblocks; ++b) {
            auto& bd = index->blocks[b];
            const auto it = intact_by_id.find(b);
            if (it == intact_by_id.end() || it->second.stored_size != bd.stored_size ||
                it->second.raw_size != (encrypted ? 0 : bd.raw_size) ||
                it->second.payload_checksum != bd.payload_checksum) {
                if (!listed[b])
                    rep.damaged_blocks.push_back({bd.offset, b, "block header missing or corrupted"});
                continue;
            }
            if (it->second.offset != bd.offset) {
                rep.warnings.push_back(std::format("block {}: found at offset {} instead of {}", b,
                                                   it->second.offset, bd.offset));
                bd.offset = it->second.offset;
            }
            const auto need = block_decode_memory(bd);
            if (std::ranges::any_of(
                    bd.stages, [&](const auto& s) { return !reg.can_decode(s.method.id, s.method.version); }))
                states[b] = BlockState::no_decoder;
            else if (!need || *need > opts.limits.max_block_memory)
                states[b] = BlockState::too_large;
            else
                states[b] = BlockState::waiting;
        }
    }

    std::vector<std::uint8_t> stream_ok(nstreams, 0);
    const auto all_streams_ok = [&](const std::vector<std::uint64_t>& ids) {
        return std::ranges::all_of(
            ids, [&](std::uint64_t id) { return id < nstreams && stream_ok[static_cast<std::size_t>(id)]; });
    };
    const auto chunks_ok = [&](const StreamDesc& sd) {
        for (const auto& r : sd.chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                if (c >= index->chunks.size())
                    return false;
                const std::uint64_t b = index->chunks[static_cast<std::size_t>(c)].block;
                if (b >= nblocks || states[static_cast<std::size_t>(b)] != BlockState::decodable)
                    return false;
            }
        return true;
    };
    const std::size_t max_rounds =
        static_cast<std::size_t>(limits::max_dependency_depth + limits::max_derived_depth + 4);
    for (std::size_t round = 0; round < max_rounds; ++round) {
        bool changed = false;
        for (std::size_t b = 0; b < nblocks; ++b)
            if (states[b] == BlockState::waiting && all_streams_ok(index->blocks[b].dependencies)) {
                states[b] = BlockState::decodable;
                changed = true;
            }
        for (std::size_t s = 0; s < nstreams; ++s) {
            if (stream_ok[s])
                continue;
            const StreamDesc& sd = index->streams[s];
            if (sd.kind == StreamKind::stored
                    ? chunks_ok(sd)
                    : reg.can_decode(sd.method.id, sd.method.version) && all_streams_ok(sd.inputs)) {
                stream_ok[s] = 1;
                changed = true;
            }
        }
        if (!changed)
            break;
    }

    // 5. List the files that are lost. A file whose content survives is worth
    // restoring without an alternate data stream that does not.
    const std::size_t nentries = index->entries.size();
    std::vector<std::uint8_t> leave_out(nentries, 0);
    LossFinder finder(*index, states);
    for (std::size_t i = 0; i < nentries; ++i) {
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        Entry& e = index->entries[i];
        const Entry* content = &e;
        if (e.type == EntryType::hardlink)
            content = &index->entries[static_cast<std::size_t>(e.hardlink_target)];
        if (content->type == EntryType::file && !all_streams_ok({content->stream})) {
            auto loss = finder.of(content->stream);
            rep.lost_files.push_back({entry_display_path(*index, i), content->size, std::move(loss.blocks),
                                      std::move(loss.reason)});
            leave_out[i] = 1;
            continue;
        }
        std::erase_if(e.meta.alt_streams, [&](const auto& a) {
            if (all_streams_ok({a.stream}))
                return false;
            rep.warnings.push_back(std::format("{}:{}: the alternate data stream is lost: it {}",
                                               entry_display_path(*index, i),
                                               unicode::to_display_utf8(a.name), finder.of(a.stream).reason));
            return true;
        });
    }
    if (finder.gave_up())
        rep.warnings.push_back(
            "so many files are lost that the damaged blocks are not listed for all of them");

    // 6. Hand what is left to the normal extraction, so that names, links, times
    // and attributes, digests and the output limits are treated the same way.
    Header synth_hdr = header.value_or(Header{});
    synth_hdr.uuid = uuid;
    synth_hdr.mandatory_features = index->mandatory_features;
    Trailer synth_trl = trailer.value_or(Trailer{});
    synth_trl.uuid = uuid;
    synth_trl.archive_size = file_size;
    PACKER_TRY_ASSIGN(ArchiveReader reader,
                      ArchiveReader::open_salvaged(std::move(file), synth_hdr, synth_trl, std::move(*index),
                                                   std::move(keys), opts.limits, {}));
    ExtractOptions xo;
    xo.archive = opts.archive;
    xo.destination = opts.destination;
    xo.existing = opts.overwrite ? ExistingPolicy::overwrite : ExistingPolicy::fail;
    xo.names = NamePolicy::map;
    xo.collisions = CollisionPolicy::rename;
    xo.links = opts.restore_links ? LinkPolicy::restore : LinkPolicy::skip;
    xo.continue_on_error = true;
    xo.dry_run = opts.dry_run;
    xo.check_free_space = opts.check_free_space;
    xo.max_output_bytes = opts.max_output_bytes;
    xo.limits = opts.limits;
    PACKER_TRY_ASSIGN(const ExtractReport er, extract_opened(reader, xo, std::move(leave_out), pr, stop));
    if (stop.stop_requested())
        return make_error(ErrorCode::cancelled, "cancelled");

    const Index& x = reader.index();
    const auto notes = item_notes(er);
    for (std::size_t k = 0; k < er.items.size(); ++k) {
        const ItemResult& item = er.items[k];
        const bool written = item.outcome == ItemOutcome::restored || item.outcome == ItemOutcome::differs;
        const Entry* e = &x.entries[static_cast<std::size_t>(item.entry)];
        if (e->type == EntryType::hardlink)
            e = &x.entries[static_cast<std::size_t>(e->hardlink_target)];
        if (e->type == EntryType::file && !written) {
            std::string reason;
            for (const auto& n : notes[k])
                reason += (reason.empty() ? "" : "; ") + n;
            rep.lost_files.push_back(
                {item.path, e->size, {}, reason.empty() ? item_outcome_name(item.outcome) : reason});
            continue;
        }
        for (const auto& n : notes[k])
            rep.warnings.push_back(item.path + ": " + n);
        if (e->type == EntryType::file)
            rep.restored_files.push_back({item.path, e->size});
        else if (written && e->type == EntryType::directory)
            ++rep.directories;
        else if (written)
            ++rep.links;
    }
    rep.bytes_written = er.dry_run ? er.planned_bytes : er.bytes_written;

    rep.seconds = seconds_since(t_start);
    return rep;
}

} // namespace packer::engine
