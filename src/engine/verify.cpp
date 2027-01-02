#include "engine/verify.hpp"

#include "archive/recovery.hpp"
#include "core/unicode.hpp"
#include "engine/content_map.hpp"
#include "engine/decode_times.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <thread>

namespace packer::engine {

std::string entry_display_path(const archive::Index& x, std::uint64_t i) {
    std::vector<std::string_view> parts;
    std::uint64_t cur = i + 1;
    std::size_t guard = 0;
    while (cur != 0 && cur <= x.entries.size() && guard++ < archive::limits::max_path_depth + 1) {
        const auto& e = x.entries[static_cast<std::size_t>(cur - 1)];
        parts.push_back(e.name);
        cur = e.parent;
    }
    std::string s;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!s.empty())
            s += '/';
        s += unicode::to_display_utf8(*it);
    }
    return s;
}

namespace {

// What is wrong with the recovery record, compared with its own checksums;
// empty when nothing is. The rest of the archive is not read for it.
Result<std::string> check_recovery_record(const std::filesystem::path& path, std::uint64_t archive_size,
                                          unsigned threads, Progress& pr, const std::stop_token& stop) {
    using namespace archive;
    const RecoveryStep step = [&](std::uint64_t) -> Status {
        pr.pause_point(stop);
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        return {};
    };
    PACKER_TRY_ASSIGN(const fs::InputFile file, fs::InputFile::open(path));
    PACKER_TRY_ASSIGN(const std::optional<RecoveryRecord> record,
                      find_recovery_record(file, archive_size, step));
    if (!record)
        return std::string("the recovery record is damaged beyond use; the archive cannot be repaired");
    std::uint64_t damaged = 0;
    for (std::size_t g = 0; g < record->layout.segments.size(); ++g) {
        PACKER_TRY_ASSIGN(const SegmentState s, examine_segment(file, *record, g, false, threads, step));
        damaged += s.lost() + s.lost_controls;
    }
    if (damaged == 0)
        return std::string();
    return std::format("{} sectors of the recovery record are damaged; 'repair' writes a whole one", damaged);
}

} // namespace

