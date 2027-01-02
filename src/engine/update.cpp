#include "engine/update.hpp"

#include "archive/codec.hpp"
#include "archive/pipeline.hpp"
#include "archive/recovery.hpp"
#include "archive/writer.hpp"
#include "core/async.hpp"
#include "core/unicode.hpp"
#include "engine/create_internal.hpp"
#include "engine/old_version.hpp"
#include "engine/policy.hpp"
#include "engine/report_json.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "filesystem/os.hpp"
#include "filesystem/scan.hpp"
#include "registry/method_ids.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace packer::engine {

const char* update_action_name(UpdateAction a) noexcept {
    switch (a) {
    case UpdateAction::added:
        return "added";
    case UpdateAction::changed:
        return "changed";
    case UpdateAction::moved:
        return "moved";
    case UpdateAction::deleted:
        return "deleted";
    case UpdateAction::kept_deleted:
        return "kept_deleted";
    case UpdateAction::unchanged:
        return "unchanged";
    case UpdateAction::untouched:
        return "untouched";
    }
    return "unknown";
}

namespace {

using namespace archive;
using detail::Builder;
using detail::BuilderBudgets;
using detail::copy_parts;
using detail::copy_stream_reencode;
using detail::read_stream_into;
using detail::ReadOutcome;
using detail::same_path;
using detail::SharedStreams;
using detail::SimilarStreams;
namespace stdfs = std::filesystem;

// The share of an updated archive that may be bytes of files that are gone, in hundredths of a percent.
constexpr std::uint64_t kMaxDeadBps = 300;
// The share that may be bytes which only other blocks read, as the old versions of what they hold, in
// percent.
constexpr std::uint64_t kMaxReadOnlyPercent = 10;
// How much of a changed file may count as a dictionary for what is new in it, before that is known.
constexpr std::uint64_t kMaxSpentPerFile = 256u << 10;
// How much content of old versions is held for dictionaries. When more changes, the new blocks are too large
// for one.
constexpr std::uint64_t kMaxOldContent = 32u << 20;
// How many blocks a block may read one after the other that others read in turn.
constexpr std::uint32_t kMaxReadDepth = 2;

Error damaged_archive_error(const Error& err) {
    if (err.code == ErrorCode::corrupt || err.code == ErrorCode::verification_failed) {
        if (err.message.find("repair") == std::string::npos)
            return Error{err.code,
                         err.message + "; archive is damaged (use 'repair' if it has a recovery record)"};
    }
    return err;
}

std::string component_key(NameEncoding enc, std::string_view name) {
    std::string k;
    k.reserve(name.size() + 1);
    k.push_back(static_cast<char>(static_cast<std::uint8_t>(enc) + 1));
    k.append(name);
    return k;
}

// Effective content of a file or hardlink entry in the old index.
struct OldFileContent {
    bool file_like = false;
    std::size_t target_entry = 0;
    std::uint64_t stored_size = 0;
    std::uint64_t stream = 0;
    Digest256 stored_digest{};
    std::optional<ContentOrigin> content_origin;
    std::uint64_t orig_size = 0;
    Digest256 orig_digest{};
};

OldFileContent resolve_old_content(const Index& x, std::size_t idx) {
    OldFileContent out;
    const Entry& e = x.entries[idx];
    std::size_t target = idx;
    if (e.type == EntryType::hardlink) {
        if (e.hardlink_target >= x.entries.size())
            return out;
        target = static_cast<std::size_t>(e.hardlink_target);
    } else if (e.type != EntryType::file) {
        return out;
    }
    const Entry& fe = x.entries[target];
    if (fe.type != EntryType::file)
        return out;
    out.file_like = true;
    out.target_entry = target;
    out.stored_size = fe.size;
    out.stream = fe.stream;
    out.stored_digest = fe.digest;
    out.content_origin = fe.meta.content_origin;
    out.orig_size = fe.meta.content_origin ? fe.meta.content_origin->size : fe.size;
    out.orig_digest = fe.meta.content_origin ? fe.meta.content_origin->digest : fe.digest;
    return out;
}

// Whether an error is about the job and not about the file that was being read.
bool is_fatal(const Error& e) {
    return e.code == ErrorCode::cancelled || e.code == ErrorCode::out_of_memory ||
           e.code == ErrorCode::limit_exceeded || e.code == ErrorCode::internal;
}

Result<Digest256> hash_disk_file(const stdfs::path& path, const std::optional<fs::FileStamp>& expected_id,
                                 std::uint64_t expected_size, Progress& pr, const std::stop_token& stop) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        PACKER_TRY_ASSIGN(fs::InputFile f,
                          expected_id ? fs::InputFile::open_source(path) : fs::InputFile::open(path));
        PACKER_TRY_ASSIGN(const fs::FileStamp before, f.stamp());
        if (expected_id && !before.same_identity(*expected_id))
            return make_error(ErrorCode::changed_during_read,
                              "source file identity changed since scanning (replaced with another file or "
                              "link)");
        if (before.size != expected_size)
            return make_error(ErrorCode::changed_during_read, "source file size changed since scanning");
        auto stamp_unchanged = [&]() -> Result<bool> {
            PACKER_TRY_ASSIGN(const fs::FileStamp cur, f.stamp());
            return cur.same_identity(before) && cur.size == before.size && cur.mtime_ns == before.mtime_ns &&
                   cur.change_ns == before.change_ns;
        };
        Bytes buf(static_cast<std::size_t>(std::min<std::uint64_t>(before.size, 4u << 20)));
        Blake3 h;
        std::uint64_t off = 0;
        bool changed = false;
        while (off < before.size) {
            pr.pause_point(stop);
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const std::size_t want =
                static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), before.size - off));
            PACKER_TRY_ASSIGN(const std::size_t got, f.read_at(off, MutableByteSpan(buf).first(want)));
            if (got == 0) {
                changed = true;
                break;
            }
            h.update(ByteSpan(buf).first(got));
            off += got;
            if (off < before.size) {
                PACKER_TRY_ASSIGN(const bool ok, stamp_unchanged());
                if (!ok) {
                    changed = true;
                    break;
                }
            }
        }
        PACKER_TRY_ASSIGN(const bool same, stamp_unchanged());
        std::uint8_t extra = 0;
        const auto more = f.read_at(before.size, MutableByteSpan(&extra, 1));
        if (changed || !same || (more && *more != 0))
            continue;
        return h.finalize();
    }
    return make_error(ErrorCode::changed_during_read, "file kept changing while it was hashed");
}

Result<bool> alt_streams_reusable(const Entry& old_e, const fs::ScanEntry& new_se, bool check_content,
                                  Progress& pr, const std::stop_token& stop) {
    if (old_e.meta.alt_streams.empty() && new_se.alt_streams.empty())
        return true;
    if (old_e.meta.alt_streams.size() != new_se.alt_streams.size())
        return false;
    if (!old_e.meta.mtime_ns.has_value() || !new_se.entry.meta.mtime_ns.has_value() ||
        *old_e.meta.mtime_ns != *new_se.entry.meta.mtime_ns)
        return false;
    std::vector<const AltStream*> old_sorted;
    old_sorted.reserve(old_e.meta.alt_streams.size());
    for (const auto& a : old_e.meta.alt_streams)
        old_sorted.push_back(&a);
    std::sort(old_sorted.begin(), old_sorted.end(),
              [](const AltStream* a, const AltStream* b) { return a->name < b->name; });
    std::vector<const fs::AltStreamSource*> new_sorted;
    new_sorted.reserve(new_se.alt_streams.size());
    for (const auto& a : new_se.alt_streams)
        new_sorted.push_back(&a);
    std::sort(new_sorted.begin(), new_sorted.end(),
              [](const fs::AltStreamSource* a, const fs::AltStreamSource* b) { return a->name < b->name; });
    for (std::size_t i = 0; i < old_sorted.size(); ++i) {
        if (old_sorted[i]->name != new_sorted[i]->name || old_sorted[i]->size != new_sorted[i]->size)
            return false;
        if (check_content) {
#if defined(_WIN32)
            const stdfs::path ap = new_se.source.native() + L":" + unicode::wtf8_to_wide(new_sorted[i]->name);
#else
            const stdfs::path ap = new_se.source;
#endif
            auto dh = hash_disk_file(ap, std::nullopt, new_sorted[i]->size, pr, stop);
            if (!dh)
                return std::unexpected(dh.error());
            if (*dh != old_sorted[i]->digest)
                return false;
        }
    }
    return true;
}

std::uint64_t interval_union_bytes(std::vector<std::pair<std::uint64_t, std::uint64_t>>& intervals) {
    if (intervals.empty())
        return 0;
    std::sort(intervals.begin(), intervals.end());
    std::uint64_t total = 0;
    std::uint64_t cur_lo = intervals[0].first;
    std::uint64_t cur_hi = intervals[0].second;
    for (std::size_t i = 1; i < intervals.size(); ++i) {
        const auto [lo, hi] = intervals[i];
        if (lo <= cur_hi) {
            cur_hi = std::max(cur_hi, hi);
        } else {
            total += cur_hi - cur_lo;
            cur_lo = lo;
            cur_hi = hi;
        }
    }
    total += cur_hi - cur_lo;
    return total;
}

enum class ContentSource : std::uint8_t {
    none,
    keep_old_stream,
    encode_disk_file,
    reencode_old_stream,
    hardlink_to_plan,
};

struct PlannedAlt {
    std::string name;
    bool keep_old = false;
    bool from_old_archive = false; // re-encode from reader when !keep_old
    std::uint64_t old_stream = 0;
    std::uint64_t size = 0;
    Digest256 old_digest{};
};

struct PlannedEntry {
    std::size_t parent_plan_idx = std::numeric_limits<std::size_t>::max();
    Entry entry;
    ContentSource source = ContentSource::none;
    std::optional<std::size_t> old_entry_idx;
    std::optional<std::size_t> scan_idx;
    std::size_t hardlink_plan_idx = std::numeric_limits<std::size_t>::max();
    std::uint64_t old_stream = 0;
    std::uint64_t old_size = 0;
    Digest256 old_digest{};
    std::optional<ContentOrigin> old_origin;
    std::vector<PlannedAlt> alts;
    std::string display_path;
    bool was_kept = false; // unchanged, but a block of it is not kept: what is in the others stays there
};

void mark_stream_recursive(const Index& old_idx, std::uint64_t stream_id, std::vector<bool>& stream_used,
                           std::vector<bool>& block_used,
                           std::vector<std::vector<std::pair<std::uint64_t, std::uint64_t>>>& used_ranges) {
    std::vector<std::uint64_t> stack;
    stack.push_back(stream_id);
    while (!stack.empty()) {
        const std::uint64_t sid = stack.back();
        stack.pop_back();
        if (sid >= old_idx.streams.size() || stream_used[static_cast<std::size_t>(sid)])
            continue;
        stream_used[static_cast<std::size_t>(sid)] = true;
        const StreamDesc& s = old_idx.streams[static_cast<std::size_t>(sid)];
        if (s.kind == StreamKind::derived) {
            for (const auto in : s.inputs)
                stack.push_back(in);
            continue;
        }
        for (const auto& r : s.chunks) {
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                const ChunkDesc& ch = old_idx.chunks[static_cast<std::size_t>(c)];
                const auto bi = static_cast<std::size_t>(ch.block);
                block_used[bi] = true;
                if (ch.length > 0)
                    used_ranges[bi].emplace_back(ch.offset, ch.offset + ch.length);
            }
        }
    }
}

// Takes chunks and streams out of an index that nothing in it reads.
void drop_unread(Index& x) {
    std::vector<bool> read(x.streams.size());
    for (const auto& e : x.entries) {
        if (e.type == EntryType::file)
            read[static_cast<std::size_t>(e.stream)] = true;
        for (const auto& a : e.meta.alt_streams)
            read[static_cast<std::size_t>(a.stream)] = true;
    }
    for (const auto& b : x.blocks)
        for (const auto dep : b.dependencies)
            read[static_cast<std::size_t>(dep)] = true;
    std::vector<bool> chunk_read(x.chunks.size());
    for (std::size_t s = x.streams.size(); s-- > 0;) {
        if (!read[s])
            continue;
        for (const auto in : x.streams[s].inputs) // smaller identifiers
            read[static_cast<std::size_t>(in)] = true;
        for (const auto& r : x.streams[s].chunks)
            std::fill_n(chunk_read.begin() + static_cast<std::ptrdiff_t>(r.first), r.count, true);
    }
    const auto renumber = [](auto& items, const std::vector<bool>& keep) {
        std::vector<std::uint64_t> to(items.size());
        std::size_t n = 0;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (!keep[i])
                continue;
            to[i] = n;
            if (n != i)
                items[n] = std::move(items[i]);
            ++n;
        }
        items.resize(n);
        return to;
    };
    const auto chunk_to = renumber(x.chunks, chunk_read);
    const auto stream_to = renumber(x.streams, read);
    for (auto& s : x.streams) {
        for (auto& in : s.inputs)
            in = stream_to[static_cast<std::size_t>(in)];
        for (auto& r : s.chunks) // all of a range is read, so it stays in one piece
            r.first = chunk_to[static_cast<std::size_t>(r.first)];
    }
    for (auto& b : x.blocks)
        for (auto& dep : b.dependencies)
            dep = stream_to[static_cast<std::size_t>(dep)];
    for (auto& e : x.entries) {
        if (e.type == EntryType::file)
            e.stream = stream_to[static_cast<std::size_t>(e.stream)];
        for (auto& a : e.meta.alt_streams)
            a.stream = stream_to[static_cast<std::size_t>(a.stream)];
    }
}

// How many blocks have to be decoded one after the other for each: 0 for one that reads no other.
std::vector<std::uint32_t> block_depths(const Index& x) {
    std::vector<std::uint32_t> blocks(x.blocks.size());
    std::vector<std::int64_t> streams(x.streams.size(), -1);
    const auto stream_depth = [&](auto& self, std::uint64_t id) -> std::uint32_t {
        auto& memo = streams[static_cast<std::size_t>(id)];
        if (memo >= 0)
            return static_cast<std::uint32_t>(memo);
        const StreamDesc& s = x.streams[static_cast<std::size_t>(id)];
        std::uint32_t depth = 0;
        for (const auto in : s.inputs)
            depth = std::max(depth, self(self, in));
        for (const auto& r : s.chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                depth = std::max(
                    depth, blocks[static_cast<std::size_t>(x.chunks[static_cast<std::size_t>(c)].block)]);
        memo = depth;
        return depth;
    };
    for (std::size_t b = 0; b < blocks.size(); ++b)
        for (const auto dep : x.blocks[b].dependencies) // of blocks before it
            blocks[b] = std::max(blocks[b], stream_depth(stream_depth, dep) + 1);
    return blocks;
}

bool stream_touches_dropped(const Index& old_idx, std::uint64_t stream_id,
                            const std::vector<bool>& drop_block, std::vector<std::int8_t>& memo) {
    const auto si = static_cast<std::size_t>(stream_id);
    if (memo[si] >= 0)
        return memo[si] != 0;
    const StreamDesc& s = old_idx.streams[si];
    bool hit = false;
    if (s.kind == StreamKind::derived) {
        for (const auto in : s.inputs) {
            if (stream_touches_dropped(old_idx, in, drop_block, memo)) {
                hit = true;
                break;
            }
        }
    } else {
        for (const auto& r : s.chunks) {
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                if (drop_block[static_cast<std::size_t>(old_idx.chunks[static_cast<std::size_t>(c)].block)]) {
                    hit = true;
                    break;
                }
            }
            if (hit)
                break;
        }
    }
    memo[si] = hit ? 1 : 0;
    return hit;
}

} // namespace