Result<VerifyReport> verify_archive(const std::filesystem::path& path, const VerifyOptions& o, Progress& pr,
                                    std::stop_token stop) {
    using namespace archive;
    VerifyReport rep;
    pr.reset(JobPhase::verifying);
    PACKER_TRY_ASSIGN(ArchiveReader r, ArchiveReader::open(path, o.limits, o.password));
    rep.index_warning = r.index_warning();
    if (auto copy = r.check_index_copy(); !copy)
        rep.index_warning = copy.error().message;
    const unsigned threads = o.threads ? o.threads : std::max(1u, std::thread::hardware_concurrency());
    if (r.header().optional_features & optional_feature::recovery_record) {
        PACKER_TRY_ASSIGN(rep.recovery_warning,
                          check_recovery_record(path, r.archive_size(), threads, pr, stop));
    }
    const Index& x = r.index();
    rep.missing_methods = r.missing_methods();
    if (!rep.missing_methods.empty()) {
        // Report every missing capability before decoding anything.
        for (const auto& m : rep.missing_methods) {
            const auto* e = Registry::instance().find(m.id);
            rep.problems.push_back(
                {std::format("method {} v{}", e ? std::string(e->info.key) : std::format("{:#06x}", m.id),
                             m.version),
                 e && e->availability != Availability::available ? std::string(e->unavailable_reason)
                                                                 : "not available in this build",
                 true});
        }
        pr.phase = JobPhase::failed;
        return rep;
    }
    if (o.structure_only) {
        pr.total_items = x.blocks.size();
        std::vector<std::uint64_t> damaged;
        for (std::uint64_t b = 0; b < x.blocks.size(); ++b) {
            pr.pause_point(stop);
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const auto t0 = std::chrono::steady_clock::now();
            if (auto s = r.check_block_payload(b); !s) {
                if (s.error().code == ErrorCode::out_of_memory)
                    return std::unexpected(s.error());
                rep.problems.push_back({std::format("block {}", b), s.error().message, false});
                damaged.push_back(b);
            }
            pr.add_stage_time("check block checksums", seconds_since(t0));
            ++rep.blocks_checked;
            pr.done_items = b + 1;
        }
        // Corruption diagnostics: the entries whose content the damaged
        // blocks hold, directly or through blocks that read them.
        if (!damaged.empty()) {
            const ContentMap map(x);
            const auto hit = map.affected_entries(damaged);
            std::string blocks;
            for (const auto b : damaged)
                blocks += (blocks.empty() ? "" : ", ") + std::to_string(b);
            for (std::size_t k = 0; k < hit.size() && k < kMaxAffectedListed; ++k)
                rep.problems.push_back(
                    {entry_display_path(x, hit[k]),
                     std::format("content unreadable: stored in or read through damaged block{} {}",
                                 damaged.size() == 1 ? "" : "s", blocks),
                     false});
            if (hit.size() > kMaxAffectedListed)
                rep.problems.push_back({std::format("{} more entries", hit.size() - kMaxAffectedListed),
                                        "content unreadable: stored in or read through the damaged blocks",
                                        false});
            rep.affected_entries = hit.size();
        }
        rep.seconds = pr.elapsed_seconds();
        pr.phase = rep.ok() ? JobPhase::finished : JobPhase::failed;
        return rep;
    }
    std::uint64_t total = 0;
    for (const auto& e : x.entries) {
        if (e.type == EntryType::file)
            total += e.size;
        for (const auto& a : e.meta.alt_streams)
            total += a.size;
    }
    pr.total_bytes = total;
    pr.total_items = x.entries.size();
    const auto stream_pos = archive::stream_positions(x);
    auto entry_pos = [&](std::size_t idx) -> std::pair<std::uint64_t, std::uint64_t> {
        const Entry& e = x.entries[idx];
        if (e.type == EntryType::file)
            return stream_pos[static_cast<std::size_t>(e.stream)];
        if (!e.meta.alt_streams.empty())
            return stream_pos[static_cast<std::size_t>(e.meta.alt_streams[0].stream)];
        return {0, 0};
    };
    std::vector<std::size_t> order(x.entries.size());
    for (std::size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const auto pa = entry_pos(a), pb = entry_pos(b);
        return pa != pb ? pa < pb : a < b;
    });
    std::vector<std::uint64_t> streams;
    std::vector<std::size_t> entry_step_start(order.size(), 0);
    for (std::size_t k = 0; k < order.size(); ++k) {
        entry_step_start[k] = streams.size();
        const Entry& e = x.entries[order[k]];
        if (e.type == EntryType::file)
            streams.push_back(e.stream);
        for (const auto& a : e.meta.alt_streams)
            streams.push_back(a.stream);
    }
    r.plan_streams(streams);
    watch_decoding(r, r.blocks_read(streams), threads, pr.meter());
    if (threads > 1) {
        r.decode_ahead(r.read_order(streams), threads, o.decode_ahead_bytes, stop);
        r.prefetch_derived(streams, threads, ArchiveReader::rebuild_ahead(o.decode_ahead_bytes), stop);
    }
    auto check_stream = [&](std::uint64_t entry, std::uint64_t stream, std::uint64_t size,
                            const Digest256& digest, const std::string& what) -> Status {
        Blake3 h;
        std::uint64_t n = 0;
        auto s = r.read_stream(
            stream,
            [&](ByteSpan b) -> Status {
                pr.pause_point(stop);
                h.update(b);
                n += b.size();
                pr.done_bytes += b.size();
                rep.bytes_checked += b.size();
                return {};
            },
            stop);
        if (!s) {
            // Running out of memory leaves the content unchecked, not damaged.
            if (s.error().code == ErrorCode::cancelled || s.error().code == ErrorCode::out_of_memory)
                return s;
            rep.problems.push_back({entry_display_path(x, entry) + what, s.error().message, false});
            return {};
        }
        if (n != size || h.finalize() != digest)
            rep.problems.push_back({entry_display_path(x, entry) + what, "content digest mismatch", false});
        return {};
    };
    std::uint64_t done = 0;
    for (std::size_t k = 0; k < order.size(); ++k) {
        const std::size_t idx = order[k];
        const auto i = static_cast<std::uint64_t>(idx);
        pr.pause_point(stop);
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const Entry& e = x.entries[idx];
        pr.set_item(entry_display_path(x, i));
        const double at = pr.elapsed_seconds(); // without time paused
        std::size_t step = entry_step_start[k];
        if (e.type == EntryType::file) {
            r.set_stream_step(step++);
            PACKER_TRY_STATUS(check_stream(i, e.stream, e.size, e.digest, ""));
        }
        for (const auto& a : e.meta.alt_streams) {
            r.set_stream_step(step++);
            PACKER_TRY_STATUS(
                check_stream(i, a.stream, a.size, a.digest, ":" + unicode::to_display_utf8(a.name)));
        }
        pr.add_stage_time("decode and check", pr.elapsed_seconds() - at);
        ++rep.entries_checked;
        pr.done_items = ++done;
    }
    rep.blocks_checked = x.blocks.size();
    rep.blocks_decoded = r.blocks_decoded();
    rep.seconds = pr.elapsed_seconds();
    pr.phase = rep.ok() ? JobPhase::finished : JobPhase::failed;
    return rep;
}

} // namespace packer::engine