Result<UpdateReport> update_archive(const UpdateOptions& options, Progress& pr,
                                    const std::stop_token& external_stop) {
    UpdateOptions o = options;
    UpdateReport rep;
    rep.archive = o.archive;
    rep.dry_run = o.dry_run;
    if (o.inputs.empty() && !o.remove)
        return make_error(ErrorCode::invalid_argument, "no inputs given");
    if (o.remove) {
        o.inputs.clear();
        o.purge_deleted = true;
    }
    if (o.purge_deleted && o.keep_deleted)
        return make_error(ErrorCode::invalid_argument, "deleted files are either kept or purged, not both");
    if (o.recovery_percent && *o.recovery_percent != 0 &&
        (*o.recovery_percent < kMinRecoveryPercent || *o.recovery_percent > kMaxRecoveryPercent))
        return make_error(ErrorCode::invalid_argument,
                          std::format("a recovery record takes {} to {} percent (or 0 to remove it)",
                                      kMinRecoveryPercent, kMaxRecoveryPercent));
    for (const auto& inp : o.inputs) {
        if (fs::probe(inp) == fs::PathKind::none)
            return make_error(ErrorCode::not_found, "input '" + fs::os::display(inp) + "' does not exist");
    }

    pr.reset(JobPhase::scanning);
    // Capture the password once when opening an encrypted archive so we can
    // re-seal under a new identifier/salt/key and verify without prompting again.
    std::optional<SecretBytes> held_password;
    auto wrapped_password = [&]() -> Result<SecretBytes> {
        if (held_password)
            return SecretBytes::copy(held_password->view());
        if (o.password) {
            PACKER_TRY_ASSIGN(SecretBytes pw, o.password());
            PACKER_TRY_ASSIGN(SecretBytes copy, SecretBytes::copy(pw.view()));
            held_password.emplace(std::move(copy));
            return pw;
        }
        if (o.encryption) {
            PACKER_TRY_ASSIGN(SecretBytes copy, SecretBytes::copy(o.encryption->password));
            held_password.emplace(std::move(copy));
            return SecretBytes::copy(held_password->view());
        }
        return make_error(ErrorCode::authentication_failed, "the archive is encrypted; a password is needed");
    };

    auto opened = ArchiveReader::open(o.archive, o.limits, wrapped_password);
    if (!opened)
        return std::unexpected(damaged_archive_error(opened.error()));
    std::optional<ArchiveReader> reader(std::move(*opened));

    // What the archive's writer text says is not trusted: only the name of a built-in profile counts.
    const std::string named = profile_in_writer(reader->index().writer);
    if (o.archive_profile) {
        PACKER_TRY_ASSIGN(o.profile, o.archive_profile(named.empty() ? "Balanced" : named));
        rep.profile_from_archive = !named.empty();
        if (named.empty())
            rep.notes.push_back(
                "the archive names no built-in profile (it was made by an earlier version or with changed "
                "settings), so new content is compressed with " +
                o.profile.name + "; choose a profile to have the archive remember it");
    }
    rep.profile = o.profile.name;
    const auto prof_issues = config::validate_profile(o.profile);
    if (config::has_errors(prof_issues))
        return make_error(ErrorCode::invalid_argument, "profile '" + o.profile.name + "' is invalid:\n" +
                                                           config::format_issues(prof_issues));

    std::stop_source internal;
    std::stop_callback forward(external_stop, [&] { internal.request_stop(); });
    const std::stop_token stop = internal.get_token();
    const auto& opt = o.profile.optimization;
    std::atomic<bool> hard_expired{false};
    auto check_hard_limit = [&]() -> bool {
        if (!opt.hard_time_limit || !opt.time_budget_seconds)
            return false;
        if (pr.elapsed_seconds() >= static_cast<double>(opt.time_budget_seconds)) {
            hard_expired = true;
            internal.request_stop();
            return true;
        }
        return false;
    };
    std::mutex watchdog_mutex;
    std::condition_variable watchdog_cv;
    StopThread watchdog;
    if (opt.hard_time_limit && opt.time_budget_seconds) {
        watchdog = start_stop_thread([&](std::stop_token st) {
            std::stop_callback wake(st, [&] {
                {
                    std::lock_guard lock(watchdog_mutex);
                }
                watchdog_cv.notify_all();
            });
            std::unique_lock lock(watchdog_mutex);
            while (!st.stop_requested()) {
                if (check_hard_limit())
                    return;
                watchdog_cv.wait_for(lock, std::chrono::milliseconds(20),
                                     [&] { return st.stop_requested(); });
            }
        });
    }
    auto failed = [&](const Error& e) -> Error {
        if (hard_expired && e.code == ErrorCode::cancelled)
            return Error{ErrorCode::cancelled,
                         std::format("hard time limit of {} s reached; archive was not replaced",
                                     opt.time_budget_seconds)};
        return e;
    };

    PACKER_TRY_ASSIGN(const fs::FileStamp initial_stamp, reader->file_stamp());
    rep.old_archive_bytes = initial_stamp.size;

    if (!reader->index_warning().empty())
        return std::unexpected(damaged_archive_error(Error{ErrorCode::corrupt, reader->index_warning()}));
    if (auto copy_st = reader->check_index_copy(); !copy_st)
        return std::unexpected(damaged_archive_error(copy_st.error()));
    if (const auto missing = reader->missing_methods(); !missing.empty())
        return make_error(ErrorCode::unsupported, "archive requires methods unavailable in this build (" +
                                                      method_list(missing) + ")");
    if (!o.remove && (reader->header().optional_features & optional_feature::deterministic) != 0)
        return make_error(ErrorCode::invalid_argument,
                          "archive was created with --deterministic and holds no timestamps; use 'create' "
                          "to build a new archive");

    const unsigned threads = effective_threads(o.profile, o.threads);

    // Check existing recovery record (if any) and infer recovery percentage.
    unsigned eff_recovery = 0;
    if ((reader->header().optional_features & optional_feature::recovery_record) != 0) {
        const RecoveryStep step = [&](std::uint64_t) -> Status {
            pr.pause_point(stop);
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            return {};
        };
        PACKER_TRY_ASSIGN(const fs::InputFile rf, fs::InputFile::open(o.archive));
        PACKER_TRY_ASSIGN(const std::optional<RecoveryRecord> rec,
                          find_recovery_record(rf, reader->archive_size(), step));
        if (!rec)
            return std::unexpected(damaged_archive_error(
                Error{ErrorCode::corrupt, "the recovery record is damaged beyond use"}));
        for (std::size_t g = 0; g < rec->layout.segments.size(); ++g) {
            PACKER_TRY_ASSIGN(const SegmentState seg, examine_segment(rf, *rec, g, false, threads, step));
            if (seg.lost() != 0 || seg.lost_controls != 0 || !seg.readable)
                return std::unexpected(
                    damaged_archive_error(Error{ErrorCode::corrupt, "the recovery record is damaged"}));
        }
        unsigned lo = 0, hi = 0;
        for (unsigned p = kMinRecoveryPercent; p <= kMaxRecoveryPercent; ++p) {
            if (recovery_parity(rec->layout.record_offset, p) == rec->layout.parity) {
                if (lo == 0)
                    lo = p;
                hi = p;
            }
        }
        if (lo != 0) {
            eff_recovery = (lo + hi) / 2;
        } else {
            const std::uint64_t data_sectors = rec->layout.record_offset / kSectorSize;
            const std::uint64_t pct = data_sectors ? (rec->layout.parity * 100ull) / data_sectors : 0ull;
            eff_recovery = static_cast<unsigned>(
                std::clamp<std::uint64_t>(pct, kMinRecoveryPercent, kMaxRecoveryPercent));
        }
    }
    if (o.recovery_percent.has_value())
        eff_recovery = *o.recovery_percent;
    rep.recovery_percent = eff_recovery;
    if ((reader->header().optional_features & optional_feature::deterministic) != 0)
        rep.notes.push_back(
            "the archive was made with --deterministic; the new one gets an identifier of its "
            "own, so the same inputs do not make it again");

    const Index& old_idx = reader->index();

    // Build path keys, display paths, and root indices for the old archive.
    const std::size_t old_n = old_idx.entries.size();
    std::vector<std::string> old_keys(old_n);
    std::vector<std::string> old_display(old_n);
    std::vector<std::size_t> old_root(old_n, 0);
    std::unordered_map<std::string, std::size_t> old_by_key;
    old_by_key.reserve(old_n);
    bool old_non_empty = false;
    for (std::size_t i = 0; i < old_n; ++i) {
        const Entry& e = old_idx.entries[i];
        if (e.parent != 0 || e.type != EntryType::directory)
            old_non_empty = true;
        const std::string ck = component_key(e.name_encoding, e.name);
        const std::string dn = unicode::to_display_utf8(e.name);
        if (e.parent == 0) {
            old_keys[i] = ck;
            old_display[i] = dn;
            old_root[i] = i;
        } else {
            const auto p = static_cast<std::size_t>(e.parent - 1);
            old_keys[i] = old_keys[p] + '\0' + ck;
            old_display[i] = old_display[p] + "/" + dn;
            old_root[i] = old_root[p];
        }
        old_by_key.try_emplace(old_keys[i], i);
    }
    std::vector<bool> removed;
    if (o.remove) {
        PACKER_TRY_ASSIGN(removed, choose_entries(old_idx, *o.remove));
        // A folder stays as long as something in it does (parents precede children).
        for (std::size_t i = old_n; i-- > 0;)
            if (const std::uint64_t parent = old_idx.entries[i].parent; parent != 0 && !removed[i])
                removed[static_cast<std::size_t>(parent - 1)] = false;
        const auto n = static_cast<std::size_t>(std::count(removed.begin(), removed.end(), true));
        if (n == 0)
            return make_error(ErrorCode::not_found, "nothing in the archive is to be deleted");
        if (n == old_n)
            return make_error(ErrorCode::invalid_argument,
                              "that would delete every entry; delete the archive's file instead");
    }

    // Scan current inputs.
    const auto scan_start = std::chrono::steady_clock::now();
    fs::ScanOptions scan_options = o.scan;
    scan_options.exclude_rule = exclusion_rule(o.profile);
    fs::ScanResult scan;
    if (!o.remove) {
        auto scanned = fs::scan(o.inputs, scan_options, stop, [&](std::uint64_t n, std::uint64_t bytes) {
            pr.total_items = n;
            pr.total_bytes = bytes;
        });
        if (!scanned)
            return std::unexpected(failed(scanned.error()));
        scan = std::move(*scanned);
    }
    for (const auto& iss : scan.issues) {
        if (o.unreadable == UnreadablePolicy::abort)
            return make_error(ErrorCode::io, iss.path + ": " + iss.message);
        rep.issues.push_back({iss.path, iss.message, iss.skipped});
    }
    rep.excluded = std::move(scan.excluded);
    pr.add_stage_time("scan", seconds_since(scan_start));

    const stdfs::path archive_abs = stdfs::absolute(o.archive).lexically_normal();
    const std::size_t scan_n = scan.entries.size();
    std::vector<std::string> scan_keys(scan_n);
    std::vector<std::string> scan_display(scan_n);
    std::vector<bool> scan_is_archive(scan_n, false);
    std::unordered_set<std::string> touched_root_keys;
    std::vector<std::size_t> root_child_count(scan_n, 0);
    std::vector<std::size_t> scan_root_idx(scan_n, 0);

    std::unordered_set<std::string> scan_dir_list_issue_paths;
    std::unordered_set<std::string> scan_skipped_issue_paths;
    for (const auto& iss : scan.issues) {
        if (iss.message.find("cannot list directory") != std::string::npos || iss.skipped)
            scan_dir_list_issue_paths.insert(iss.path);
        if (iss.skipped)
            scan_skipped_issue_paths.insert(iss.path);
    }
    std::unordered_set<std::string> unreadable_dir_keys;
    std::unordered_map<std::string, stdfs::path> touched_root_sources;

    for (std::size_t i = 0; i < scan_n; ++i) {
        const fs::ScanEntry& se = scan.entries[i];
        const Entry& e = se.entry;
        const std::string ck = component_key(e.name_encoding, e.name);
        const std::string dn = unicode::to_display_utf8(e.name);
        if (e.parent == 0) {
            scan_keys[i] = ck;
            scan_display[i] = dn;
            scan_root_idx[i] = i;
            touched_root_keys.insert(ck);
            touched_root_sources.emplace(ck, se.source);
        } else {
            const auto p = static_cast<std::size_t>(e.parent - 1);
            scan_keys[i] = scan_keys[p] + '\0' + ck;
            scan_display[i] = scan_display[p] + "/" + dn;
            scan_root_idx[i] = scan_root_idx[p];
            ++root_child_count[scan_root_idx[i]];
        }
        if (e.type == EntryType::file && same_path(se.source, archive_abs))
            scan_is_archive[i] = true;
        if (e.type == EntryType::directory && scan_dir_list_issue_paths.contains(fs::os::display(se.source)))
            unreadable_dir_keys.insert(scan_keys[i]);
    }

    // Refuse an empty input folder when the old archive is not empty.
    if (old_non_empty) {
        for (std::size_t i = 0; i < scan_n; ++i) {
            const fs::ScanEntry& se = scan.entries[i];
            if (se.entry.parent != 0 || se.entry.type != EntryType::directory)
                continue;
            if (root_child_count[i] != 0)
                continue;
            const std::string& root_disp = scan_display[i];
            const std::string root_src = fs::os::display(se.source);
            bool has_excl = false;
            for (const auto& ex : rep.excluded) {
                if (ex.path == root_disp || ex.path.starts_with(root_disp + "/")) {
                    has_excl = true;
                    break;
                }
            }
            bool has_scan_issue = unreadable_dir_keys.contains(scan_keys[i]);
            if (!has_scan_issue) {
                for (const auto& iss : scan.issues) {
                    if (iss.path == root_src || iss.path.starts_with(root_src + "/") ||
                        iss.path.starts_with(root_src + "\\")) {
                        has_scan_issue = true;
                        break;
                    }
                }
            }
            if (has_excl || has_scan_issue)
                continue;
            return make_error(ErrorCode::invalid_argument,
                              "input folder '" + fs::os::display(se.source) +
                                  "' is empty while the archive is not; refusing to update (use 'create' to "
                                  "make an empty archive)");
        }
    }

    // Identify touched vs untouched old entries.
    std::vector<bool> old_untouched(old_n, false);
    for (std::size_t i = 0; i < old_n; ++i) {
        const std::size_t r = old_root[i];
        if (o.remove) {
            old_untouched[i] = !removed[i];
        } else if (!touched_root_keys.contains(old_keys[r])) {
            old_untouched[i] = true;
            if (i == r)
                rep.untouched_roots.push_back(old_display[i]);
        }
    }
    if (!rep.untouched_roots.empty()) {
        std::string names;
        for (const auto& rn : rep.untouched_roots)
            names += (names.empty() ? "" : ", ") + rn;
        rep.notes.push_back("untouched top-level archive entries kept as they were: " + names);
    }

    // Check which old entries lie under an unreadable directory or were skipped by a file-level scan error.
    std::vector<bool> old_preserved_by_scan_issue(old_n, false);
    std::unordered_set<std::string> archived_skipped_paths;
    if (!unreadable_dir_keys.empty() || !scan_skipped_issue_paths.empty()) {
        std::vector<stdfs::path> old_source_paths(old_n);
        for (std::size_t i = 0; i < old_n; ++i) {
            if (old_untouched[i])
                continue;
            const Entry& oe = old_idx.entries[i];
            if (oe.parent == 0) {
                if (const auto it = touched_root_sources.find(old_keys[i]); it != touched_root_sources.end())
                    old_source_paths[i] = it->second;
            } else {
                const auto p = static_cast<std::size_t>(oe.parent - 1);
                if (!old_source_paths[p].empty()) {
#if defined(_WIN32)
                    old_source_paths[i] = old_source_paths[p] / stdfs::path(unicode::wtf8_to_wide(oe.name));
#else
                    old_source_paths[i] = old_source_paths[p] / stdfs::path(oe.name);
#endif
                }
                if (old_preserved_by_scan_issue[p] || unreadable_dir_keys.contains(old_keys[p]))
                    old_preserved_by_scan_issue[i] = true;
            }
            if (!old_preserved_by_scan_issue[i] && !old_source_paths[i].empty() &&
                scan_skipped_issue_paths.contains(fs::os::display(old_source_paths[i]))) {
                old_preserved_by_scan_issue[i] = true;
                archived_skipped_paths.insert(fs::os::display(old_source_paths[i]));
            }
        }
    }

    // Map scanned keys for fast lookup.
    std::unordered_map<std::string, std::size_t> scan_by_key;
    scan_by_key.reserve(scan_n);
    for (std::size_t i = 0; i < scan_n; ++i) {
        if (!scan_is_archive[i])
            scan_by_key.try_emplace(scan_keys[i], i);
    }

    // Collect gone file-like entries under touched roots for move detection.
    std::unordered_map<std::uint64_t, std::vector<std::size_t>> gone_by_size;
    for (std::size_t i = 0; i < old_n; ++i) {
        if (old_untouched[i] || old_preserved_by_scan_issue[i])
            continue;
        const OldFileContent oc = resolve_old_content(old_idx, i);
        if (!oc.file_like)
            continue;
        const auto sit = scan_by_key.find(old_keys[i]);
        if (sit != scan_by_key.end() && scan.entries[sit->second].entry.type == EntryType::file)
            continue; // path still holds a regular file
        gone_by_size[oc.orig_size].push_back(i);
    }

    // Match scanned files against old archive: unchanged, changed, moved, or added.
    enum class ScanMatch : std::uint8_t { none, unchanged, changed, moved, added, unreadable_keep_old };
    std::vector<ScanMatch> scan_match(scan_n, ScanMatch::none);
    std::vector<std::size_t> scan_matched_old(scan_n, std::numeric_limits<std::size_t>::max());
    std::vector<bool> old_moved_consumed(old_n, false);
    std::vector<bool> scan_alts_reused(scan_n, false);
    struct UnreadableFile {
        std::size_t scan_idx;
        std::string reason;
    };
    std::vector<UnreadableFile> unreadable_files; // that may be renamed ones
    const auto has_unclaimed_gone = [&](std::uint64_t size) {
        const auto it = gone_by_size.find(size);
        return it != gone_by_size.end() &&
               std::ranges::any_of(it->second, [&](std::size_t gi) { return !old_moved_consumed[gi]; });
    };

    using InodeKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
    std::map<InodeKey, std::size_t> scan_inodes;
    std::vector<std::optional<std::size_t>> scan_hardlink_canon(scan_n);

    for (std::size_t i = 0; i < scan_n; ++i) {
        pr.pause_point(stop);
        (void)check_hard_limit();
        if (stop.stop_requested())
            return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
        if (scan_is_archive[i])
            continue;
        const fs::ScanEntry& se = scan.entries[i];
        if (se.entry.type != EntryType::file) {
            // Match existing directories (for alternate-stream reuse and unreadable-ADS fallback).
            if (se.entry.type == EntryType::directory) {
                if (const auto oit = old_by_key.find(scan_keys[i]);
                    oit != old_by_key.end() && old_idx.entries[oit->second].type == EntryType::directory) {
                    scan_matched_old[i] = oit->second;
                    if (se.alt_streams_failed) {
                        scan_alts_reused[i] = true;
                    } else if (!se.alt_streams.empty()) {
                        auto ar =
                            alt_streams_reusable(old_idx.entries[oit->second], se, o.check_content, pr, stop);
                        if (ar && *ar)
                            scan_alts_reused[i] = true;
                    }
                }
            }
            continue;
        }
        bool is_non_canon_hardlink = false;
        if (se.stamp && se.stamp->link_count > 1) {
            const InodeKey key{se.stamp->volume, se.stamp->file_id_lo, se.stamp->file_id_hi};
            if (auto [it, inserted] = scan_inodes.emplace(key, i); !inserted) {
                scan_hardlink_canon[i] = it->second;
                is_non_canon_hardlink = true;
            }
        }
        const auto oit = old_by_key.find(scan_keys[i]);
        if (oit != old_by_key.end()) {
            const OldFileContent oc = resolve_old_content(old_idx, oit->second);
            if (oc.file_like) {
                const Entry& oe = old_idx.entries[oit->second];
                const Entry& oe_content = old_idx.entries[oc.target_entry];
                bool same = false;
                bool hash_failed = false;
                if (se.entry.size == oc.orig_size) {
                    const bool mtime_matches = oe.meta.mtime_ns.has_value() &&
                                               se.entry.meta.mtime_ns.has_value() &&
                                               *oe.meta.mtime_ns == *se.entry.meta.mtime_ns;
                    if (!o.check_content && mtime_matches) {
                        same = true;
                    } else if (o.check_content || !oe.meta.mtime_ns.has_value() ||
                               !se.entry.meta.mtime_ns.has_value()) {
                        auto dh = hash_disk_file(se.source, se.stamp, se.entry.size, pr, stop);
                        if (!dh) {
                            const Error& err = dh.error();
                            if (is_fatal(err) || o.unreadable == UnreadablePolicy::abort)
                                return std::unexpected(failed(err));
                            rep.issues.push_back({fs::os::display(se.source),
                                                  "kept previous version from archive (" + err.message + ")",
                                                  false});
                            ++pr.warnings;
                            hash_failed = true;
                            unreadable_files.push_back({i, err.message});
                        } else {
                            same = (*dh == oc.orig_digest);
                        }
                    }
                }
                if (hash_failed) {
                    scan_match[i] = ScanMatch::unreadable_keep_old;
                    scan_matched_old[i] = oit->second;
                    scan_alts_reused[i] = true;
                } else if (same) {
                    scan_match[i] = ScanMatch::unchanged;
                    scan_matched_old[i] = oit->second;
                    if (!is_non_canon_hardlink) {
                        if (se.alt_streams_failed) {
                            scan_alts_reused[i] = true;
                        } else {
                            auto ar = alt_streams_reusable(oe_content, se, o.check_content, pr, stop);
                            if (ar && *ar)
                                scan_alts_reused[i] = true;
                            else if (!ar) {
                                const Error& err = ar.error();
                                if (err.code == ErrorCode::cancelled || err.code == ErrorCode::out_of_memory)
                                    return std::unexpected(failed(err));
                            }
                        }
                    }
                } else {
                    scan_match[i] = ScanMatch::changed;
                    scan_matched_old[i] = oit->second;
                }
                continue;
            }
        }
        // New file path: check move detection ONLY when a gone file has the same size.
        bool matched_move = false;
        if (has_unclaimed_gone(se.entry.size)) {
            auto dh = hash_disk_file(se.source, se.stamp, se.entry.size, pr, stop);
            if (!dh) {
                const Error& err = dh.error();
                if (is_fatal(err) || o.unreadable == UnreadablePolicy::abort)
                    return std::unexpected(failed(err));
                unreadable_files.push_back({i, err.message});
            } else {
                for (const std::size_t gi : gone_by_size.at(se.entry.size)) {
                    if (old_moved_consumed[gi])
                        continue;
                    const OldFileContent oc = resolve_old_content(old_idx, gi);
                    if (*dh == oc.orig_digest) {
                        old_moved_consumed[gi] = true;
                        scan_match[i] = ScanMatch::moved;
                        scan_matched_old[i] = gi;
                        if (!is_non_canon_hardlink) {
                            if (se.alt_streams_failed) {
                                scan_alts_reused[i] = true;
                            } else {
                                auto ar = alt_streams_reusable(old_idx.entries[oc.target_entry], se,
                                                               o.check_content, pr, stop);
                                if (ar && *ar)
                                    scan_alts_reused[i] = true;
                            }
                        }
                        matched_move = true;
                        break;
                    }
                }
            }
        }
        if (!matched_move)
            scan_match[i] = ScanMatch::added;
    }

    // A file that was renamed over another one, and cannot be read, is found nowhere either.
    for (std::size_t i = 0; i < scan_n; ++i) {
        const fs::ScanEntry& se = scan.entries[i];
        if (scan_match[i] != ScanMatch::changed || !has_unclaimed_gone(se.entry.size))
            continue;
        if (auto dh = hash_disk_file(se.source, se.stamp, se.entry.size, pr, stop); !dh) {
            if (is_fatal(dh.error()) || o.unreadable == UnreadablePolicy::abort)
                return std::unexpected(failed(dh.error()));
            unreadable_files.push_back({i, dh.error().message});
        }
    }

    // Entries that are gone and may be such a file keep their place: those of its size, or all when the scan
    // did not see everything.
    std::vector<bool> old_kept_unidentified(old_n, false);
    const auto keep_unclaimed = [&](std::span<const std::size_t> gone) {
        constexpr std::size_t kNamed = 5;
        std::string names;
        std::size_t kept = 0;
        for (const std::size_t gi : gone) {
            if (old_moved_consumed[gi])
                continue;
            old_kept_unidentified[gi] = true;
            for (auto p = old_idx.entries[gi].parent; p != 0; p = old_idx.entries[p - 1].parent)
                old_kept_unidentified[static_cast<std::size_t>(p - 1)] = true;
            if (++kept <= kNamed)
                names += (names.empty() ? "'" : ", '") + old_display[gi] + "'";
        }
        if (kept > kNamed)
            names += std::format(" and {} more", kept - kNamed);
        return names;
    };
    for (const auto& u : unreadable_files) {
        const fs::ScanEntry& se = scan.entries[u.scan_idx];
        const auto git = gone_by_size.find(se.entry.size);
        if (git == gone_by_size.end())
            continue;
        if (const std::string names = keep_unclaimed(git->second); !names.empty()) {
            rep.issues.push_back({fs::os::display(se.source),
                                  "may be a renamed file but cannot be read (" + u.reason +
                                      "); kept what is gone from the folder and has its size: " + names,
                                  false});
            ++pr.warnings;
        }
    }
    std::vector<bool> old_has_children(old_n, false);
    for (const Entry& oe : old_idx.entries)
        if (oe.parent != 0)
            old_has_children[static_cast<std::size_t>(oe.parent - 1)] = true;
    for (const auto& iss : scan.issues) {
        if (!iss.unseen || archived_skipped_paths.contains(iss.path))
            continue;
        if (!iss.skipped) {
            // A folder that had nothing in it at the last update either says nothing new.
            const auto dir = std::ranges::find_if(scan.entries, [&](const fs::ScanEntry& se) {
                return se.entry.type == EntryType::directory && fs::os::display(se.source) == iss.path;
            });
            if (dir != scan.entries.end()) {
                const auto key = scan_keys[static_cast<std::size_t>(dir - scan.entries.begin())];
                const auto oit = old_by_key.find(key);
                if (oit != old_by_key.end() && old_idx.entries[oit->second].type == EntryType::directory &&
                    !old_has_children[oit->second])
                    continue;
            }
        }
        std::vector<std::size_t> gone;
        for (const auto& [size, entries] : gone_by_size)
            gone.insert(gone.end(), entries.begin(), entries.end());
        std::ranges::sort(gone);
        if (const std::string names = keep_unclaimed(gone); !names.empty()) {
            rep.issues.push_back(
                {iss.path, "a renamed file may be here; kept what is gone from the folder: " + names, false});
            ++pr.warnings;
        }
        break;
    }

    // Assemble the pre-order output entry plan.
    std::vector<PlannedEntry> plan;
    plan.reserve(scan_n + old_n);

    // Phase A: untouched top-level subtrees from the old archive.
    std::vector<std::size_t> old_untouched_to_plan(old_n, std::numeric_limits<std::size_t>::max());
    std::unordered_map<std::size_t, std::size_t>
        file_for_target; // links whose file goes: the first becomes it
    for (std::size_t i = 0; i < old_n; ++i) {
        if (!old_untouched[i])
            continue;
        const Entry& oe = old_idx.entries[i];
        PlannedEntry pe;
        pe.parent_plan_idx = oe.parent == 0 ? std::numeric_limits<std::size_t>::max()
                                            : old_untouched_to_plan[static_cast<std::size_t>(oe.parent - 1)];
        pe.entry = oe;
        pe.old_entry_idx = i;
        pe.display_path = old_display[i];
        const Entry* alt_src = &oe;
        if (oe.type == EntryType::file) {
            pe.source = ContentSource::keep_old_stream;
            pe.old_stream = oe.stream;
            pe.old_size = oe.size;
            pe.old_digest = oe.digest;
            pe.old_origin = oe.meta.content_origin;
            ++rep.untouched_files;
        } else if (oe.type == EntryType::hardlink) {
            const auto t = static_cast<std::size_t>(oe.hardlink_target);
            if (old_untouched_to_plan[t] != std::numeric_limits<std::size_t>::max()) {
                pe.source = ContentSource::hardlink_to_plan;
                pe.hardlink_plan_idx = old_untouched_to_plan[t];
            } else if (const auto [file, first] = file_for_target.try_emplace(t, plan.size()); !first) {
                pe.source = ContentSource::hardlink_to_plan;
                pe.hardlink_plan_idx = file->second;
            } else {
                const OldFileContent oc = resolve_old_content(old_idx, i);
                pe.entry.type = EntryType::file;
                pe.entry.hardlink_target = 0;
                pe.source = ContentSource::keep_old_stream;
                pe.old_stream = oc.stream;
                pe.old_size = oc.stored_size;
                pe.old_digest = oc.stored_digest;
                pe.old_origin = oc.content_origin;
                if (oc.file_like)
                    alt_src = &old_idx.entries[oc.target_entry];
                ++rep.untouched_files;
            }
        }
        pe.entry.meta.alt_streams.clear();
        for (const auto& a : alt_src->meta.alt_streams)
            pe.alts.push_back({a.name, true, true, a.stream, a.size, a.digest});
        old_untouched_to_plan[i] = plan.size();
        plan.push_back(std::move(pe));
    }

    // Phase B: scanned entries from current inputs.
    std::vector<std::size_t> scan_to_plan(scan_n, std::numeric_limits<std::size_t>::max());
    std::unordered_map<std::string, std::size_t> plan_dir_by_key;
    std::unordered_set<std::string> scan_occupied_keys;
    std::unordered_map<std::size_t, std::size_t> unchanged_old_to_plan;
    std::unordered_set<std::string> preserved_alt_issue_paths;

    for (std::size_t i = 0; i < scan_n; ++i) {
        if (scan_is_archive[i])
            continue;
        const fs::ScanEntry& se = scan.entries[i];
        std::size_t parent_pi = std::numeric_limits<std::size_t>::max();
        if (se.entry.parent != 0) {
            parent_pi = scan_to_plan[static_cast<std::size_t>(se.entry.parent - 1)];
            if (parent_pi == std::numeric_limits<std::size_t>::max())
                continue;
        }
        scan_occupied_keys.insert(scan_keys[i]);

        // Report when --keep-deleted encounters a different item type at the same path.
        if (o.keep_deleted) {
            if (const auto oit = old_by_key.find(scan_keys[i]);
                oit != old_by_key.end() && !old_untouched[oit->second]) {
                const EntryType ot = old_idx.entries[oit->second].type;
                const bool old_fileish = (ot == EntryType::file || ot == EntryType::hardlink);
                const bool new_fileish = (se.entry.type == EntryType::file);
                if (ot != se.entry.type && !(old_fileish && new_fileish)) {
                    rep.notes.push_back(std::format(
                        "--keep-deleted: '{}' changed type and replaced the previous archive entry",
                        scan_display[i]));
                }
            }
        }

        PlannedEntry pe;
        pe.parent_plan_idx = parent_pi;
        pe.entry = se.entry;
        pe.entry.meta.alt_streams.clear();
        pe.scan_idx = i;
        pe.display_path = scan_display[i];

        if (se.entry.type == EntryType::file) {
            const ScanMatch m = scan_match[i];
            if (const auto canon_opt = scan_hardlink_canon[i];
                canon_opt.has_value() && m != ScanMatch::unreadable_keep_old) {
                pe.source = ContentSource::hardlink_to_plan;
                pe.hardlink_plan_idx = scan_to_plan[*canon_opt];
                pe.entry.type = EntryType::hardlink;
                pe.entry.size = 0;
                if (scan_matched_old[i] < old_n)
                    pe.old_entry_idx = scan_matched_old[i];
                if (m == ScanMatch::unchanged) {
                    ++rep.unchanged;
                } else if (m == ScanMatch::moved) {
                    ++rep.moved;
                    rep.changes.push_back({scan_display[i], old_display[scan_matched_old[i]],
                                           UpdateAction::moved, se.entry.size});
                } else if (m == ScanMatch::changed) {
                    ++rep.changed;
                    rep.changes.push_back({scan_display[i], {}, UpdateAction::changed, se.entry.size});
                } else {
                    ++rep.added;
                    rep.changes.push_back({scan_display[i], {}, UpdateAction::added, se.entry.size});
                }
            } else {
                if (m == ScanMatch::unreadable_keep_old) {
                    const std::size_t oi = scan_matched_old[i];
                    const Entry& oe = old_idx.entries[oi];
                    const OldFileContent oc = resolve_old_content(old_idx, oi);
                    const Entry& oe_content = old_idx.entries[oc.target_entry];
                    pe.entry = oe;
                    pe.entry.type = EntryType::file;
                    pe.entry.hardlink_target = 0;
                    pe.entry.meta.alt_streams.clear();
                    pe.old_entry_idx = oi;
                    pe.source = ContentSource::keep_old_stream;
                    pe.old_stream = oc.stream;
                    pe.old_size = oc.stored_size;
                    pe.old_digest = oc.stored_digest;
                    pe.old_origin = oc.content_origin;
                    for (const auto& a : oe_content.meta.alt_streams)
                        pe.alts.push_back({a.name, true, true, a.stream, a.size, a.digest});
                    if (se.alt_streams_failed && !oe_content.meta.alt_streams.empty())
                        preserved_alt_issue_paths.insert(fs::os::display(se.source));
                    ++rep.unchanged;
                } else if (m == ScanMatch::unchanged || m == ScanMatch::moved) {
                    const std::size_t oi = scan_matched_old[i];
                    const OldFileContent oc = resolve_old_content(old_idx, oi);
                    const Entry& oe_content = old_idx.entries[oc.target_entry];
                    pe.old_entry_idx = oi;
                    pe.source = ContentSource::keep_old_stream;
                    pe.old_stream = oc.stream;
                    pe.old_size = oc.stored_size;
                    pe.old_digest = oc.stored_digest;
                    pe.old_origin = oc.content_origin;
                    pe.entry.meta.content_origin = oc.content_origin;
                    if (scan_alts_reused[i] || se.alt_streams_failed) {
                        for (const auto& a : oe_content.meta.alt_streams)
                            pe.alts.push_back(
                                {a.name, true, se.alt_streams_failed, a.stream, a.size, a.digest});
                        if (se.alt_streams_failed && !oe_content.meta.alt_streams.empty())
                            preserved_alt_issue_paths.insert(fs::os::display(se.source));
                    } else {
                        for (const auto& a : se.alt_streams)
                            pe.alts.push_back({a.name, false, false, 0, a.size, {}});
                    }
                    if (m == ScanMatch::unchanged) {
                        ++rep.unchanged;
                        unchanged_old_to_plan.emplace(oi, plan.size());
                    } else {
                        ++rep.moved;
                        rep.changes.push_back(
                            {scan_display[i], old_display[oi], UpdateAction::moved, se.entry.size});
                    }
                } else if (m == ScanMatch::changed) {
                    const std::size_t oi = scan_matched_old[i];
                    const OldFileContent oc = resolve_old_content(old_idx, oi);
                    const Entry& oe_content = old_idx.entries[oc.target_entry];
                    pe.old_entry_idx = oi;
                    pe.old_stream = oc.stream;
                    pe.old_size = oc.stored_size;
                    pe.old_digest = oc.stored_digest;
                    pe.old_origin = oc.content_origin;
                    pe.source = ContentSource::encode_disk_file;
                    if (se.alt_streams_failed) {
                        for (const auto& a : oe_content.meta.alt_streams)
                            pe.alts.push_back({a.name, true, true, a.stream, a.size, a.digest});
                        if (!oe_content.meta.alt_streams.empty())
                            preserved_alt_issue_paths.insert(fs::os::display(se.source));
                    } else {
                        for (const auto& a : se.alt_streams)
                            pe.alts.push_back({a.name, false, false, 0, a.size, {}});
                    }
                    ++rep.changed;
                    rep.changes.push_back({scan_display[i], {}, UpdateAction::changed, se.entry.size});
                } else {
                    pe.source = ContentSource::encode_disk_file;
                    for (const auto& a : se.alt_streams)
                        pe.alts.push_back({a.name, false, false, 0, a.size, {}});
                    ++rep.added;
                    rep.changes.push_back({scan_display[i], {}, UpdateAction::added, se.entry.size});
                }
            }
        } else {
            if (se.entry.type == EntryType::directory)
                plan_dir_by_key.emplace(scan_keys[i], plan.size());
            if (scan_matched_old[i] < old_n)
                pe.old_entry_idx = scan_matched_old[i];
            if ((scan_alts_reused[i] || se.alt_streams_failed) && scan_matched_old[i] < old_n) {
                const auto& old_alts = old_idx.entries[scan_matched_old[i]].meta.alt_streams;
                for (const auto& a : old_alts)
                    pe.alts.push_back({a.name, true, se.alt_streams_failed, a.stream, a.size, a.digest});
                if (se.alt_streams_failed && !old_alts.empty())
                    preserved_alt_issue_paths.insert(fs::os::display(se.source));
            } else {
                for (const auto& a : se.alt_streams)
                    pe.alts.push_back({a.name, false, false, 0, a.size, {}});
            }
        }
        scan_to_plan[i] = plan.size();
        plan.push_back(std::move(pe));
    }

    if (!preserved_alt_issue_paths.empty()) {
        constexpr std::string_view kOmitSuffix = "; archived without its alternate streams";
        for (auto& iss : rep.issues) {
            if (preserved_alt_issue_paths.contains(iss.path) && iss.message.ends_with(kOmitSuffix)) {
                iss.message.replace(iss.message.size() - kOmitSuffix.size(), kOmitSuffix.size(),
                                    "; kept previous archived alternate streams");
            }
        }
    }

    // Phase C: gone entries from touched roots (deleted, --keep-deleted, under unreadable dir, or perhaps
    // renamed).
    const auto place_is_taken = [&](std::size_t i) {
        return Error{
            ErrorCode::io,
            std::format("'{}' is gone from the folder and may be a file that cannot be read now, but "
                        "something else has taken its place; the archive was not changed. Make the "
                        "file readable or exclude it, and run the update again",
                        old_display[i])};
    };
    std::vector<std::size_t> old_kept_to_plan(old_n, std::numeric_limits<std::size_t>::max());
    for (std::size_t i = 0; i < old_n; ++i) {
        if (old_untouched[i])
            continue;
        if (scan_occupied_keys.contains(old_keys[i])) {
            // Same path exists in new scan (possibly replaced with a different type).
            const auto sit = scan_by_key.find(old_keys[i]);
            if (sit != scan_by_key.end()) {
                const EntryType nt = scan.entries[sit->second].entry.type;
                const EntryType ot = old_idx.entries[i].type;
                const bool old_fileish = (ot == EntryType::file || ot == EntryType::hardlink);
                const bool new_fileish = (nt == EntryType::file);
                if (old_fileish && !new_fileish && old_kept_unidentified[i])
                    return std::unexpected(failed(place_is_taken(i)));
                if (old_fileish && !new_fileish && !(old_moved_consumed[i] && !o.keep_deleted)) {
                    const OldFileContent oc = resolve_old_content(old_idx, i);
                    ++rep.deleted;
                    rep.changes.push_back({old_display[i], {}, UpdateAction::deleted, oc.orig_size});
                }
            }
            continue;
        }
        const Entry& oe = old_idx.entries[i];
        const bool keep_reason = o.keep_deleted || old_preserved_by_scan_issue[i] || old_kept_unidentified[i];
        if (!keep_reason) {
            const bool file = oe.type == EntryType::file || oe.type == EntryType::hardlink;
            if ((file || o.remove) && !old_moved_consumed[i]) {
                const OldFileContent oc = resolve_old_content(old_idx, i);
                ++rep.deleted;
                rep.changes.push_back({old_display[i], {}, UpdateAction::deleted, oc.orig_size});
            }
            continue;
        }
        // Locate parent directory in plan (either in scan or already kept-deleted).
        std::size_t parent_pi = std::numeric_limits<std::size_t>::max();
        if (oe.parent != 0) {
            const auto p = static_cast<std::size_t>(oe.parent - 1);
            if (old_kept_to_plan[p] != std::numeric_limits<std::size_t>::max()) {
                parent_pi = old_kept_to_plan[p];
            } else if (const auto dit = plan_dir_by_key.find(old_keys[p]); dit != plan_dir_by_key.end()) {
                parent_pi = dit->second;
            } else {
                if (old_kept_unidentified[i])
                    return std::unexpected(failed(place_is_taken(i)));
                // Ancestor directory was replaced by a non-directory: new item wins.
                if (oe.type == EntryType::file || oe.type == EntryType::hardlink) {
                    const OldFileContent oc = resolve_old_content(old_idx, i);
                    ++rep.deleted;
                    rep.changes.push_back({old_display[i], {}, UpdateAction::deleted, oc.orig_size});
                    if (o.keep_deleted)
                        rep.notes.push_back(std::format(
                            "--keep-deleted: '{}' removed because an ancestor folder was replaced",
                            old_display[i]));
                }
                continue;
            }
        }
        PlannedEntry pe;
        pe.parent_plan_idx = parent_pi;
        pe.entry = oe;
        pe.entry.meta.alt_streams.clear();
        pe.old_entry_idx = i;
        pe.display_path = old_display[i];
        const Entry* alt_src = &oe;
        if (oe.type == EntryType::file) {
            pe.source = ContentSource::keep_old_stream;
            pe.old_stream = oe.stream;
            pe.old_size = oe.size;
            pe.old_digest = oe.digest;
            pe.old_origin = oe.meta.content_origin;
            if (!old_preserved_by_scan_issue[i]) {
                ++rep.kept_deleted;
                const OldFileContent oc = resolve_old_content(old_idx, i);
                rep.changes.push_back({old_display[i], {}, UpdateAction::kept_deleted, oc.orig_size});
            } else {
                ++rep.unchanged;
            }
        } else if (oe.type == EntryType::hardlink) {
            const auto t = static_cast<std::size_t>(oe.hardlink_target);
            std::size_t target_pi = std::numeric_limits<std::size_t>::max();
            if (old_kept_to_plan[t] != std::numeric_limits<std::size_t>::max())
                target_pi = old_kept_to_plan[t];
            else if (const auto uit = unchanged_old_to_plan.find(t); uit != unchanged_old_to_plan.end())
                target_pi = uit->second;
            if (target_pi != std::numeric_limits<std::size_t>::max() && target_pi < plan.size() &&
                plan[target_pi].entry.type == EntryType::file) {
                pe.source = ContentSource::hardlink_to_plan;
                pe.hardlink_plan_idx = target_pi;
            } else {
                const OldFileContent oc = resolve_old_content(old_idx, i);
                pe.entry.type = EntryType::file;
                pe.entry.hardlink_target = 0;
                pe.source = ContentSource::keep_old_stream;
                pe.old_stream = oc.stream;
                pe.old_size = oc.stored_size;
                pe.old_digest = oc.stored_digest;
                pe.old_origin = oc.content_origin;
                if (oc.file_like)
                    alt_src = &old_idx.entries[oc.target_entry];
            }
            if (!old_preserved_by_scan_issue[i]) {
                ++rep.kept_deleted;
                const OldFileContent oc = resolve_old_content(old_idx, i);
                rep.changes.push_back({old_display[i], {}, UpdateAction::kept_deleted, oc.orig_size});
            } else {
                ++rep.unchanged;
            }
        }
        for (const auto& a : alt_src->meta.alt_streams)
            pe.alts.push_back({a.name, true, true, a.stream, a.size, a.digest});
        old_kept_to_plan[i] = plan.size();
        if (oe.type == EntryType::directory)
            plan_dir_by_key.emplace(old_keys[i], plan.size());
        plan.push_back(std::move(pe));
    }

    // Phase D: block liveness, dependencies, >25% per-block dead threshold (none with purge_deleted),
    // whole-archive dead-byte limit, small-block joining, and rebuild when more than half is new.
    const std::size_t old_blocks = old_idx.blocks.size();
    const std::size_t old_streams = old_idx.streams.size();
    std::vector<bool> drop_block(old_blocks, false);

    OptimizerConfig cfg = make_optimizer_config(o.profile, false, pr.started_at());
    cfg.progress = &pr;
    cfg.second_thread = threads > 1;
    const BuilderBudgets bb = detail::compute_builder_budgets(o.profile, cfg);

    // What changed files hold of their last versions. Nothing refers to old bytes when they are to go.
    const bool refer = bb.dedup.chunked() && bb.dedup.scope != DedupScope::file && !o.purge_deleted;
    std::vector<std::optional<OldVersion>> last_versions(plan.size());
    std::size_t max_pieces = static_cast<std::size_t>(bb.dedup_budget / 128);
    std::uint64_t max_content = kMaxOldContent;
    const auto file_size = [&](const PlannedEntry& pe) {
        return pe.scan_idx ? scan.entries[*pe.scan_idx].entry.size : pe.old_size;
    };
    // The entry is packed again. What cannot be read is no version to refer to; a stop is noticed later.
    const auto read_last_version = [&](std::size_t p) {
        const PlannedEntry& pe = plan[p];
        const std::uint64_t size = file_size(pe);
        if (pe.old_size < kMinReferred && pe.old_size > max_content)
            return;
        std::optional<DigestSet> now;
        const bool plain =
            old_idx.streams[static_cast<std::size_t>(pe.old_stream)].kind == StreamKind::stored;
        if (plain && std::min(size, pe.old_size) >= kMinReferred) {
            auto pieces =
                pieces_of_file(scan.entries[*pe.scan_idx].source, bb.dedup, max_pieces, [&]() -> Status {
                    pr.pause_point(stop);
                    if (stop.stop_requested())
                        return make_error(ErrorCode::cancelled, "cancelled");
                    return {};
                });
            if (!pieces)
                return;
            now = std::move(*pieces);
        }
        // Parts may be as much larger than the file as they may get when it is taken apart.
        std::uint64_t most = size + size / 2 + (1u << 20);
        if (!plain)
            most = std::max(most, decomposition_budget(o.profile, size));
        auto v = read_old_version(*reader, pe.old_stream, bb.dedup, now ? &*now : nullptr, most, max_pieces,
                                  max_content, stop);
        if (!v)
            return;
        for (const auto& piece : v->pieces)
            max_content -= piece.content.size();
        // What a file that is taken apart still holds of its parts is known only when it is, and a change can
        // leave one that is not taken apart any more. So they are no reason to keep a block.
        if (!v->referred || !plain)
            for (auto& piece : v->pieces)
                piece.kept = false;
        max_pieces -= v->pieces.size();
        last_versions[p] = std::move(*v);
    };
    if (refer) {
        std::vector<std::pair<std::uint64_t, std::size_t>> changed; // in the order of the blocks
        for (std::size_t p = 0; p < plan.size(); ++p) {
            const PlannedEntry& pe = plan[p];
            if (pe.source != ContentSource::encode_disk_file || !pe.scan_idx || !pe.old_entry_idx ||
                pe.old_size == 0 || file_size(pe) == 0)
                continue;
            const StreamDesc& s = old_idx.streams[static_cast<std::size_t>(pe.old_stream)];
            changed.emplace_back(s.chunks.empty() ? 0 : s.chunks.front().first, p);
        }
        std::sort(changed.begin(), changed.end());
        std::vector<std::uint64_t> streams;
        streams.reserve(changed.size());
        for (const auto& [chunk, p] : changed)
            streams.push_back(plan[p].old_stream);
        std::uint64_t ahead = VerifyOptions{}.decode_ahead_bytes;
        if (bb.capped_budget)
            ahead = std::min(ahead, bb.inflight_budget);
        else if (o.profile.resources.max_memory_mib)
            ahead = std::min(ahead, std::uint64_t{o.profile.resources.max_memory_mib} << 20);
        reader->decode_ahead(reader->read_order(streams), threads, ahead, stop);
        for (const auto& [chunk, p] : changed) {
            pr.pause_point(stop);
            if (stop.stop_requested())
                return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
            pr.set_item(plan[p].display_path);
            read_last_version(p);
        }
        reader->decode_ahead({}, 0, 0);
    }
    std::vector<bool> block_used(old_blocks, false);
    std::vector<bool> stream_used(old_streams, false);
    std::vector<std::uint64_t> block_live_bytes(old_blocks, 0);
    // Of the live bytes, those that no entry holds: other blocks read them. When there are too many, they
    // count as dead where entries have bytes too.
    std::uint64_t only_read_bytes = 0;
    bool only_entries_count = false;

    // A block stored as it is, like that of a video, is made anew by copying. So few dead bytes stay in it.
    const auto stored_as_is = [&](std::size_t b) {
        const auto& stages = old_idx.blocks[b].stages;
        return stages.size() == 1 && stages[0].method.id == method_id::store;
    };

    auto recompute_liveness = [&]() {
        std::fill(block_used.begin(), block_used.end(), false);
        std::fill(stream_used.begin(), stream_used.end(), false);
        std::vector<std::vector<std::pair<std::uint64_t, std::uint64_t>>> used_ranges(old_blocks);
        const auto use = [&](const ChunkDesc& ch, std::uint64_t offset, std::uint64_t length) {
            used_ranges[static_cast<std::size_t>(ch.block)].emplace_back(ch.offset + offset,
                                                                         ch.offset + offset + length);
        };

        for (const auto& pe : plan) {
            if (pe.source == ContentSource::keep_old_stream)
                mark_stream_recursive(old_idx, pe.old_stream, stream_used, block_used, used_ranges);
            else if (pe.was_kept)
                for (const auto s : stored_streams(old_idx, pe.old_stream))
                    for (const auto& r : old_idx.streams[static_cast<std::size_t>(s)].chunks)
                        for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                            const ChunkDesc& ch = old_idx.chunks[static_cast<std::size_t>(c)];
                            if (ch.length == 0 || drop_block[static_cast<std::size_t>(ch.block)])
                                continue;
                            block_used[static_cast<std::size_t>(ch.block)] = true;
                            use(ch, 0, ch.length);
                        }
            for (const auto& a : pe.alts)
                if (a.keep_old)
                    mark_stream_recursive(old_idx, a.old_stream, stream_used, block_used, used_ranges);
        }
        // What a changed file finds in kept blocks.
        for (const auto& v : last_versions) {
            if (!v)
                continue;
            for (const auto& piece : v->pieces) {
                const ChunkDesc& ch = old_idx.chunks[static_cast<std::size_t>(piece.chunk)];
                if (!piece.kept || drop_block[static_cast<std::size_t>(ch.block)])
                    continue;
                block_used[static_cast<std::size_t>(ch.block)] = true;
                use(ch, piece.offset, piece.length);
            }
        }
        const auto measure = [&] {
            std::vector<std::uint64_t> bytes(old_blocks);
            for (std::size_t b = 0; b < old_blocks; ++b)
                bytes[b] = block_used[b] ? interval_union_bytes(used_ranges[b]) : 0;
            return bytes;
        };
        std::vector<std::uint64_t> entry_bytes = measure();
        // Dependencies of a kept block count as used (reverse order: deps use blocks < b).
        for (std::size_t b = old_blocks; b-- > 0;) {
            if (!block_used[b])
                continue;
            for (const auto dep : old_idx.blocks[b].dependencies)
                mark_stream_recursive(old_idx, dep, stream_used, block_used, used_ranges);
        }
        if (refer) {
            // The pieces that a file has lost become the dictionary for what is new in it, and what a block
            // read that is packed again is that block's still. Neither is a reason to keep a block.
            std::uint64_t spent = 0;
            const auto spend = [&](const ChunkDesc& ch, std::uint64_t offset, std::uint64_t length) {
                const auto b = static_cast<std::size_t>(ch.block);
                if (!block_used[b] || stored_as_is(b) || spent + length > kMaxVersionDictionary)
                    return;
                spent += length;
                use(ch, offset, length);
            };
            for (const auto& v : last_versions) {
                std::uint64_t of_file = 0;
                for (std::size_t i = 0; v && i < v->pieces.size(); ++i) {
                    const auto& piece = v->pieces[i];
                    if (piece.kept || piece.content.empty() || of_file + piece.length > kMaxSpentPerFile)
                        continue;
                    of_file += piece.length;
                    spend(old_idx.chunks[static_cast<std::size_t>(piece.chunk)], piece.offset, piece.length);
                }
            }
            for (std::size_t b = 0; b < old_blocks; ++b)
                if (drop_block[b])
                    for (const auto dep : old_idx.blocks[b].dependencies)
                        for (const auto& r : old_idx.streams[static_cast<std::size_t>(dep)].chunks)
                            for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                                if (const auto& ch = old_idx.chunks[static_cast<std::size_t>(c)]; ch.length)
                                    spend(ch, 0, ch.length);
        }
        only_read_bytes = 0;
        if (o.purge_deleted) {
            block_live_bytes = std::move(entry_bytes);
            return;
        }
        block_live_bytes = measure();
        for (std::size_t b = 0; b < old_blocks; ++b) {
            if (entry_bytes[b] == 0) // it is there to be read by others, as a dictionary
                continue;
            only_read_bytes += block_live_bytes[b] - entry_bytes[b];
            if (only_entries_count)
                block_live_bytes[b] = entry_bytes[b];
        }
    };

    auto propagate_drops = [&]() {
        // Forward-propagate dropped blocks through block dependencies.
        std::vector<std::int8_t> memo(old_streams, -1);
        for (std::size_t b = 0; b < old_blocks; ++b) {
            if (drop_block[b])
                continue;
            for (const auto dep : old_idx.blocks[b].dependencies) {
                if (stream_touches_dropped(old_idx, dep, drop_block, memo)) {
                    drop_block[b] = true;
                    break;
                }
            }
        }
        // Move items referencing any dropped block to re-encoding.
        for (auto& pe : plan) {
            if (pe.source == ContentSource::keep_old_stream &&
                stream_touches_dropped(old_idx, pe.old_stream, drop_block, memo)) {
                const bool disk_ok =
                    pe.scan_idx.has_value() && scan_match[*pe.scan_idx] != ScanMatch::unreadable_keep_old;
                pe.source = disk_ok ? ContentSource::encode_disk_file : ContentSource::reencode_old_stream;
                pe.was_kept = true;
            }
            for (auto& a : pe.alts) {
                if (a.keep_old && stream_touches_dropped(old_idx, a.old_stream, drop_block, memo)) {
                    a.keep_old = false;
                    const bool disk_ok = pe.scan_idx.has_value() && !a.from_old_archive &&
                                         scan_match[*pe.scan_idx] != ScanMatch::unreadable_keep_old;
                    a.from_old_archive = !disk_ok;
                }
            }
        }
    };

    // Bytes of the plan's content, and how many of them are to be encoded.
    auto plan_byte_totals = [&]() -> std::pair<std::uint64_t, std::uint64_t> {
        std::uint64_t total_b = 0;
        std::uint64_t encode_b = 0;
        for (const auto& pe : plan) {
            if (pe.source == ContentSource::keep_old_stream) {
                const std::uint64_t sz = pe.old_origin ? pe.old_origin->size : pe.old_size;
                total_b += sz;
            } else if (pe.source == ContentSource::encode_disk_file) {
                const std::uint64_t sz = pe.scan_idx ? scan.entries[*pe.scan_idx].entry.size : pe.entry.size;
                total_b += sz;
                encode_b += sz;
            } else if (pe.source == ContentSource::reencode_old_stream) {
                const std::uint64_t sz = pe.old_origin ? pe.old_origin->size : pe.old_size;
                total_b += sz;
                encode_b += sz;
            }
            for (const auto& a : pe.alts) {
                total_b += a.size;
                if (!a.keep_old)
                    encode_b += a.size;
            }
        }
        return {total_b, encode_b};
    };

    // Before any block is made anew: what is new in the plan, and what the old blocks hold of it.
    recompute_liveness();
    const std::vector<std::uint64_t> first_live = block_live_bytes;
    auto [plan_bytes, new_bytes] = plan_byte_totals();
    for (std::size_t p = 0; p < plan.size(); ++p) {
        if (!last_versions[p] || !last_versions[p]->referred)
            continue;
        std::uint64_t kept = 0;
        for (const auto& piece : last_versions[p]->pieces)
            kept += piece.kept ? piece.length : 0;
        new_bytes -= std::min(kept, file_size(plan[p]));
    }
    const bool mostly_new = plan_bytes > 0 && new_bytes > plan_bytes / 2;

    std::uint64_t old_packed = 0, old_raw = 0;
    for (const auto& b : old_idx.blocks) {
        old_packed += b.stored_size;
        old_raw += b.raw_size;
    }
    // What a changed file has lost costs space until its block is made anew. That happens at once when the
    // lost bytes take more than a 400th of the archive and the block is small.
    if (refer) {
        std::vector<std::uint64_t> lost(old_blocks);
        for (const auto& v : last_versions)
            for (std::size_t i = 0; v && i < v->pieces.size(); ++i)
                if (const auto& piece = v->pieces[i]; !piece.kept)
                    lost[static_cast<std::size_t>(
                        old_idx.chunks[static_cast<std::size_t>(piece.chunk)].block)] += piece.length;
        std::uint64_t raw_left = old_raw / 8;
        for (std::size_t b = 0; b < old_blocks; ++b) {
            const auto& d = old_idx.blocks[b];
            if (!block_used[b] || d.raw_size == 0 || d.raw_size > raw_left)
                continue;
            const double packed = static_cast<double>(std::min(lost[b], d.raw_size)) *
                                  static_cast<double>(d.stored_size) / static_cast<double>(d.raw_size);
            if (packed > static_cast<double>(old_packed) / 400) {
                drop_block[b] = true;
                raw_left -= d.raw_size;
            }
        }
        propagate_drops();
    }
    const auto too_much_dead = [&](std::size_t b, std::uint64_t dead) {
        const std::uint64_t raw = old_idx.blocks[b].raw_size;
        if (o.purge_deleted)
            return dead > 0;
        return stored_as_is(b) ? dead > raw / 20 || dead > old_packed / 400 : dead * 4 > raw;
    };

    // Pass 1: drop any kept block with >25% dead raw bytes, or with any (to fixed point).
    auto drop_dead_blocks = [&]() {
        for (;;) {
            recompute_liveness();
            bool newly_dropped = false;
            for (std::size_t b = 0; b < old_blocks; ++b) {
                if (!block_used[b])
                    continue;
                const std::uint64_t raw = old_idx.blocks[b].raw_size;
                const std::uint64_t dead = raw > block_live_bytes[b] ? raw - block_live_bytes[b] : 0;
                if (too_much_dead(b, dead)) {
                    drop_block[b] = true;
                    newly_dropped = true;
                }
            }
            if (!newly_dropped)
                break;
            propagate_drops();
        }
    };

    drop_dead_blocks();

    // Pass 2: whole-archive dead-byte limit (kMaxDeadBps of the raw bytes and of the estimated packed
    // bytes, without what is new). Batch drops of the deadest kept blocks per iteration to keep planning
    // O(B log B + N) even on archives with thousands of partially dead blocks.
    auto over_dead_limit = [](std::uint64_t part, std::uint64_t whole) noexcept -> bool {
        return part > (whole / 10000) * kMaxDeadBps + ((whole % 10000) * kMaxDeadBps) / 10000;
    };
    auto est_packed = [&](std::size_t b, std::uint64_t part) noexcept -> std::uint64_t {
        const std::uint64_t raw = old_idx.blocks[b].raw_size;
        if (raw == 0 || part == 0)
            return 0;
        const double est = (static_cast<double>(part) * static_cast<double>(old_idx.blocks[b].stored_size)) /
                           static_cast<double>(raw);
        return static_cast<std::uint64_t>(est);
    };
    auto est_block_dead_packed = [&](std::size_t b) noexcept -> std::uint64_t {
        const std::uint64_t raw = old_idx.blocks[b].raw_size;
        return est_packed(b, raw > block_live_bytes[b] ? raw - block_live_bytes[b] : 0);
    };

    auto enforce_whole_archive_dead_limit = [&]() {
        for (;;) {
            std::uint64_t kept_raw = 0;
            std::uint64_t kept_dead_raw = 0;
            std::uint64_t kept_packed = 0;
            std::uint64_t kept_dead_packed = 0;
            std::vector<std::size_t> dead_candidates;
            for (std::size_t b = 0; b < old_blocks; ++b) {
                if (!block_used[b]) {
                    // Made anew, without dead bytes.
                    kept_raw += first_live[b];
                    kept_packed += est_packed(b, first_live[b]);
                    continue;
                }
                const std::uint64_t raw = old_idx.blocks[b].raw_size;
                const std::uint64_t dead = raw > block_live_bytes[b] ? raw - block_live_bytes[b] : 0;
                kept_raw += raw;
                kept_dead_raw += dead;
                kept_packed += old_idx.blocks[b].stored_size;
                kept_dead_packed += est_block_dead_packed(b);
                if (dead > 0 && raw > 0)
                    dead_candidates.push_back(b);
            }
            if (refer && !only_entries_count && only_read_bytes > kept_raw / 100 * kMaxReadOnlyPercent) {
                only_entries_count = true;
                drop_dead_blocks();
                continue;
            }
            const bool raw_over = over_dead_limit(kept_dead_raw, kept_raw);
            const bool packed_over = over_dead_limit(kept_dead_packed, kept_packed);
            if ((!raw_over && !packed_over) || dead_candidates.empty())
                break;

            const bool by_packed = packed_over && !raw_over;
            auto block_score = [&](std::size_t b) noexcept -> std::pair<double, std::uint64_t> {
                const std::uint64_t raw = old_idx.blocks[b].raw_size;
                const std::uint64_t dead = raw > block_live_bytes[b] ? raw - block_live_bytes[b] : 0;
                const std::uint64_t metric = by_packed ? est_block_dead_packed(b) : dead;
                const double denom =
                    by_packed ? static_cast<double>(std::max<std::uint64_t>(block_live_bytes[b], 1))
                              : static_cast<double>(raw);
                return {static_cast<double>(metric) / denom, metric};
            };
            std::sort(dead_candidates.begin(), dead_candidates.end(), [&](std::size_t a, std::size_t c) {
                const auto sa = block_score(a);
                const auto sc = block_score(c);
                if (sa.first != sc.first)
                    return sa.first > sc.first;
                if (sa.second != sc.second)
                    return sa.second > sc.second;
                return a > c;
            });

            std::uint64_t rem_raw = kept_raw;
            std::uint64_t rem_dead_raw = kept_dead_raw;
            std::uint64_t rem_packed = kept_packed;
            std::uint64_t rem_dead_packed = kept_dead_packed;
            std::size_t dropped_now = 0;
            for (const std::size_t b : dead_candidates) {
                const std::uint64_t dead = old_idx.blocks[b].raw_size - block_live_bytes[b];
                const std::uint64_t est_dp = est_block_dead_packed(b);
                if (by_packed && est_dp == 0)
                    continue;
                drop_block[b] = true;
                ++dropped_now;
                rem_raw -= dead;
                rem_dead_raw -= dead;
                rem_packed -= est_dp;
                rem_dead_packed -= est_dp;
                if (!over_dead_limit(rem_dead_raw, rem_raw) && !over_dead_limit(rem_dead_packed, rem_packed))
                    break;
            }
            if (dropped_now == 0)
                break;
            propagate_drops();
            drop_dead_blocks();
        }
    };

    enforce_whole_archive_dead_limit();

    // Pass 3: join small kept blocks left by earlier updates within the same solid lane.
    if (o.profile.solid.enabled && old_blocks > 0) {
        const auto [total_plan_raw, current_encode_bytes] = plan_byte_totals();
        const std::uint64_t solid_bytes =
            static_cast<std::uint64_t>(o.profile.solid.block_mib) * (1024ull * 1024ull);
        const std::uint64_t small_limit =
            std::min<std::uint64_t>({solid_bytes / 8, total_plan_raw / 8, std::uint64_t{4} << 20});

        if (current_encode_bytes > 0 && !mostly_new && small_limit > 0) {
            // Pin large blocks, store-only blocks, blocks backing derived (transformed) streams,
            // blocks shared with large or multi-block stored streams, and every block they
            // transitively depend on so small-block consolidation never cascades into a large
            // kept file or re-runs expensive stream rebuilds on untouched files.
            std::vector<bool> pinned(old_blocks, false);
            for (std::size_t b = 0; b < old_blocks; ++b) {
                if (!block_used[b])
                    continue;
                const BlockDesc& ob = old_idx.blocks[b];
                const bool is_store = (ob.stages.size() == 1 && ob.stages[0].method.id == 0);
                if (is_store || ob.raw_size >= small_limit)
                    pinned[b] = true;
            }
            std::vector<bool> pin_stream_seen(old_streams, false);
            auto mark_stream_pinned = [&](auto& self, std::uint64_t sid) -> void {
                if (sid >= old_streams || pin_stream_seen[static_cast<std::size_t>(sid)])
                    return;
                pin_stream_seen[static_cast<std::size_t>(sid)] = true;
                const StreamDesc& sd = old_idx.streams[static_cast<std::size_t>(sid)];
                if (sd.kind == StreamKind::stored) {
                    for (const auto& r : sd.chunks)
                        for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                            pinned[static_cast<std::size_t>(
                                old_idx.chunks[static_cast<std::size_t>(c)].block)] = true;
                } else {
                    for (const auto in : sd.inputs)
                        self(self, in);
                }
            };
            bool pin_changed = true;
            while (pin_changed) {
                pin_changed = false;
                for (std::size_t s = 0; s < old_streams; ++s) {
                    if (!stream_used[s] || pin_stream_seen[s])
                        continue;
                    const StreamDesc& sd = old_idx.streams[s];
                    bool should_pin = (sd.kind == StreamKind::derived) || (sd.size >= small_limit);
                    if (!should_pin && sd.kind == StreamKind::stored) {
                        std::uint64_t first_blk = std::numeric_limits<std::uint64_t>::max();
                        for (const auto& r : sd.chunks) {
                            for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                                const std::uint64_t blk = old_idx.chunks[static_cast<std::size_t>(c)].block;
                                if (pinned[static_cast<std::size_t>(blk)] ||
                                    (first_blk != std::numeric_limits<std::uint64_t>::max() &&
                                     blk != first_blk)) {
                                    should_pin = true;
                                    break;
                                }
                                first_blk = blk;
                            }
                            if (should_pin)
                                break;
                        }
                    }
                    if (should_pin) {
                        mark_stream_pinned(mark_stream_pinned, s);
                        pin_changed = true;
                    }
                }
                for (std::size_t b = old_blocks; b-- > 0;) {
                    if (!pinned[b])
                        continue;
                    for (const auto dep : old_idx.blocks[b].dependencies) {
                        if (dep < old_streams && !pin_stream_seen[static_cast<std::size_t>(dep)]) {
                            mark_stream_pinned(mark_stream_pinned, dep);
                            pin_changed = true;
                        }
                    }
                }
            }

            std::vector<std::size_t> small_blocks;
            for (std::size_t b = 0; b < old_blocks; ++b) {
                if (block_used[b] && !pinned[b] && old_idx.blocks[b].raw_size > 0 &&
                    old_idx.blocks[b].raw_size < small_limit)
                    small_blocks.push_back(b);
            }

            if (!small_blocks.empty()) {
                auto peek_lane = [&](const PlannedEntry& pe) -> std::optional<std::string> {
                    if (!pe.scan_idx)
                        return std::nullopt;
                    const fs::ScanEntry& se = scan.entries[*pe.scan_idx];
                    if (se.entry.type != EntryType::file)
                        return std::nullopt;
                    std::array<std::uint8_t, 4096> buf{};
                    std::size_t got = 0;
                    if (se.entry.size > 0) {
                        auto f = fs::InputFile::open_source(se.source);
                        if (!f)
                            return std::nullopt;
                        const std::size_t want =
                            static_cast<std::size_t>(std::min<std::uint64_t>(se.entry.size, buf.size()));
                        auto rd = f->read_at(0, MutableByteSpan(buf.data(), want));
                        if (!rd)
                            return std::nullopt;
                        got = *rd;
                    }
                    const auto cls =
                        analysis::classify(ByteSpan(buf.data(), got), se.entry.size, pe.display_path);
                    return route_for(o.profile, cls, pe.display_path).key();
                };

                // Map each small kept block to the solid lane of its first on-disk representative.
                std::vector<std::size_t> block_rep_plan(old_blocks, std::numeric_limits<std::size_t>::max());
                for (std::size_t p = 0; p < plan.size(); ++p) {
                    const PlannedEntry& pe = plan[p];
                    if (pe.source != ContentSource::keep_old_stream || !pe.scan_idx)
                        continue;
                    if (pe.old_stream >= old_streams)
                        continue;
                    const StreamDesc& sd = old_idx.streams[static_cast<std::size_t>(pe.old_stream)];
                    if (sd.kind != StreamKind::stored || sd.chunks.empty())
                        continue;
                    const std::size_t blk = static_cast<std::size_t>(
                        old_idx.chunks[static_cast<std::size_t>(sd.chunks.front().first)].block);
                    if (blk < old_blocks && block_used[blk] && !pinned[blk] &&
                        block_rep_plan[blk] == std::numeric_limits<std::size_t>::max())
                        block_rep_plan[blk] = p;
                }

                std::map<std::string, std::vector<std::size_t>> small_by_lane;
                for (const std::size_t b : small_blocks) {
                    if (block_rep_plan[b] == std::numeric_limits<std::size_t>::max())
                        continue;
                    if (auto lane = peek_lane(plan[block_rep_plan[b]]))
                        small_by_lane[*lane].push_back(b);
                }

                // Measure newly encoded bytes per lane (only when small kept blocks exist).
                std::map<std::string, std::uint64_t> encode_by_lane;
                if (!small_by_lane.empty()) {
                    for (const auto& pe : plan) {
                        if (pe.source != ContentSource::encode_disk_file || !pe.scan_idx)
                            continue;
                        if (auto lane = peek_lane(pe))
                            encode_by_lane[*lane] += scan.entries[*pe.scan_idx].entry.size;
                    }
                }

                // Join small blocks strictly within the same solid lane so untouched lanes
                // from an earlier create are never pointlessly re-encoded.
                std::vector<std::size_t> to_join;
                for (auto& [lane, blks] : small_by_lane) {
                    std::sort(blks.begin(), blks.end(), [&](std::size_t a, std::size_t c) {
                        if (old_idx.blocks[a].raw_size != old_idx.blocks[c].raw_size)
                            return old_idx.blocks[a].raw_size < old_idx.blocks[c].raw_size;
                        return a > c; // prefer newer update blocks on ties
                    });
                    const auto it = encode_by_lane.find(lane);
                    const std::uint64_t lane_enc = (it != encode_by_lane.end()) ? it->second : 0;
                    const bool join_with_new = lane_enc > 0;
                    if (!join_with_new && blks.size() < 2)
                        continue;
                    std::vector<std::size_t> lane_pick;
                    std::uint64_t lane_joined_live = 0;
                    for (const std::size_t b : blks) {
                        const std::uint64_t live = block_live_bytes[b];
                        if (lane_joined_live + live > small_limit)
                            continue;
                        if (lane_enc % solid_bytes + lane_joined_live + live > solid_bytes)
                            continue;
                        lane_pick.push_back(b);
                        lane_joined_live += live;
                    }
                    if (join_with_new ? !lane_pick.empty() : lane_pick.size() >= 2)
                        to_join.insert(to_join.end(), lane_pick.begin(), lane_pick.end());
                }

                if (!to_join.empty()) {
                    for (const std::size_t b : to_join)
                        drop_block[b] = true;
                    rep.blocks_joined = to_join.size();
                    propagate_drops();
                    drop_dead_blocks();
                    enforce_whole_archive_dead_limit();
                }
            }
        }
    }

    // Pass 4: rebuild when more than half of the content is new. Old content that is only packed again does
    // not count: its blocks name the method that won for them.
    std::uint64_t kept_block_count = 0;
    for (std::size_t b = 0; b < old_blocks; ++b)
        if (block_used[b])
            ++kept_block_count;
    if (kept_block_count > 0 && mostly_new) {
        rep.rebuilt_fresh = true;
        rep.blocks_joined = 0;
        rep.notes.push_back("rebuilt archive from scratch: more than half of the content bytes are new");
        std::fill(block_used.begin(), block_used.end(), false);
        std::fill(stream_used.begin(), stream_used.end(), false);
        std::fill(block_live_bytes.begin(), block_live_bytes.end(), 0);
        kept_block_count = 0;
        for (auto& pe : plan) {
            pe.was_kept = false;
            if (pe.source == ContentSource::keep_old_stream) {
                const bool disk_ok =
                    pe.scan_idx.has_value() && scan_match[*pe.scan_idx] != ScanMatch::unreadable_keep_old;
                pe.source = disk_ok ? ContentSource::encode_disk_file : ContentSource::reencode_old_stream;
            }
            for (auto& a : pe.alts) {
                if (a.keep_old) {
                    a.keep_old = false;
                    const bool disk_ok = pe.scan_idx.has_value() && !a.from_old_archive &&
                                         scan_match[*pe.scan_idx] != ScanMatch::unreadable_keep_old;
                    a.from_old_archive = !disk_ok;
                }
            }
        }
    }

    const auto [total_content_bytes, encode_content_bytes] = plan_byte_totals();

    rep.blocks_copied = kept_block_count;
    rep.blocks_reencoded = old_blocks - kept_block_count;
    for (std::size_t b = 0; b < old_blocks; ++b) {
        if (!block_used[b])
            continue;
        rep.raw_bytes_kept += old_idx.blocks[b].raw_size;
        rep.dead_bytes_kept += old_idx.blocks[b].raw_size > block_live_bytes[b]
                                   ? old_idx.blocks[b].raw_size - block_live_bytes[b]
                                   : 0;
    }

    // Dry run: verify structure checksums of the old archive and return the plan.
    if (o.dry_run) {
        for (std::uint64_t b = 0; b < old_blocks; ++b) {
            pr.pause_point(stop);
            if (stop.stop_requested())
                return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
            if (auto st = reader->check_block_payload(b); !st)
                return std::unexpected(failed(damaged_archive_error(st.error())));
        }
        for (const auto& pe : plan) {
            if (pe.entry.type == EntryType::file)
                ++rep.files;
            else if (pe.entry.type == EntryType::directory)
                ++rep.directories;
            else if (pe.entry.type == EntryType::symlink)
                ++rep.links;
            else if (pe.entry.type == EntryType::hardlink)
                ++rep.hardlinks;
            else if (pe.entry.type == EntryType::special)
                ++rep.specials;
        }
        rep.input_bytes = total_content_bytes;
        rep.seconds = pr.elapsed_seconds();
        pr.phase = JobPhase::finished;
        return rep;
    }

    // Check dropped old blocks' headers and payload checksums up front so any
    // damaged archive is refused before writing a new one.
    for (std::uint64_t b = 0; b < old_blocks; ++b) {
        if (block_used[static_cast<std::size_t>(b)])
            continue;
        pr.pause_point(stop);
        if (stop.stop_requested())
            return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
        if (auto st = reader->check_block_payload(b); !st)
            return std::unexpected(failed(damaged_archive_error(st.error())));
    }

    // The old versions that new content may refer to or read, as far as their blocks are kept.
    std::vector<OldVersion> old_versions;
    std::vector<std::vector<std::size_t>> versions_of(plan.size());
    if (refer && kept_block_count > 0) {
        const std::vector<std::uint32_t> depth = block_depths(old_idx);
        const auto block_of = [&](std::uint64_t chunk) {
            return static_cast<std::size_t>(old_idx.chunks[static_cast<std::size_t>(chunk)].block);
        };
        // Blocks that read others are read in turn, but not without end.
        const auto readable = [&](std::uint64_t chunk) {
            return block_used[block_of(chunk)] && depth[block_of(chunk)] <= kMaxReadDepth;
        };
        std::map<std::uint64_t, std::size_t> read_before; // streams that blocks read
        for (std::size_t p = 0; p < plan.size(); ++p) {
            const PlannedEntry& pe = plan[p];
            const bool again =
                (pe.source == ContentSource::encode_disk_file && pe.old_entry_idx) || pe.was_kept;
            if (!again || pe.source == ContentSource::keep_old_stream || pe.old_size == 0)
                continue;
            pr.pause_point(stop);
            if (stop.stop_requested())
                return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
            std::set<std::size_t> held; // by these blocks
            for (const auto s : stored_streams(old_idx, pe.old_stream))
                for (const auto& r : old_idx.streams[static_cast<std::size_t>(s)].chunks)
                    for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                        held.insert(block_of(c));
            if (auto& v = last_versions[p]) {
                std::erase_if(v->pieces,
                              [&](const OldPiece& piece) { return !block_used[block_of(piece.chunk)]; });
                for (auto& piece : v->pieces)
                    if (!readable(piece.chunk))
                        piece.content = {};
                if (!v->pieces.empty()) {
                    versions_of[p].push_back(old_versions.size());
                    old_versions.push_back(std::move(*v));
                }
                v.reset();
            }
            for (const auto b : held) {
                if (block_used[b] && depth[b] <= kMaxReadDepth)
                    continue;
                for (const auto dep : old_idx.blocks[b].dependencies) {
                    const auto [it, first] = read_before.try_emplace(dep, old_versions.size());
                    if (first) {
                        auto v = read_old_dictionary(*reader, dep, stop);
                        if (!v)
                            return std::unexpected(failed(damaged_archive_error(v.error())));
                        std::erase_if(v->pieces,
                                      [&](const OldPiece& piece) { return !readable(piece.chunk); });
                        old_versions.push_back(std::move(*v));
                    }
                    versions_of[p].push_back(it->second);
                }
            }
        }
    }
    last_versions.clear();

    pr.phase = JobPhase::compressing;
    pr.total_items = plan.size();
    pr.total_bytes = encode_content_bytes;

    rep.objective = std::string(config::objective_name(opt.objective)) + ": " + objective_formula(cfg);
    rep.target_ratio = opt.target_archive_ratio;

    WriterOptions wo;
    wo.overwrite = true;
    wo.redundant_index = o.profile.verification.redundant_index;
    wo.deterministic = false;
    // An archive without a profile gets one only when the caller chose it.
    wo.writer_name =
        writer_text(o.archive_profile && named.empty() ? "" : config::same_as_builtin(o.profile));
    if (reader->encrypted()) {
        const auto& rec = reader->encryption_record();
        EncryptOptions eo;
        eo.password = held_password->view();
        if (rec) {
            eo.opslimit = rec->opslimit;
            eo.memlimit = rec->memlimit;
        }
        wo.encryption = eo;
    } else if (o.encryption) {
        wo.encryption = o.encryption;
    }
    wo.recovery_percent = eff_recovery;
    wo.recovery_threads = threads;
    wo.recovery_step = [&pr, &stop](std::uint64_t) -> Status {
        pr.pause_point(stop);
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        return {};
    };

    rep.leftovers = fs::remove_leftover_temporaries(
        o.archive.has_parent_path() ? o.archive.parent_path() : ".", {o.archive.filename()});
    PACKER_TRY_ASSIGN(ArchiveWriter w, ArchiveWriter::create(o.archive, wo));

    pr.temp_limit = bb.temp_limit;

    // Remap kept blocks, chunks, and streams in strictly increasing order.
    std::vector<std::uint64_t> kept_old_blocks;
    kept_old_blocks.reserve(static_cast<std::size_t>(kept_block_count));
    std::vector<std::uint64_t> block_map(old_blocks, std::numeric_limits<std::uint64_t>::max());
    for (std::size_t b = 0; b < old_blocks; ++b) {
        if (block_used[b]) {
            block_map[b] = kept_old_blocks.size();
            kept_old_blocks.push_back(b);
        }
    }
    std::vector<std::uint64_t> kept_old_streams;
    std::vector<std::uint64_t> stream_map(old_streams, std::numeric_limits<std::uint64_t>::max());
    for (std::size_t s = 0; s < old_streams; ++s) {
        if (stream_used[s]) {
            stream_map[s] = kept_old_streams.size();
            kept_old_streams.push_back(s);
        }
    }
    std::vector<bool> chunk_used(old_idx.chunks.size(), false);
    for (const auto s : kept_old_streams) {
        const StreamDesc& sd = old_idx.streams[static_cast<std::size_t>(s)];
        if (sd.kind != StreamKind::stored)
            continue;
        for (const auto& r : sd.chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                chunk_used[static_cast<std::size_t>(c)] = true;
    }
    for (const auto& v : old_versions) // what is not read in the end is taken out again
        for (const auto& piece : v.pieces)
            chunk_used[static_cast<std::size_t>(piece.chunk)] = true;
    // Unchanged files that were taken apart, or have chunks in kept blocks.
    std::vector<bool> takes_over(plan.size());
    for (std::size_t p = 0; p < plan.size(); ++p) {
        if (!plan[p].was_kept)
            continue;
        const auto stream = static_cast<std::size_t>(plan[p].old_stream);
        takes_over[p] = old_idx.streams[stream].kind == StreamKind::derived;
        for (const auto s : stored_streams(old_idx, plan[p].old_stream))
            for (const auto& r : old_idx.streams[static_cast<std::size_t>(s)].chunks)
                for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                    if (block_used[static_cast<std::size_t>(
                            old_idx.chunks[static_cast<std::size_t>(c)].block)]) {
                        chunk_used[static_cast<std::size_t>(c)] = true;
                        takes_over[p] = true;
                    }
    }
    std::vector<std::uint64_t> chunk_map(old_idx.chunks.size(), std::numeric_limits<std::uint64_t>::max());
    std::vector<ChunkDesc> kept_chunks;
    for (std::size_t c = 0; c < old_idx.chunks.size(); ++c) {
        if (!chunk_used[c])
            continue;
        chunk_map[c] = kept_chunks.size();
        ChunkDesc nc = old_idx.chunks[c];
        nc.block = block_map[static_cast<std::size_t>(nc.block)];
        kept_chunks.push_back(nc);
    }

    // Write kept blocks first (checked payload copied without decoding, re-sealed if encrypted).
    std::map<std::string, std::uint64_t> copied_methods;
    std::uint64_t copied_stored_blocks = 0;
    for (std::size_t i = 0; i < kept_old_blocks.size(); ++i) {
        pr.pause_point(stop);
        (void)check_hard_limit();
        if (stop.stop_requested()) {
            w.abandon();
            return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
        }
        const std::uint64_t old_b = kept_old_blocks[i];
        auto payload = reader->read_block_payload(old_b);
        if (!payload) {
            w.abandon();
            return std::unexpected(failed(damaged_archive_error(payload.error())));
        }
        const BlockDesc& ob = old_idx.blocks[static_cast<std::size_t>(old_b)];
        EncodedBlock eb;
        eb.raw_size = ob.raw_size;
        eb.decode_memory = ob.decode_memory;
        eb.stages = ob.stages;
        eb.payload = std::move(*payload);
        std::vector<std::uint64_t> deps;
        deps.reserve(ob.dependencies.size());
        for (const auto dep : ob.dependencies)
            deps.push_back(stream_map[static_cast<std::size_t>(dep)]);
        auto added_id = w.add_block(eb, std::move(deps));
        if (!added_id) {
            w.abandon();
            return std::unexpected(failed(added_id.error()));
        }
        if (*added_id != i) {
            w.abandon();
            return make_error(ErrorCode::internal, "copied block written out of order");
        }
        ++copied_methods[describe_stages(ob.stages)];
        if (ob.stages.size() == 1 && ob.stages[0].method.id == 0)
            ++copied_stored_blocks;
        pr.output_bytes = w.position();
        pr.temp_bytes = w.position();
        if (bb.temp_limit && w.position() > bb.temp_limit) {
            w.abandon();
            return make_error(ErrorCode::limit_exceeded,
                              std::format("the archive's temporary file reached the {} MiB storage limit "
                                          "(resources.max_temp_storage_mib); archive was not replaced",
                                          bb.temp_limit >> 20));
        }
    }

    Index& out_idx = w.index();
    out_idx.chunks = std::move(kept_chunks);
    out_idx.streams.reserve(kept_old_streams.size());
    for (const auto s : kept_old_streams) {
        const StreamDesc& os = old_idx.streams[static_cast<std::size_t>(s)];
        StreamDesc ns;
        ns.kind = os.kind;
        ns.size = os.size;
        if (os.kind == StreamKind::stored) {
            for (const auto& r : os.chunks) {
                for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                    const std::uint64_t nc = chunk_map[static_cast<std::size_t>(c)];
                    if (!ns.chunks.empty() && ns.chunks.back().first + ns.chunks.back().count == nc)
                        ++ns.chunks.back().count;
                    else
                        ns.chunks.push_back({nc, 1});
                }
            }
        } else {
            ns.method = os.method;
            ns.params = os.params;
            ns.digest = os.digest;
            ns.inputs.reserve(os.inputs.size());
            for (const auto in : os.inputs)
                ns.inputs.push_back(stream_map[static_cast<std::size_t>(in)]);
        }
        out_idx.streams.push_back(std::move(ns));
    }

    // Initialize Builder, SharedStreams, and SimilarStreams on top of the kept blocks/chunks/streams.
    Builder b(w, cfg, bb.block_size, threads, bb.inflight_budget, bb.open_budget, bb.temp_limit, bb.dedup,
              static_cast<std::size_t>(bb.dedup_budget / 128), pr, stop);
    SharedStreams shared(bb.dedup, pr);
    SimilarStreams similar(bb.dedup, bb.similar_budget, pr);

    // The bytes of the blocks that are not kept are packed with those blocks' methods first.
    std::vector<std::shared_ptr<const OldBlock>> dropped_blocks(old_blocks);
    Builder::OldChunks dropped_chunks;
    for (const ChunkDesc& ch : old_idx.chunks) {
        const auto bi = static_cast<std::size_t>(ch.block);
        if (block_used[bi])
            continue;
        if (!dropped_blocks[bi]) {
            const BlockDesc& ob = old_idx.blocks[bi];
            dropped_blocks[bi] = std::make_shared<const OldBlock>(
                OldBlock{ob.stages, ob.raw_size, ob.stored_size, !ob.dependencies.empty()});
        }
        dropped_chunks.try_emplace(ch.digest, dropped_blocks[bi]);
    }
    b.set_old_chunks(std::move(dropped_chunks));
    for (auto& v : old_versions) {
        for (auto& piece : v.pieces)
            piece.chunk = chunk_map[static_cast<std::size_t>(piece.chunk)];
        (void)b.add_old_version(std::move(v)); // numbered from 0, as here
    }
    // The block of a changed file's last version, when it was stored as it is.
    const auto last_version = [&](const PlannedEntry& pe) -> std::shared_ptr<const OldBlock> {
        if (!pe.old_entry_idx || pe.old_size == 0 || pe.old_stream >= old_streams)
            return nullptr;
        const StreamDesc& sd = old_idx.streams[static_cast<std::size_t>(pe.old_stream)];
        if (sd.kind != StreamKind::stored || sd.chunks.empty())
            return nullptr;
        return dropped_blocks[static_cast<std::size_t>(
            old_idx.chunks[static_cast<std::size_t>(sd.chunks.front().first)].block)];
    };

    if (shared.active() && !shared.group_scoped()) {
        for (const auto& pe : plan) {
            if (pe.source == ContentSource::keep_old_stream)
                shared.add(pe.old_digest, pe.old_size, "",
                           stream_map[static_cast<std::size_t>(pe.old_stream)]);
            for (const auto& a : pe.alts)
                if (a.keep_old)
                    shared.add(a.old_digest, a.size, "", stream_map[static_cast<std::size_t>(a.old_stream)]);
        }
    }

    // Order files that need encoding (solid lane ordering for disk files).
    std::vector<std::size_t> encode_indices;
    for (std::size_t p = 0; p < plan.size(); ++p) {
        if (plan[p].source == ContentSource::encode_disk_file ||
            plan[p].source == ContentSource::reencode_old_stream)
            encode_indices.push_back(p);
    }
    if (o.profile.solid.enabled && encode_indices.size() >= 2) {
        std::vector<std::string> enc_paths;
        std::vector<std::uint64_t> enc_sizes;
        enc_paths.reserve(encode_indices.size());
        enc_sizes.reserve(encode_indices.size());
        for (const std::size_t p : encode_indices) {
            enc_paths.push_back(plan[p].display_path);
            enc_sizes.push_back(plan[p].source == ContentSource::encode_disk_file && plan[p].scan_idx
                                    ? scan.entries[*plan[p].scan_idx].entry.size
                                    : plan[p].old_size);
        }
        const std::uint64_t solid_bytes =
            static_cast<std::uint64_t>(o.profile.solid.block_mib) * (1024ull * 1024ull);
        const auto perm = order_lane_entries(enc_paths, enc_sizes, solid_bytes);
        std::vector<std::size_t> ordered;
        ordered.reserve(encode_indices.size());
        for (const std::size_t idx : perm)
            ordered.push_back(encode_indices[idx]);
        encode_indices = std::move(ordered);
    }

    struct EncodedResult {
        bool done = false;
        bool ok = false;
        bool kept_old_fallback = false;
        ReadOutcome outcome;
        std::vector<AltStream> alt_streams;
        std::uint64_t alt_bytes = 0;
    };
    std::vector<EncodedResult> encoded(plan.size());

    std::unordered_map<std::uint64_t, std::size_t> dropped_by_size;
    for (const auto& [size, entries] : gone_by_size)
        for (const std::size_t gi : entries)
            if (!old_moved_consumed[gi] && old_kept_to_plan[gi] == std::numeric_limits<std::size_t>::max())
                dropped_by_size.try_emplace(size, gi);

    auto fallback_to_old_entry = [&](std::size_t p, const Error& err) -> Status {
        PlannedEntry& pe = plan[p];
        EncodedResult& er = encoded[p];
        const std::string shown =
            pe.scan_idx ? fs::os::display(scan.entries[*pe.scan_idx].source) : pe.display_path;
        const bool fatal = is_fatal(err);
        if (fatal || o.unreadable == UnreadablePolicy::abort) {
            w.abandon();
            if (fatal)
                return std::unexpected(failed(err));
            return std::unexpected(Error{err.code, shown + ": " + err.message});
        }
        // It could be read when the update was planned, so nothing was kept for it.
        if (pe.scan_idx) {
            if (const auto d = dropped_by_size.find(scan.entries[*pe.scan_idx].entry.size);
                d != dropped_by_size.end()) {
                w.abandon();
                return std::unexpected(Error{
                    err.code, std::format("{}: {}; it may be '{}' under a new name, which would be lost. "
                                          "The archive was not changed; run the update again",
                                          shown, err.message, old_display[d->second])});
            }
        }
        if (pe.old_entry_idx.has_value()) {
            const Entry& oe = old_idx.entries[*pe.old_entry_idx];
            const OldFileContent oc = resolve_old_content(old_idx, *pe.old_entry_idx);
            rep.issues.push_back({shown, "kept previous version from archive (" + err.message + ")", false});
            ++pr.warnings;
            if (stream_map[static_cast<std::size_t>(oc.stream)] != std::numeric_limits<std::size_t>::max()) {
                er.outcome = {stream_map[static_cast<std::size_t>(oc.stream)], oc.stored_size,
                              oc.stored_digest, false, oc.content_origin};
            } else {
                auto re = copy_stream_reencode(*reader, oc.stream, oc.stored_size, oc.stored_digest, b,
                                               shared, similar, out_idx, pe.display_path, o.profile, false,
                                               pr, stop, threads);
                if (!re) {
                    w.abandon();
                    return std::unexpected(failed(damaged_archive_error(re.error())));
                }
                er.outcome = *re;
                er.outcome.origin = oc.content_origin;
            }
            er.alt_streams.clear();
            er.alt_bytes = 0;
            const Entry& oe_content = old_idx.entries[oc.target_entry];
            for (const auto& a : oe_content.meta.alt_streams) {
                if (stream_map[static_cast<std::size_t>(a.stream)] !=
                    std::numeric_limits<std::size_t>::max()) {
                    er.alt_streams.push_back(
                        {a.name, a.size, stream_map[static_cast<std::size_t>(a.stream)], a.digest});
                } else {
                    auto are =
                        copy_stream_reencode(*reader, a.stream, a.size, a.digest, b, shared, similar, out_idx,
                                             pe.display_path + ":" + unicode::to_display_utf8(a.name),
                                             o.profile, false, pr, stop, threads);
                    if (!are) {
                        w.abandon();
                        return std::unexpected(failed(damaged_archive_error(are.error())));
                    }
                    er.alt_streams.push_back({a.name, are->size, are->stream, are->digest});
                }
                er.alt_bytes += a.size;
            }
            // Preserve the planned destination name/encoding in case this entry was a detected move.
            const NameEncoding dest_enc = pe.entry.name_encoding;
            const std::string dest_name = pe.entry.name;
            pe.entry = oe;
            pe.entry.name_encoding = dest_enc;
            pe.entry.name = dest_name;
            pe.entry.type = EntryType::file;
            pe.entry.hardlink_target = 0;
            pe.entry.meta.alt_streams.clear();
            er.kept_old_fallback = true;
            er.ok = true;
            return {};
        }
        rep.issues.push_back({shown, err.message, true});
        ++pr.warnings;
        er.ok = false;
        return {};
    };

    auto encode_alts_for = [&](std::size_t p, std::vector<AltStream>& out_alts,
                               std::uint64_t& out_alt_bytes) -> Status {
        const PlannedEntry& pe = plan[p];
        const std::string shown =
            pe.scan_idx ? fs::os::display(scan.entries[*pe.scan_idx].source) : pe.display_path;
        for (const auto& a : pe.alts) {
            if (a.keep_old) {
                out_alts.push_back(
                    {a.name, a.size, stream_map[static_cast<std::size_t>(a.old_stream)], a.old_digest});
                out_alt_bytes += a.size;
                continue;
            }
            if (a.from_old_archive) {
                auto ar =
                    copy_stream_reencode(*reader, a.old_stream, a.size, a.old_digest, b, shared, similar,
                                         out_idx, pe.display_path + ":" + unicode::to_display_utf8(a.name),
                                         o.profile, false, pr, stop, threads);
                if (!ar) {
                    w.abandon();
                    return std::unexpected(failed(damaged_archive_error(ar.error())));
                }
                out_alts.push_back({a.name, ar->size, ar->stream, ar->digest});
                out_alt_bytes += ar->size;
                continue;
            }
            const fs::ScanEntry& se = scan.entries[*pe.scan_idx];
#if defined(_WIN32)
            const stdfs::path ap = se.source.native() + L":" + unicode::wtf8_to_wide(a.name);
#else
            const stdfs::path ap = se.source;
#endif
            auto ar = read_stream_into(b, shared, similar, out_idx, ap,
                                       pe.display_path + ":" + unicode::to_display_utf8(a.name), o.profile,
                                       false, false, std::nullopt, nullptr, pr, stop, threads);
            if (!ar) {
                const Error& err = ar.error();
                const bool fatal = is_fatal(err);
                if (fatal || o.unreadable == UnreadablePolicy::abort) {
                    w.abandon();
                    if (fatal)
                        return std::unexpected(failed(err));
                    return std::unexpected(Error{err.code, shown + ": alternate stream '" +
                                                               unicode::to_display_utf8(a.name) +
                                                               "': " + err.message});
                }
                // If the old archive already held an alternate stream with this name, retain it
                // rather than silently dropping previously backed-up data.
                const AltStream* prev_alt = nullptr;
                if (pe.old_entry_idx) {
                    const OldFileContent oc = resolve_old_content(old_idx, *pe.old_entry_idx);
                    const Entry& oe_target =
                        old_idx.entries[oc.file_like ? oc.target_entry : *pe.old_entry_idx];
                    for (const auto& oa : oe_target.meta.alt_streams) {
                        if (oa.name == a.name) {
                            prev_alt = &oa;
                            break;
                        }
                    }
                }
                if (prev_alt) {
                    rep.issues.push_back({shown,
                                          "alternate stream '" + unicode::to_display_utf8(a.name) +
                                              "': " + err.message + " (kept previous archived version)",
                                          false});
                    ++pr.warnings;
                    if (stream_map[static_cast<std::size_t>(prev_alt->stream)] !=
                        std::numeric_limits<std::size_t>::max()) {
                        out_alts.push_back({prev_alt->name, prev_alt->size,
                                            stream_map[static_cast<std::size_t>(prev_alt->stream)],
                                            prev_alt->digest});
                    } else {
                        auto are = copy_stream_reencode(
                            *reader, prev_alt->stream, prev_alt->size, prev_alt->digest, b, shared, similar,
                            out_idx, pe.display_path + ":" + unicode::to_display_utf8(prev_alt->name),
                            o.profile, false, pr, stop, threads);
                        if (!are) {
                            w.abandon();
                            return std::unexpected(failed(damaged_archive_error(are.error())));
                        }
                        out_alts.push_back({prev_alt->name, are->size, are->stream, are->digest});
                    }
                    out_alt_bytes += prev_alt->size;
                    continue;
                }
                rep.issues.push_back(
                    {shown, "alternate stream '" + unicode::to_display_utf8(a.name) + "': " + err.message,
                     true});
                ++pr.warnings;
                continue;
            }
            out_alts.push_back({a.name, ar->size, ar->stream, ar->digest});
            out_alt_bytes += ar->size;
        }
        return {};
    };

    for (const std::size_t p : encode_indices) {
        pr.pause_point(stop);
        (void)check_hard_limit();
        if (stop.stop_requested()) {
            w.abandon();
            return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
        }
        PlannedEntry& pe = plan[p];
        EncodedResult& er = encoded[p];
        er.done = true;
        pr.set_item(pe.display_path);
        if (takes_over[p]) {
            auto id = copy_parts(*reader, pe.old_stream, chunk_map, stream_map, b, out_idx, pe.display_path,
                                 o.profile, pr, stop);
            if (!id) {
                w.abandon();
                return std::unexpected(failed(damaged_archive_error(id.error())));
            }
            if (shared.active() && !shared.group_scoped())
                shared.add(pe.old_digest, pe.old_size, "", *id);
            pr.done_bytes += pe.old_origin ? pe.old_origin->size : pe.old_size;
            er.outcome = {*id, pe.old_size, pe.old_digest, true, pe.old_origin};
            PACKER_TRY_STATUS(encode_alts_for(p, er.alt_streams, er.alt_bytes));
            er.ok = true;
        } else if (pe.source == ContentSource::encode_disk_file) {
            const fs::ScanEntry& se = scan.entries[*pe.scan_idx];
            b.set_last_version(last_version(pe), versions_of[p]);
            auto r = read_stream_into(b, shared, similar, out_idx, se.source, pe.display_path, o.profile,
                                      false, o.profile.optimization.fidelity == config::Fidelity::content,
                                      se.stamp, nullptr, pr, stop, threads);
            b.set_last_version(nullptr, {});
            if (!r) {
                PACKER_TRY_STATUS(fallback_to_old_entry(p, r.error()));
                continue;
            }
            er.outcome = *r;
            PACKER_TRY_STATUS(encode_alts_for(p, er.alt_streams, er.alt_bytes));
            er.ok = true;
        } else {
            b.set_last_version(nullptr, versions_of[p]);
            auto r =
                copy_stream_reencode(*reader, pe.old_stream, pe.old_size, pe.old_digest, b, shared, similar,
                                     out_idx, pe.display_path, o.profile, false, pr, stop, threads);
            b.set_last_version(nullptr, {});
            if (!r) {
                w.abandon();
                return std::unexpected(failed(damaged_archive_error(r.error())));
            }
            er.outcome = *r;
            er.outcome.origin = pe.old_origin;
            PACKER_TRY_STATUS(encode_alts_for(p, er.alt_streams, er.alt_bytes));
            er.ok = true;
        }
    }

    // Build final index entries in pre-order (and encode any remaining non-kept alt streams).
    std::vector<std::uint64_t> plan_to_final_ref(plan.size(), 0); // 1-based entry index; 0 = skipped
    for (std::size_t p = 0; p < plan.size(); ++p) {
        pr.pause_point(stop);
        (void)check_hard_limit();
        if (stop.stop_requested()) {
            w.abandon();
            return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
        }
        PlannedEntry& pe = plan[p];
        Entry e = pe.entry;
        if (pe.parent_plan_idx != std::numeric_limits<std::size_t>::max()) {
            e.parent = plan_to_final_ref[pe.parent_plan_idx];
            if (e.parent == 0)
                continue;
        } else {
            e.parent = 0;
        }

        if (pe.source == ContentSource::keep_old_stream) {
            e.type = EntryType::file;
            e.size = pe.old_size;
            e.stream = stream_map[static_cast<std::size_t>(pe.old_stream)];
            e.digest = pe.old_digest;
            e.meta.content_origin = pe.old_origin;
            std::uint64_t alt_bytes = 0;
            PACKER_TRY_STATUS(encode_alts_for(p, e.meta.alt_streams, alt_bytes));
            rep.input_bytes += (e.meta.content_origin ? e.meta.content_origin->size : e.size) + alt_bytes;
            if (e.meta.content_origin)
                ++rep.reencoded_files;
            ++rep.files;
        } else if (pe.source == ContentSource::encode_disk_file ||
                   pe.source == ContentSource::reencode_old_stream) {
            EncodedResult& er = encoded[p];
            if (!er.ok)
                continue;
            if (er.kept_old_fallback)
                e = pe.entry;
            e.parent = pe.parent_plan_idx != std::numeric_limits<std::size_t>::max()
                           ? plan_to_final_ref[pe.parent_plan_idx]
                           : 0;
            e.type = EntryType::file;
            e.size = er.outcome.size;
            e.stream = er.outcome.stream;
            e.digest = er.outcome.digest;
            e.meta.content_origin = er.outcome.origin;
            e.meta.alt_streams = std::move(er.alt_streams);
            rep.input_bytes += (e.meta.content_origin ? e.meta.content_origin->size : e.size) + er.alt_bytes;
            if (e.meta.content_origin)
                ++rep.reencoded_files;
            ++rep.files;
        } else if (pe.source == ContentSource::hardlink_to_plan) {
            const std::uint64_t target_ref = plan_to_final_ref[pe.hardlink_plan_idx];
            if (target_ref != 0) {
                bool preserved_old = false;
                if (pe.scan_idx) {
                    const fs::ScanEntry& se = scan.entries[*pe.scan_idx];
                    std::optional<Error> hl_err;
                    auto f = fs::InputFile::open_source(se.source);
                    if (!f) {
                        hl_err = f.error();
                    } else {
                        auto st = f->stamp();
                        if (!st || (se.stamp && !st->same_identity(*se.stamp)))
                            hl_err = Error{ErrorCode::changed_during_read,
                                           "source file identity changed since scanning"};
                    }
                    if (hl_err) {
                        PACKER_TRY_STATUS(fallback_to_old_entry(p, *hl_err));
                        if (!encoded[p].ok)
                            continue;
                        e = pe.entry;
                        e.parent = pe.parent_plan_idx != std::numeric_limits<std::size_t>::max()
                                       ? plan_to_final_ref[pe.parent_plan_idx]
                                       : 0;
                        e.size = encoded[p].outcome.size;
                        e.stream = encoded[p].outcome.stream;
                        e.digest = encoded[p].outcome.digest;
                        e.meta.content_origin = encoded[p].outcome.origin;
                        e.meta.alt_streams = std::move(encoded[p].alt_streams);
                        rep.input_bytes += (e.meta.content_origin ? e.meta.content_origin->size : e.size) +
                                           encoded[p].alt_bytes;
                        if (e.meta.content_origin)
                            ++rep.reencoded_files;
                        ++rep.files;
                        preserved_old = true;
                    }
                }
                if (!preserved_old) {
                    e.type = EntryType::hardlink;
                    e.hardlink_target = target_ref - 1;
                    e.size = 0;
                    ++rep.hardlinks;
                }
            } else if (pe.scan_idx) {
                // Canonical hardlink target was skipped; fall back to reading this link directly.
                const fs::ScanEntry& se = scan.entries[*pe.scan_idx];
                auto r = read_stream_into(b, shared, similar, out_idx, se.source, pe.display_path, o.profile,
                                          false, o.profile.optimization.fidelity == config::Fidelity::content,
                                          se.stamp, nullptr, pr, stop, threads);
                if (!r) {
                    PACKER_TRY_STATUS(fallback_to_old_entry(p, r.error()));
                    if (!encoded[p].ok)
                        continue;
                    e = pe.entry;
                    e.parent = pe.parent_plan_idx != std::numeric_limits<std::size_t>::max()
                                   ? plan_to_final_ref[pe.parent_plan_idx]
                                   : 0;
                    e.size = encoded[p].outcome.size;
                    e.stream = encoded[p].outcome.stream;
                    e.digest = encoded[p].outcome.digest;
                    e.meta.content_origin = encoded[p].outcome.origin;
                    e.meta.alt_streams = std::move(encoded[p].alt_streams);
                    rep.input_bytes +=
                        (e.meta.content_origin ? e.meta.content_origin->size : e.size) + encoded[p].alt_bytes;
                    ++rep.files;
                } else {
                    e.type = EntryType::file;
                    e.hardlink_target = 0;
                    e.size = r->size;
                    e.stream = r->stream;
                    e.digest = r->digest;
                    e.meta.content_origin = r->origin;
                    std::uint64_t alt_bytes = 0;
                    PACKER_TRY_STATUS(encode_alts_for(p, e.meta.alt_streams, alt_bytes));
                    rep.input_bytes +=
                        (e.meta.content_origin ? e.meta.content_origin->size : e.size) + alt_bytes;
                    if (e.meta.content_origin)
                        ++rep.reencoded_files;
                    ++rep.files;
                }
            } else {
                continue;
            }
        } else {
            std::uint64_t alt_bytes = 0;
            PACKER_TRY_STATUS(encode_alts_for(p, e.meta.alt_streams, alt_bytes));
            rep.input_bytes += alt_bytes;
            if (e.type == EntryType::directory)
                ++rep.directories;
            else if (e.type == EntryType::symlink)
                ++rep.links;
            else if (e.type == EntryType::special)
                ++rep.specials;
        }
        out_idx.entries.push_back(std::move(e));
        plan_to_final_ref[p] = out_idx.entries.size();
        ++pr.done_items;
    }

    auto fin = b.finish();
    if (!fin) {
        w.abandon();
        return std::unexpected(failed(fin.error()));
    }
    drop_unread(out_idx);
    std::vector<std::vector<std::pair<std::uint64_t, std::uint64_t>>> read_ranges(
        static_cast<std::size_t>(kept_block_count));
    for (const auto& c : out_idx.chunks)
        if (c.block < kept_block_count && c.length > 0)
            read_ranges[static_cast<std::size_t>(c.block)].emplace_back(c.offset, c.offset + c.length);
    rep.dead_bytes_kept = rep.raw_bytes_kept;
    for (auto& r : read_ranges)
        rep.dead_bytes_kept -= interval_union_bytes(r);
    for (auto& n : b.notes)
        rep.issues.push_back({fs::os::display(o.archive), n, false});
    detail::append_skip_summaries(o.archive, b, rep.issues);
    rep.skipped_candidates = std::move(b.skipped_candidates);
    if (soft_deadline_passed(cfg))
        rep.notes.push_back(
            std::format("soft time budget: 80% of {} s passed during compression; later blocks "
                        "evaluated fewer candidates",
                        opt.time_budget_seconds));

    pr.phase = JobPhase::writing;
    if (stop.stop_requested()) {
        w.abandon();
        return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
    }

    const auto finish_start = std::chrono::steady_clock::now();
    double verify_seconds = 0.0;
    auto size = w.finish([&](std::uint64_t archive_size, const stdfs::path& temp_path) -> Status {
        if (bb.temp_limit && archive_size > bb.temp_limit)
            return make_error(
                ErrorCode::limit_exceeded,
                std::format("the archive needs {} bytes, above the {} MiB temporary storage limit; "
                            "archive was not replaced",
                            archive_size, bb.temp_limit >> 20));
        if (opt.target_archive_ratio && !opt.target_is_best_effort && rep.input_bytes &&
            static_cast<double>(archive_size) >
                *opt.target_archive_ratio * static_cast<double>(rep.input_bytes))
            return make_error(
                ErrorCode::limit_exceeded,
                std::format("the archive would be {} bytes (ratio {:.3f}), above the required target "
                            "ratio {:.3f}; archive was not replaced",
                            archive_size,
                            static_cast<double>(archive_size) / static_cast<double>(rep.input_bytes),
                            *opt.target_archive_ratio));
        watchdog = {};

        // Always verify the written temporary archive in full before replacing the old one.
        pr.phase = JobPhase::verifying;
        const auto verify_start = std::chrono::steady_clock::now();
        Progress vp;
        vp.pause_from = &pr;
        VerifyOptions vo;
        vo.threads = threads;
        vo.limits = o.limits;
        if (wo.encryption)
            vo.password = [&] { return SecretBytes::copy(wo.encryption->password); };
        if (bb.capped_budget)
            vo.decode_ahead_bytes = std::min(vo.decode_ahead_bytes, bb.inflight_budget);
        else if (o.profile.resources.max_memory_mib)
            vo.decode_ahead_bytes =
                std::min(vo.decode_ahead_bytes, std::uint64_t{o.profile.resources.max_memory_mib} << 20);
        auto vr = verify_archive(temp_path, vo, vp, external_stop);
        verify_seconds = seconds_since(verify_start);
        pr.add_stage_time("verify", verify_seconds);
        if (!vr)
            return std::unexpected(vr.error());
        if (!vr->ok() || !vr->recovery_warning.empty()) {
            std::string why = vr->recovery_warning.empty() ? "" : "\n  " + vr->recovery_warning;
            for (const auto& prob : vr->problems)
                why += "\n  " + prob.path + ": " + prob.message;
            return make_error(ErrorCode::verification_failed,
                              "the updated archive failed post-write verification:" + why);
        }
        rep.post_write_verified = true;

        // Verify the old archive did not change while updating, then close it
        // before commit() renames over it (required on Windows).
        PACKER_TRY_ASSIGN(const fs::FileStamp open_now, reader->file_stamp());
        if (!open_now.same_identity(initial_stamp) || open_now.size != initial_stamp.size ||
            open_now.mtime_ns != initial_stamp.mtime_ns)
            return make_error(ErrorCode::changed_during_read,
                              "the archive changed while it was being updated; nothing was replaced");
        {
            PACKER_TRY_ASSIGN(const fs::InputFile probe_old, fs::InputFile::open(o.archive));
            PACKER_TRY_ASSIGN(const fs::FileStamp path_now, probe_old.stamp());
            if (!path_now.same_identity(initial_stamp) || path_now.size != initial_stamp.size ||
                path_now.mtime_ns != initial_stamp.mtime_ns)
                return make_error(
                    ErrorCode::changed_during_read,
                    "the archive was replaced while it was being updated; nothing was replaced");
        }
        reader.reset();
        return {};
    });
    watchdog = {};
    if (!size) {
        w.abandon();
        return std::unexpected(failed(size.error()));
    }
    pr.add_stage_time("index and finish", std::max(0.0, seconds_since(finish_start) - verify_seconds));
    pr.temp_bytes = 0;

    rep.written = true;
    rep.archive_bytes = *size;
    rep.encryption_overhead_bytes = w.encryption_overhead();
    rep.recovery_bytes = w.recovery_bytes();
    rep.blocks_encoded = b.blocks;
    rep.blocks = rep.blocks_copied + rep.blocks_encoded;
    rep.stored_blocks = copied_stored_blocks + b.stored_blocks;
    for (const auto& [m, n] : b.methods)
        copied_methods[m] += n;
    for (const auto& [m, n] : copied_methods)
        rep.methods.push_back(std::format("{} x{}", m, n));
    rep.decisions = std::move(b.decisions);
    rep.transforms = std::move(b.transforms);
    if (bb.dedup.enabled) {
        rep.dedup.strategy = std::string(chunking_name(bb.dedup.chunking));
        if (bb.dedup.chunked())
            rep.dedup.strategy += std::format(", {} KiB average", bb.dedup.sizes.avg >> 10);
        rep.dedup.strategy += std::format(", {} scope", scope_name(bb.dedup.scope));
        if (bb.dedup.chunked() && bb.dedup.codec_reach)
            rep.dedup.strategy += std::format(", repeats within {} KiB of a block left to its codec",
                                              bb.dedup.codec_reach >> 10);
    }
    rep.dedup.duplicate_chunks = b.duplicate_chunks;
    rep.dedup.duplicate_chunk_bytes = b.duplicate_chunk_bytes;
    rep.dedup.shared_streams = shared.shared;
    rep.dedup.shared_stream_bytes = shared.shared_bytes;
    rep.dedup.index_full = b.dedup_index_full;
    rep.dictionaries = {b.dictionaries_trained, b.dictionaries, b.dictionary_bytes, b.dictionary_blocks,
                        std::move(b.dictionary_notes)};
    rep.deltas = {b.similar_streams, b.delta_blocks, b.delta_bytes, b.delta_reading_base, {}};
    if (b.dedup_index_full)
        rep.notes.push_back(
            "deduplication: the chunk digest index reached its share of resources.max_memory_mib; "
            "later chunks were stored without being indexed");
    if (rep.target_ratio && rep.input_bytes)
        rep.target_met =
            static_cast<double>(*size) <= *rep.target_ratio * static_cast<double>(rep.input_bytes);
    pr.output_bytes = *size;
    rep.seconds = pr.elapsed_seconds();
    pr.phase = JobPhase::finished;
    return rep;
}

} // namespace packer::engine
