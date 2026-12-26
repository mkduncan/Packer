#include "engine/extract.hpp"

#include "archive/pipeline.hpp"
#include "core/async.hpp"
#include "core/hash.hpp"
#include "core/system_info.hpp"
#include "core/unicode.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "filesystem/os.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace packer::engine {
namespace {

std::atomic<bool> g_before_commit_enabled{false};
std::mutex g_before_commit_mutex;
testing::BeforeCommitHook& before_commit_hook() {
    static testing::BeforeCommitHook hook;
    return hook;
}

void invoke_before_commit(const std::filesystem::path& destination, const std::stop_token& stop) {
    if (!g_before_commit_enabled.load(std::memory_order_acquire))
        return;
    testing::BeforeCommitHook copy;
    {
        std::lock_guard lock(g_before_commit_mutex);
        copy = before_commit_hook();
    }
    if (copy)
        copy(destination, stop);
}

std::atomic<std::uint64_t> g_small_queue_peak_bytes{0};
std::atomic<std::size_t> g_small_queue_peak_files{0};
std::atomic<unsigned> g_small_write_delay_ms{0};

using archive::Entry;
using archive::EntryType;
using Native = std::filesystem::path::string_type;
constexpr std::size_t kWriteRun = 4u << 20;
constexpr std::uint64_t kSmallPoolMaxFile = 1u << 20;
constexpr std::size_t kSmallPoolMinFiles = 20;
constexpr std::size_t kSmallPoolMaxPending = 64;
constexpr std::uint64_t kSmallPoolMaxBytes = 4u << 20;
constexpr const char* kIsTheArchive = "this name belongs to the archive that is being read; not overwritten";

struct SmallFileTask {
    std::size_t seq = 0;
    std::size_t entry_idx = 0;
    std::uint64_t parent_id = 0;
    std::filesystem::path dest;
    std::uint64_t expected_size = 0;
    Digest256 expected_digest{};
    Bytes data;
    const archive::Metadata* meta = nullptr;
    const fs::RestorePolicy* meta_policy = nullptr;
    const fs::FileStamp* archive = nullptr;
    ExistingPolicy existing = ExistingPolicy::fail;
    bool durable = false;
    bool allow_replace = false;
    bool parent_fresh = false;
    bool parent_uncompressed = true;
};

struct SmallFileOutcome {
    enum class Kind : std::uint8_t { ok, failed, skipped, cancelled, needs_sync, aborted };
    Kind kind = Kind::ok;
    bool digest_failure = false;
    bool resource_failure = false;
    bool committed = false;
    std::uint64_t bytes = 0;
    double write_seconds = 0.0;
    double meta_seconds = 0.0;
    std::string message;
    const char* fallback_message = nullptr;
    std::vector<std::string> meta_warnings;
};

void set_worker_message_noexcept(SmallFileOutcome& o, const char* msg, const char* fallback) noexcept {
    try {
        o.message = (msg && *msg) ? msg : fallback;
    } catch (const std::bad_alloc&) {
        o.resource_failure = true;
        o.fallback_message = fallback;
    } catch (...) {
        o.fallback_message = fallback;
    }
}

SmallFileOutcome run_small_file(const SmallFileTask& t, const std::stop_token& stop) {
    SmallFileOutcome o;
    bool replace = false;
    auto check_dest = [&]() -> bool {
        const fs::PathKind pk = fs::probe(t.dest);
        if (pk == fs::PathKind::directory) {
            o.kind = SmallFileOutcome::Kind::failed;
            o.message = "a directory with this name already exists in the destination";
            return false;
        }
        if (pk != fs::PathKind::none) {
            switch (t.existing) {
            case ExistingPolicy::fail:
                o.kind = SmallFileOutcome::Kind::failed;
                o.message = "already exists in the destination (choose skip or overwrite)";
                return false;
            case ExistingPolicy::skip:
                o.kind = SmallFileOutcome::Kind::skipped;
                o.message = "already exists; skipped (existing-file policy: skip)";
                return false;
            case ExistingPolicy::overwrite:
            case ExistingPolicy::resume:
                if (!t.allow_replace) {
                    o.kind = SmallFileOutcome::Kind::needs_sync;
                    return false;
                }
                if (fs::is_same_file(t.dest, *t.archive)) {
                    o.kind = SmallFileOutcome::Kind::failed;
                    o.message = kIsTheArchive;
                    return false;
                }
                replace = true;
                break;
            }
        }
        return true;
    };
    // Skip the upfront probe when this run just created an empty parent directory;
    // commit(false) still refuses to overwrite if a concurrent writer created `dest`.
    if (!t.parent_fresh && !check_dest())
        return o;
    Blake3 h;
    if (!t.data.empty())
        h.update(t.data);
    if (t.data.size() != t.expected_size || h.finalize() != t.expected_digest) {
        o.kind = SmallFileOutcome::Kind::failed;
        o.digest_failure = true;
        o.message = "decoded content does not match the recorded digest; output removed";
        return o;
    }
    if (stop.stop_requested()) {
        o.kind = SmallFileOutcome::Kind::cancelled;
        return o;
    }
    const auto wt0 = std::chrono::steady_clock::now();
    auto out = fs::OutputFile::create_temp_for(t.dest);
    if (!out) {
        o.kind = SmallFileOutcome::Kind::failed;
        o.resource_failure = out.error().code == ErrorCode::out_of_memory;
        o.message = out.error().message;
        return o;
    }
    if (!t.data.empty()) {
        if (auto ws = out->write_at(0, t.data); !ws) {
            out->discard();
            o.kind = SmallFileOutcome::Kind::failed;
            o.digest_failure =
                ws.error().code == ErrorCode::verification_failed || ws.error().code == ErrorCode::corrupt;
            o.resource_failure = ws.error().code == ErrorCode::out_of_memory;
            o.message = ws.error().message;
            return o;
        }
    }
    invoke_before_commit(t.dest, stop);
    if (stop.stop_requested()) {
        out->discard();
        o.kind = SmallFileOutcome::Kind::cancelled;
        return o;
    }
    if (auto cs = out->commit_with_metadata(replace, t.durable, *t.meta, *t.meta_policy,
                                            t.parent_uncompressed, o.meta_warnings);
        !cs) {
        if (t.parent_fresh) {
            if (!check_dest())
                return o;
            if (replace) {
                o.kind = SmallFileOutcome::Kind::needs_sync;
                return o;
            }
        }
        o.kind = SmallFileOutcome::Kind::failed;
        o.resource_failure = cs.error().code == ErrorCode::out_of_memory;
        o.message = cs.error().message;
        return o;
    }
    o.write_seconds = seconds_since(wt0);
    o.committed = true;
    o.bytes = t.data.size();
    return o;
}

// Bounded pool for small regular file verification, write, close, rename, and
// metadata restoration. Callers drain slots in strict submission order so
// reporting and stop-on-first-error semantics remain identical to single-thread.
class SmallFilePool {
public:
    struct Slot {
        SmallFileTask task;
        SmallFileOutcome outcome;
        bool done = false;
        std::atomic<bool> ready{false};
    };

    SmallFilePool(unsigned nworkers, bool stop_on_error, std::uint64_t max_bytes, std::stop_token stop)
        : stop_on_error_(stop_on_error), max_bytes_(max_bytes), stop_(std::move(stop)) {
        try {
            busy_parents_.reserve(nworkers);
            workers_.reserve(nworkers);
        } catch (const std::bad_alloc&) {
            return;
        }
        for (unsigned w = 0; w < nworkers; ++w) {
            try {
                workers_.push_back(start_thread([this] { worker_loop(); }));
            } catch (const std::system_error&) {
                break;
            } catch (const std::bad_alloc&) {
                break;
            }
        }
    }

    ~SmallFilePool() {
        {
            std::lock_guard lock(mu_);
            closing_ = true;
        }
        cv_work_.notify_all();
        for (auto& t : workers_)
            if (t.joinable())
                t.join();
        g_small_queue_peak_bytes.store(peak_bytes_, std::memory_order_relaxed);
        g_small_queue_peak_files.store(peak_files_, std::memory_order_relaxed);
    }

    SmallFilePool(const SmallFilePool&) = delete;
    SmallFilePool& operator=(const SmallFilePool&) = delete;

    [[nodiscard]] bool active() const noexcept { return !workers_.empty(); }
    [[nodiscard]] bool has_failure() const noexcept {
        return earliest_fail_.load(std::memory_order_acquire) != std::numeric_limits<std::size_t>::max();
    }

    bool can_submit_without_blocking(std::uint64_t bytes) const noexcept {
        return held_files_ < kSmallPoolMaxPending &&
               (held_files_ == 0 || queued_bytes_.load(std::memory_order_relaxed) + bytes <= max_bytes_);
    }

    std::shared_ptr<Slot> submit(SmallFileTask task) {
        auto slot = std::make_shared<Slot>();
        const std::uint64_t sz = task.data.size();
        slot->task = std::move(task);
        peak_bytes_ = std::max(peak_bytes_, queued_bytes_.fetch_add(sz, std::memory_order_relaxed) + sz);
        peak_files_ = std::max(peak_files_, ++held_files_);
        {
            std::lock_guard lock(mu_);
            queue_.push_back(slot);
        }
        cv_work_.notify_one();
        return slot;
    }

    void wait_slot(const std::shared_ptr<Slot>& slot) {
        std::unique_lock lock(mu_);
        if (slot->done)
            return;
        ++waiters_;
        cv_done_.wait(lock, [&] { return slot->done; });
        --waiters_;
    }

    // The caller has taken over the result of a file of `sz` bytes.
    void release(std::uint64_t sz) noexcept {
        queued_bytes_.fetch_sub(sz, std::memory_order_relaxed);
        --held_files_;
    }

    void note_fail(std::size_t seq) noexcept {
        if (!stop_on_error_)
            return;
        std::size_t cur = earliest_fail_.load(std::memory_order_relaxed);
        while (seq < cur && !earliest_fail_.compare_exchange_weak(cur, seq, std::memory_order_release,
                                                                  std::memory_order_relaxed)) {
        }
    }

private:
    void worker_loop() {
        for (;;) {
            std::shared_ptr<Slot> slot;
            std::uint64_t pid = 0;
            {
                std::unique_lock lock(mu_);
                cv_work_.wait(lock, [&] { return closing_ || !queue_.empty(); });
                if (queue_.empty())
                    return;
                // Prefer a task whose parent directory is not already active on
                // another worker to avoid NTFS directory-lock contention.
                std::size_t pick = 0;
                const std::size_t scan = std::min<std::size_t>(queue_.size(), 64);
                if (!busy_parents_.empty() && scan > 1) {
                    for (std::size_t k = 0; k < scan; ++k) {
                        const std::uint64_t cand = queue_[k]->task.parent_id;
                        if (std::find(busy_parents_.begin(), busy_parents_.end(), cand) ==
                            busy_parents_.end()) {
                            pick = k;
                            break;
                        }
                    }
                }
                if (pick == 0) {
                    slot = std::move(queue_.front());
                    queue_.pop_front();
                } else {
                    slot = std::move(queue_[pick]);
                    queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(pick));
                }
                pid = slot->task.parent_id;
                busy_parents_.push_back(pid);
            }
            if (stop_on_error_ && slot->task.seq >= earliest_fail_.load(std::memory_order_acquire)) {
                slot->outcome.kind = SmallFileOutcome::Kind::aborted;
            } else {
                if (const unsigned ms = g_small_write_delay_ms.load(std::memory_order_relaxed))
                    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                try {
                    slot->outcome = run_small_file(slot->task, stop_);
                } catch (const std::bad_alloc&) {
                    slot->outcome = SmallFileOutcome{};
                    slot->outcome.kind = SmallFileOutcome::Kind::failed;
                    slot->outcome.resource_failure = true;
                    slot->outcome.fallback_message = "out of memory";
                } catch (const std::exception& ex) {
                    slot->outcome = SmallFileOutcome{};
                    slot->outcome.kind = SmallFileOutcome::Kind::failed;
                    set_worker_message_noexcept(slot->outcome, ex.what(), "extraction worker error");
                } catch (...) {
                    slot->outcome = SmallFileOutcome{};
                    slot->outcome.kind = SmallFileOutcome::Kind::failed;
                    slot->outcome.fallback_message = "unexpected error in extraction worker";
                }
                if (slot->outcome.kind == SmallFileOutcome::Kind::failed ||
                    slot->outcome.kind == SmallFileOutcome::Kind::cancelled)
                    note_fail(slot->task.seq);
            }
            if (slot->outcome.kind != SmallFileOutcome::Kind::needs_sync)
                Bytes{}.swap(slot->task.data);
            bool notify = false;
            {
                std::lock_guard lock(mu_);
                if (auto it = std::find(busy_parents_.begin(), busy_parents_.end(), pid);
                    it != busy_parents_.end())
                    busy_parents_.erase(it);
                slot->done = true;
                slot->ready.store(true, std::memory_order_release);
                notify = waiters_ > 0;
            }
            if (notify)
                cv_done_.notify_all();
        }
    }

    bool stop_on_error_ = true;
    std::uint64_t max_bytes_ = kSmallPoolMaxBytes;
    std::stop_token stop_;
    std::atomic<std::size_t> earliest_fail_{std::numeric_limits<std::size_t>::max()};
    std::atomic<std::uint64_t> queued_bytes_{0};
    // Submitted and not yet released. Only the submitting thread uses these.
    std::size_t held_files_ = 0;
    std::size_t peak_files_ = 0;
    std::uint64_t peak_bytes_ = 0;
    std::mutex mu_;
    std::condition_variable cv_work_;
    std::condition_variable cv_done_;
    std::deque<std::shared_ptr<Slot>> queue_;
    std::vector<std::uint64_t> busy_parents_;
    std::size_t waiters_ = 0;
    bool closing_ = false;
    std::vector<std::thread> workers_;
};

// True when `path` holds exactly `size` bytes whose BLAKE3 digest is `digest`.
bool same_content(const std::filesystem::path& path, std::uint64_t size, const Digest256& digest,
                  const std::stop_token& stop) {
    auto f = fs::InputFile::open(path);
    if (!f)
        return false;
    auto st = f->stamp();
    if (!st || st->size != size)
        return false;
    Blake3 h;
    Bytes buf(static_cast<std::size_t>(std::min<std::uint64_t>(size, kWriteRun)));
    for (std::uint64_t at = 0; at < size;) {
        if (stop.stop_requested())
            return false;
        auto n = f->read_at(at, buf);
        if (!n || *n == 0)
            return false;
        h.update(ByteSpan(buf.data(), *n));
        at += *n;
    }
    return h.finalize() == digest;
}

// ---- destination names -----------------------------------------------------

// Rewrites a name component so the destination can hold it.
std::string sanitize_component(std::string n) {
    if (n.empty())
        return "_";
    if (n == ".")
        return "_";
    if (n == "..")
        return "__";
    for (auto& c : n) {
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
        // Reserved device name: suffix the base name ("CON.txt" -> "CON_.txt").
        const auto dot = n.find('.');
        n.insert(dot == std::string::npos ? n.size() : dot, "_");
    }
#endif
    return n;
}

Native to_native(std::string_view wtf8) {
#if defined(_WIN32)
    return unicode::wtf8_to_wide(wtf8);
#else
    return Native(wtf8);
#endif
}

// Key under which the destination file system considers two names equal.
Native collision_key(const Native& n) {
#if defined(_WIN32)
    if (n.empty())
        return n;
    Native out(n.size(), L'\0');
    const int got =
        LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, n.data(), static_cast<int>(n.size()),
                      out.data(), static_cast<int>(out.size()), nullptr, nullptr, 0);
    if (got <= 0)
        return n;
    out.resize(static_cast<std::size_t>(got));
    return out;
#elif defined(__APPLE__)
    Native out = n;
    for (auto& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
#else
    return n;
#endif
}

std::string with_counter(const std::string& name, unsigned n, bool is_dir) {
    const auto dot = is_dir ? std::string::npos : name.rfind('.');
    const std::string suffix = " (" + std::to_string(n) + ")";
    if (dot == std::string::npos || dot == 0)
        return name + suffix;
    return name.substr(0, dot) + suffix + name.substr(dot);
}

std::vector<std::string> split_selection(std::string_view s) {
    std::vector<std::string> parts;
    std::size_t i = 0;
    while (i <= s.size()) {
        const auto j = s.find_first_of("/\\", i);
        const auto part = s.substr(i, j == std::string_view::npos ? std::string_view::npos : j - i);
        if (!part.empty() && part != ".")
            parts.emplace_back(part);
        if (j == std::string_view::npos)
            break;
        i = j + 1;
    }
    return parts;
}

struct Item {
    bool included = false;
    bool ok = false; // directory available / file written
    std::filesystem::path dest;
    std::string display;
};

class Job {
public:
    Job(const ExtractOptions& o, Progress& pr, std::stop_token stop, archive::ArchiveReader& r,
        const fs::FileStamp& archive, std::vector<std::uint8_t> leave_out, ExtractReport& rep)
        : o_(o), pr_(pr), stop_(std::move(stop)), r_(r), x_(r.index()), archive_(archive), rep_(rep),
          items_(x_.entries.size()), leave_out_(std::move(leave_out)) {}

    Status run();

private:
    Status select();
    Status plan_names();
    Status check_output();
    // Records a failure; returns false when the job must stop.
    bool fail(const Item& it, std::string message, bool digest = false, bool resource = false) {
        const std::size_t i = index_of(it);
        marks_[i] |= kFailed;
        rep_.failures.push_back({it.display, std::move(message), true, i + 1});
        rep_.digest_failure = rep_.digest_failure || digest;
        rep_.resource_failure = rep_.resource_failure || resource;
        ++pr_.errors;
        if (!o_.continue_on_error)
            rep_.stopped_early = true;
        return o_.continue_on_error;
    }
    // `label` replaces the item's path (an alternate stream of it).
    void warn(const Item& it, std::string message, bool skipped, const std::string* label = nullptr) {
        const std::size_t i = index_of(it);
        marks_[i] |= skipped ? kSkipped : kDiffers;
        rep_.warnings.push_back({label ? *label : it.display, std::move(message), skipped, i + 1});
        if (skipped)
            ++rep_.skipped;
        ++pr_.warnings;
    }
    bool parent_ok(const Entry& e) const {
        return e.parent == 0 || items_[static_cast<std::size_t>(e.parent - 1)].ok;
    }
    // True iff every ancestor directory between `o_.destination` and `items_[i]`
    // currently exists as a real directory (never a symlink/junction or file).
    bool ancestors_exist_and_safe(std::size_t i) {
        std::vector<std::size_t> chain;
        for (std::uint64_t p = x_.entries[i].parent; p != 0;
             p = x_.entries[static_cast<std::size_t>(p - 1)].parent)
            chain.push_back(static_cast<std::size_t>(p - 1));
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const std::size_t anc = *it;
            if (dir_safe_[anc] == 0)
                return false;
            if (dir_safe_[anc] == -1) {
                const bool ok =
                    !items_[anc].dest.empty() && fs::probe(items_[anc].dest) == fs::PathKind::directory;
                dir_safe_[anc] = ok ? 1 : 0;
                if (!ok)
                    return false;
            }
        }
        return true;
    }
    void apply_meta(const Item& it, const Entry& e) {
        if (o_.dry_run)
            return;
        for (auto& d : fs::apply_metadata(it.dest, e.meta, e.type, o_.metadata))
            warn(it, d, false);
    }
    std::size_t index_of(const Item& it) const { return static_cast<std::size_t>(&it - items_.data()); }
    enum : std::uint8_t { kFailed = 1, kSkipped = 2, kDiffers = 4, kReached = 8 };

    bool do_directory(std::size_t i, bool* created_new = nullptr);
    bool do_file(std::size_t i, std::uint64_t stream, std::uint64_t size, const Digest256& digest,
                 const Entry& meta_from, bool* meta_applied = nullptr);
    bool parent_uncompressed(const Entry& e) const noexcept {
        return e.parent == 0 ? root_uncompressed_
                             : dir_uncompressed_[static_cast<std::size_t>(e.parent - 1)] != 0;
    }
    bool do_alt_streams(const Item& it, const Entry& e, const std::filesystem::path& target,
                        bool advance_before_first = true);
    bool do_hardlink(std::size_t i);
    bool do_link(std::size_t i);
    // Checks the final name before writing; returns false (after reporting)
    // when the item must not be written. `skip` is set for a policy skip.
    bool check_existing(const Item& it, bool& skip, bool& replace);

    const ExtractOptions& o_;
    Progress& pr_;
    std::stop_token stop_;
    archive::ArchiveReader& r_;
    const archive::Index& x_;
    const fs::FileStamp archive_; // never overwritten
    ExtractReport& rep_;
    std::vector<Item> items_;
    std::vector<std::uint8_t> marks_ = std::vector<std::uint8_t>(items_.size());
    std::vector<std::uint8_t> leave_out_; // empty, or one flag per entry
    std::vector<std::int8_t> dir_safe_ = std::vector<std::int8_t>(items_.size(), -1);
    std::vector<std::uint8_t> dir_uncompressed_ = std::vector<std::uint8_t>(items_.size(), 1);
    bool root_uncompressed_ = true;
    std::size_t cur_file_step_ = 0;

public:
    // Moves each selected item's result into the report (after run()).
    void record_items();
};

void Job::record_items() {
    for (std::size_t i = 0; i < items_.size(); ++i) {
        Item& it = items_[i];
        if (!it.included)
            continue;
        const std::uint8_t m = marks_[i];
        ItemOutcome o = ItemOutcome::not_reached;
        if (m & kFailed)
            o = ItemOutcome::failed;
        else if (m & kSkipped)
            o = ItemOutcome::skipped;
        else if (it.ok)
            o = m & kDiffers ? ItemOutcome::differs : ItemOutcome::restored;
        rep_.items.push_back({i, std::move(it.display), x_.entries[i].type, o});
    }
}

Status Job::select() {
    const auto n = x_.entries.size();
    if (o_.select.empty() && o_.select_entries.empty()) {
        for (auto& it : items_)
            it.included = true;
    } else {
        for (const auto id : o_.select_entries) {
            if (id >= n)
                return make_error(ErrorCode::invalid_argument, "entry index out of range");
            items_[static_cast<std::size_t>(id)].included = true;
        }
        // Descendants follow their selected ancestors (parents precede children).
        for (std::size_t i = 0; i < n; ++i)
            if (x_.entries[i].parent != 0 &&
                items_[static_cast<std::size_t>(x_.entries[i].parent - 1)].included)
                items_[i].included = true;
        // Component paths of every entry, compared exactly (names are lossless).
        std::vector<std::vector<std::string_view>> paths(n);
        for (std::size_t i = 0; i < n; ++i) {
            const Entry& e = x_.entries[i];
            if (e.parent != 0)
                paths[i] = paths[static_cast<std::size_t>(e.parent - 1)];
            paths[i].push_back(e.name);
        }
        for (const auto& sel : o_.select) {
            const auto want = split_selection(sel);
            if (want.empty()) {
                for (auto& it : items_)
                    it.included = true;
                continue;
            }
            bool matched = false;
            for (std::size_t i = 0; i < n; ++i) {
                const auto& p = paths[i];
                if (p.size() >= want.size() && std::equal(want.begin(), want.end(), p.begin())) {
                    items_[i].included = true;
                    matched = true;
                }
            }
            if (!matched)
                return make_error(ErrorCode::not_found, "no archive entry matches '" + sel + "'");
        }
        // Ancestors of selected entries are created too (parents precede children).
        for (std::size_t i = n; i-- > 0;)
            if (items_[i].included && x_.entries[i].parent != 0)
                items_[static_cast<std::size_t>(x_.entries[i].parent - 1)].included = true;
    }
    for (std::size_t i = 0; i < leave_out_.size(); ++i)
        if (leave_out_[i])
            items_[i].included = false;
    for (std::size_t i = 0; i < n; ++i)
        items_[i].display = entry_display_path(x_, i);
    return {};
}

Status Job::plan_names() {
#if defined(_WIN32)
    std::error_code norm_ec;
    std::filesystem::path norm_abs = std::filesystem::absolute(o_.destination, norm_ec);
    const std::filesystem::path root_dest = norm_ec ? o_.destination : norm_abs.lexically_normal();
#else
    const std::filesystem::path& root_dest = o_.destination;
#endif
    // Per destination directory: collision key -> taken.
    std::map<std::uint64_t, std::map<Native, bool>> taken;
    for (std::size_t i = 0; i < items_.size(); ++i) {
        Item& it = items_[i];
        if (!it.included)
            continue;
        const Entry& e = x_.entries[i];
        std::string name = e.name;
#if defined(_WIN32)
        if (e.name_encoding == archive::NameEncoding::raw_bytes) {
            name = unicode::bytes_to_escaped_wtf8(e.name);
            warn(it, "name is not valid UTF-8; invalid bytes are written as escaped UTF-16 code units",
                 false);
        }
#endif
        if (const auto why = fs::invalid_component_reason(name); !why.empty()) {
            if (o_.names == NamePolicy::reject) {
                it.dest.clear();
                if (!fail(it, "name cannot be used on this system (" + why +
                                  "); use the name-mapping policy to rename"))
                    return make_error(ErrorCode::invalid_argument, "stopped");
                continue;
            }
            const std::string mapped = sanitize_component(name);
            warn(it, "renamed to '" + unicode::to_display_utf8(mapped) + "' (" + why + ")", false);
            name = mapped;
        }
        auto& used = taken[e.parent];
        Native native = to_native(name);
        if (used.contains(collision_key(native))) {
            if (o_.collisions == CollisionPolicy::reject) {
                if (!fail(it, "name collides with another entry in the same destination directory "
                              "(case-insensitive or mapped names); use the rename policy"))
                    return make_error(ErrorCode::invalid_argument, "stopped");
                continue;
            }
            std::string renamed;
            for (unsigned k = 2;; ++k) {
                renamed = with_counter(name, k, e.type == EntryType::directory);
                if (!used.contains(collision_key(to_native(renamed))))
                    break;
            }
            warn(it, "name collision: written as '" + unicode::to_display_utf8(renamed) + "'", false);
            name = renamed;
            native = to_native(name);
        }
        used.emplace(collision_key(native), true);
        const std::filesystem::path base =
            e.parent == 0 ? root_dest : items_[static_cast<std::size_t>(e.parent - 1)].dest;
        if (base.empty())
            continue; // parent rejected: the child is reported when processed
        it.dest = base / std::filesystem::path(native);
    }
    return {};
}

bool Job::check_existing(const Item& it, bool& skip, bool& replace) {
    skip = replace = false;
    switch (fs::probe(it.dest)) {
    case fs::PathKind::none:
        return true;
    case fs::PathKind::directory:
        return fail(it, "a directory with this name already exists in the destination"), false;
    case fs::PathKind::redirect:
    case fs::PathKind::file:
    case fs::PathKind::other:
        break;
    }
    switch (o_.existing) {
    case ExistingPolicy::fail:
        return fail(it, "already exists in the destination (choose skip or overwrite)"), false;
    case ExistingPolicy::skip:
        warn(it, "already exists; skipped (existing-file policy: skip)", true);
        skip = true;
        return false;
    case ExistingPolicy::overwrite:
    case ExistingPolicy::resume: // do_file keeps a file whose content matches
        if (fs::is_same_file(it.dest, archive_))
            return fail(it, kIsTheArchive), false;
        replace = true;
        return true;
    }
    return false;
}

bool Job::do_directory(std::size_t i, bool* created_new) {
    if (created_new)
        *created_new = false;
    Item& it = items_[i];
    switch (fs::probe(it.dest)) {
    case fs::PathKind::directory:
        it.ok = true;
        dir_uncompressed_[i] = fs::directory_is_uncompressed(it.dest) ? 1 : 0;
        ++rep_.directories;
        return true;
    case fs::PathKind::redirect:
        return fail(it, "refusing to write through an existing symbolic link or junction in the destination");
    case fs::PathKind::file:
    case fs::PathKind::other:
        return fail(it, "a non-directory with this name already exists in the destination");
    case fs::PathKind::none:
        break;
    }
    if (!o_.dry_run) {
        if (auto s = fs::create_directory(it.dest); !s)
            return fail(it, s.error().message);
        if (created_new)
            *created_new = true;
        dir_uncompressed_[i] = parent_uncompressed(x_.entries[i]) ? 1 : 0;
    }
    it.ok = true;
    ++rep_.directories;
    return true;
}

bool Job::do_file(std::size_t i, std::uint64_t stream, std::uint64_t size, const Digest256& digest,
                  const Entry& meta_from, bool* meta_applied) {
    if (meta_applied)
        *meta_applied = false;
    Item& it = items_[i];
    if (o_.existing == ExistingPolicy::resume && fs::probe(it.dest) == fs::PathKind::file &&
        same_content(it.dest, size, digest, stop_)) {
        it.ok = true;
        ++rep_.resumed;
        pr_.done_bytes += size;
        return o_.dry_run || do_alt_streams(it, meta_from, it.dest) || o_.continue_on_error;
    }
    bool skip = false, replace = false;
    if (!check_existing(it, skip, replace))
        return skip || o_.continue_on_error;
    if (o_.dry_run) {
        it.ok = true;
        pr_.done_bytes += size;
        return true;
    }
    auto out = fs::OutputFile::create_temp_for(it.dest);
    if (!out)
        return fail(it, out.error().message);
    // Sparse files: recorded data ranges are written; elsewhere zero runs
    // are skipped so they become holes. The map is untrusted: anything
    // non-zero outside it is still written, so content never depends on it.
    const auto& ranges = meta_from.meta.sparse_data_ranges;
    bool sparse = !ranges.empty();
    if (sparse) {
        std::uint64_t prev = 0;
        for (const auto& [off, len] : ranges)
            if (off < prev || len > size || off > size - len)
                sparse = false;
            else
                prev = off + len;
        if (!sparse)
            warn(it, "recorded sparse map is inconsistent; written without holes", false);
    }
    // On Windows (NTFS), mark the file sparse and set its logical size before writing:
    // extending a sparse file by writing past its end makes NTFS allocate beyond the
    // written range. On POSIX (including macOS APFS), sparse data ranges are written
    // first and the final logical size is extended via ftruncate() after flushing so
    // trailing holes remain unallocated.
    if (sparse) {
        if (auto sp = out->set_sparse(); !sp) {
            warn(it, "sparse layout not restored: " + sp.error().message, false);
            sparse = false;
        }
#if defined(_WIN32)
        else if (auto z = out->set_size(size); !z) {
            out->discard();
            return fail(it, z.error().message);
        }
#endif
    }
    // Contiguous pieces (archive chunks are small) are coalesced into large
    // writes; a gap (a skipped hole) flushes the pending run.
    Bytes run;
    std::uint64_t run_at = 0;
    const double elapsed_at_start = pr_.elapsed_seconds(); // without time paused
    double write_seconds = 0;
    auto flush = [&]() -> Status {
        if (run.empty())
            return {};
        const auto t0 = std::chrono::steady_clock::now();
        PACKER_TRY_STATUS(out->write_at(run_at, run));
        write_seconds += seconds_since(t0);
        pr_.temp_bytes = run_at + run.size();
        run.clear();
        return {};
    };
    auto emit = [&](std::uint64_t pos, ByteSpan b) -> Status {
        if (!run.empty() && pos != run_at + run.size())
            PACKER_TRY_STATUS(flush());
        if (run.empty()) {
            run_at = pos;
            run.reserve(kWriteRun);
        }
        run.insert(run.end(), b.begin(), b.end());
        return run.size() >= kWriteRun ? flush() : Status{};
    };
    std::size_t ri = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> skipped_holes;
    auto put = [&](std::uint64_t pos, ByteSpan b) -> Status {
        if (!sparse)
            return emit(pos, b);
        for (std::size_t off = 0; off < b.size();) {
            const std::uint64_t p = pos + off;
            while (ri < ranges.size() && ranges[ri].first + ranges[ri].second <= p)
                ++ri;
            const bool data = ri < ranges.size() && ranges[ri].first <= p;
            const std::uint64_t end =
                data ? ranges[ri].first + ranges[ri].second : (ri < ranges.size() ? ranges[ri].first : ~0ull);
            const auto part =
                b.subspan(off, static_cast<std::size_t>(std::min<std::uint64_t>(b.size() - off, end - p)));
            if (data || std::any_of(part.begin(), part.end(), [](std::uint8_t c) { return c != 0; })) {
                PACKER_TRY_STATUS(emit(p, part));
            } else {
                if (!skipped_holes.empty() && skipped_holes.back().first + skipped_holes.back().second == p) {
                    skipped_holes.back().second += part.size();
                } else {
                    skipped_holes.emplace_back(p, part.size());
                }
            }
            off += part.size();
        }
        return {};
    };
    Blake3 h;
    std::uint64_t n = 0;
    auto s = r_.read_stream(
        stream,
        [&](ByteSpan b) -> Status {
            pr_.pause_point(stop_);
            PACKER_TRY_STATUS(put(n, b));
            h.update(b);
            n += b.size();
            pr_.done_bytes += b.size();
            pr_.output_bytes += b.size();
            return {};
        },
        stop_);
    if (s)
        s = flush();
#if !defined(_WIN32)
    if (s && sparse) {
        s = out->set_size(size);
        if (s) {
            for (const auto& [off, len] : skipped_holes)
                out->punch_hole(off, len);
        }
    }
#endif
    pr_.temp_bytes = 0;
    if (!s) {
        out->discard();
        if (s.error().code == ErrorCode::cancelled)
            return false;
        return fail(it, s.error().message,
                    s.error().code == ErrorCode::verification_failed || s.error().code == ErrorCode::corrupt,
                    s.error().code == ErrorCode::out_of_memory);
    }
    if (n != size || h.finalize() != digest) {
        out->discard();
        return fail(it, "decoded content does not match the recorded digest; output removed", true);
    }
    invoke_before_commit(it.dest, stop_);
    if (stop_.stop_requested()) {
        out->discard();
        return false;
    }
    const auto commit_start = std::chrono::steady_clock::now();
    // Write alternate data streams onto the temporary file before committing
    // so a killed run never exposes a final file missing its streams.
    if (!meta_from.meta.alt_streams.empty()) {
        if (o_.alt_streams) {
            if (o_.durable) {
                if (auto sc = out->sync_and_close(); !sc) {
                    out->discard();
                    return fail(it, sc.error().message);
                }
            } else {
                out->close_handle();
            }
        }
        const bool ok_ads = do_alt_streams(it, meta_from, out->temp_path());
        if (!ok_ads || (marks_[i] & kFailed) != 0) {
            out->discard();
            return !rep_.stopped_early && o_.continue_on_error;
        }
    }
    if (meta_from.meta.alt_streams.empty() && meta_applied) {
        std::vector<std::string> meta_warnings;
        if (auto c = out->commit_with_metadata(replace, o_.durable, meta_from.meta, o_.metadata,
                                               parent_uncompressed(x_.entries[i]), meta_warnings);
            !c)
            return fail(it, c.error().message);
        for (auto& w : meta_warnings)
            warn(it, w, false);
        *meta_applied = true;
    } else if (auto c = out->commit(replace, o_.durable); !c) {
        return fail(it, c.error().message);
    }
    write_seconds += seconds_since(commit_start);
    const double busy = pr_.elapsed_seconds() - elapsed_at_start;
    pr_.add_stage_time("write files", write_seconds);
    pr_.add_stage_time("decode and check", std::max(0.0, busy - write_seconds));
    it.ok = true;
    rep_.bytes_written += n;
    return true;
}

bool Job::do_alt_streams(const Item& it, const Entry& e, const std::filesystem::path& target,
                         bool advance_before_first) {
    if (e.meta.alt_streams.empty())
        return true;
    if (!o_.alt_streams) {
        warn(it,
             std::to_string(e.meta.alt_streams.size()) + " alternate data stream(s) not restored (disabled)",
             false);
        return true;
    }
    bool first = true;
    for (const auto& a : e.meta.alt_streams) {
        if (advance_before_first || !first)
            ++cur_file_step_;
        first = false;
        r_.set_stream_step(cur_file_step_);
        const std::string label = it.display + ":" + unicode::to_display_utf8(a.name);
        const bool bad_name = a.name.empty() || a.name.find_first_of(":/\\") != std::string::npos ||
                              a.name.find('\0') != std::string::npos;
        if (bad_name) {
            marks_[index_of(it)] |= kFailed;
            rep_.failures.push_back(
                {label, "alternate stream name is not valid on this system", true, index_of(it) + 1});
            if (!o_.continue_on_error)
                return rep_.stopped_early = true, false;
            continue;
        }
        Blake3 h;
        std::uint64_t n = 0;
        auto s = fs::write_named_stream(target, a.name, [&](const fs::ByteSinkFn& sink) -> Status {
            return r_.read_stream(
                a.stream,
                [&](ByteSpan b) -> Status {
                    pr_.pause_point(stop_);
                    PACKER_TRY_STATUS(sink(b));
                    h.update(b);
                    n += b.size();
                    pr_.done_bytes += b.size();
                    return {};
                },
                stop_);
        });
        bool digest = false;
        if (s && (n != a.size || h.finalize() != a.digest)) {
            s = make_error(ErrorCode::verification_failed,
                           "decoded stream does not match the recorded digest; removed");
            digest = true;
        }
        if (!s) {
            fs::remove_named_stream(target, a.name);
            if (s.error().code == ErrorCode::unsupported) { // the stream is skipped; the file is restored
                marks_[index_of(it)] |= kDiffers;
                rep_.warnings.push_back({label, s.error().message, true, index_of(it) + 1});
                ++rep_.skipped;
                ++pr_.warnings;
                continue;
            }
            marks_[index_of(it)] |= kFailed;
            rep_.failures.push_back({label, s.error().message, true, index_of(it) + 1});
            rep_.digest_failure = rep_.digest_failure || digest;
            rep_.resource_failure = rep_.resource_failure || s.error().code == ErrorCode::out_of_memory;
            ++pr_.errors;
            if (!o_.continue_on_error)
                return rep_.stopped_early = true, false;
            continue;
        }
        ++rep_.alt_streams;
    }
    return true;
}

bool Job::do_hardlink(std::size_t i) {
    Item& it = items_[i];
    const Entry& e = x_.entries[i];
    const auto t = static_cast<std::size_t>(e.hardlink_target);
    const Entry& target = x_.entries[t];
    if (o_.links == LinkPolicy::restore && items_[t].included && items_[t].ok) {
        bool skip = false, replace = false;
        if (!check_existing(it, skip, replace))
            return skip || o_.continue_on_error;
        if (o_.dry_run) {
            it.ok = true;
            return true;
        }
        if (replace) {
            std::error_code ec;
            std::filesystem::remove(it.dest, ec);
        }
        if (auto s = fs::create_hard_link(it.dest, items_[t].dest); s) {
            it.ok = true;
            ++rep_.hardlinks;
            return true;
        } else {
            warn(it, s.error().message + "; writing an independent copy instead", false);
        }
    } else if (o_.links == LinkPolicy::skip) {
        warn(it, "hard link written as an independent copy (link policy: skip)", false);
    } else {
        warn(it, "hard link target was not extracted; writing an independent copy", false);
    }
    if (!do_file(i, target.stream, target.size, target.digest, target))
        return false;
    if (it.ok)
        ++rep_.files;
    if (it.ok && target.meta.content_origin)
        ++rep_.reencoded;
    return true;
}

bool Job::do_link(std::size_t i) {
    Item& it = items_[i];
    const Entry& e = x_.entries[i];
    if (o_.links == LinkPolicy::skip) {
        warn(it,
             std::string(e.link_kind == archive::LinkKind::junction ? "junction" : "symbolic link") +
                 " not created (link policy: skip)",
             true);
        return true;
    }
    bool skip = false, replace = false;
    if (!check_existing(it, skip, replace))
        return skip || o_.continue_on_error;
    if (o_.dry_run) {
        it.ok = true;
        return true;
    }
    if (replace) {
        std::error_code ec;
        std::filesystem::remove(it.dest, ec);
    }
    if (auto s = fs::create_link(it.dest, e.link_target, e.link_kind); !s)
        return fail(it, s.error().message);
    it.ok = true;
    ++rep_.links;
    apply_meta(it, e);
    return true;
}

// Archive bombs (D-0062): the bytes this run writes, as the index declares
// them, against the output limit and the destination's free space, before
// anything is written. A free space that cannot be queried is not checked.
Status Job::check_output() {
    std::uint64_t need = 0;
    auto add = [&](std::uint64_t n) { need = n > ~std::uint64_t{0} - need ? ~std::uint64_t{0} : need + n; };
    for (std::size_t i = 0; i < items_.size(); ++i) {
        const Item& it = items_[i];
        if (!it.included || it.dest.empty())
            continue;
        const Entry& e = x_.entries[i];
        if (e.type == EntryType::directory) {
            if (o_.alt_streams)
                for (const auto& a : e.meta.alt_streams)
                    add(a.size);
            continue;
        }
        const Entry* content = &e;
        if (e.type == EntryType::hardlink) {
            const auto t = static_cast<std::size_t>(e.hardlink_target);
            if (o_.links == LinkPolicy::restore && items_[t].included)
                continue;
            content = &x_.entries[t];
        } else if (e.type != EntryType::file) {
            continue;
        }
        if (o_.existing == ExistingPolicy::skip && ancestors_exist_and_safe(i) &&
            fs::probe(it.dest) != fs::PathKind::none)
            continue;
        const bool resumed = o_.existing == ExistingPolicy::resume && ancestors_exist_and_safe(i) &&
                             fs::probe(it.dest) == fs::PathKind::file &&
                             same_content(it.dest, content->size, content->digest, stop_);
        if (!resumed)
            add(content->size);
        if (o_.alt_streams)
            for (const auto& a : content->meta.alt_streams)
                add(a.size);
    }
    rep_.planned_bytes = need;
    const std::uint64_t size = r_.archive_size();
    const std::string what =
        std::format("the extraction would write {} bytes ({:.0f} times the archive's {} bytes)", need,
                    size ? static_cast<double>(need) / static_cast<double>(size) : 0.0, size);
    if (o_.max_output_bytes && need > o_.max_output_bytes)
        return make_error(ErrorCode::limit_exceeded, std::format("{}, more than the output limit of {} bytes",
                                                                 what, o_.max_output_bytes));
    if (o_.check_free_space)
        if (const auto free = fs::available_bytes(o_.destination); free && need > *free)
            return make_error(ErrorCode::limit_exceeded,
                              std::format("{}, more than the {} bytes free at the destination", what, *free));
    return {};
}

Status Job::run() {
    PACKER_TRY_STATUS(select());
    PACKER_TRY_STATUS(plan_names());
    const auto n = items_.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (!items_[i].included)
            continue;
        ++pr_.total_items;
        const Entry& e = x_.entries[i];
        if (e.type == EntryType::file) {
            pr_.total_bytes += e.size;
            if (o_.alt_streams)
                for (const auto& a : e.meta.alt_streams)
                    pr_.total_bytes += a.size;
        } else if (e.type == EntryType::directory) {
            if (o_.alt_streams)
                for (const auto& a : e.meta.alt_streams)
                    pr_.total_bytes += a.size;
        } else if (e.type == EntryType::hardlink) {
            const auto t = static_cast<std::size_t>(e.hardlink_target);
            const Entry& target = x_.entries[t];
            if (o_.links == LinkPolicy::skip || !items_[t].included) {
                pr_.total_bytes += target.size;
                if (o_.alt_streams)
                    for (const auto& a : target.meta.alt_streams)
                        pr_.total_bytes += a.size;
            }
        }
    }
    PACKER_TRY_STATUS(check_output());
    if (!o_.dry_run && fs::probe(o_.destination) == fs::PathKind::none) {
        std::error_code ec;
        std::filesystem::create_directories(o_.destination, ec);
        if (ec)
            return make_error(ErrorCode::io, "cannot create destination '" + fs::os::display(o_.destination) +
                                                 "': " + ec.message());
    }
    if (const auto k = fs::probe(o_.destination); k != fs::PathKind::directory &&
                                                  k != fs::PathKind::redirect &&
                                                  !(o_.dry_run && k == fs::PathKind::none))
        return make_error(ErrorCode::invalid_argument,
                          "destination '" + fs::os::display(o_.destination) + "' is not a directory");
    if (!o_.dry_run)
        root_uncompressed_ = fs::directory_is_uncompressed(o_.destination);

    // Temporary files a killed earlier run left for the files this run
    // writes: one listing per existing directory whose ancestor chain has no
    // symbolic links or junctions.
    if (!o_.dry_run) {
        std::map<std::filesystem::path, std::set<std::filesystem::path>> names;
        for (std::size_t i = 0; i < n; ++i) {
            if (!items_[i].included || items_[i].dest.empty())
                continue;
            const Entry& e = x_.entries[i];
            const bool writes_file = e.type == EntryType::file ||
                                     (e.type == EntryType::hardlink &&
                                      (o_.links == LinkPolicy::skip ||
                                       !items_[static_cast<std::size_t>(e.hardlink_target)].included));
            if (writes_file && ancestors_exist_and_safe(i))
                names[items_[i].dest.parent_path()].insert(items_[i].dest.filename());
        }
        for (const auto& [dir, files] : names)
            if (fs::probe(dir) == fs::PathKind::directory || dir == o_.destination)
                for (auto& l : fs::remove_leftover_temporaries(dir, files))
                    rep_.leftovers.push_back(std::move(l));
    }

    // Regular files are extracted in the order of their first block and
    // offset (D-0084), so multi-lane solid archives read each block once
    // instead of thrashing the block cache across interleaved lanes.
    const auto stream_pos = archive::stream_positions(x_);
    std::vector<std::size_t> file_order;
    for (std::size_t i = 0; i < n; ++i)
        if (items_[i].included && !items_[i].dest.empty() && x_.entries[i].type == EntryType::file)
            file_order.push_back(i);
    std::sort(file_order.begin(), file_order.end(), [&](std::size_t a, std::size_t b) {
        const auto pa = stream_pos[static_cast<std::size_t>(x_.entries[a].stream)];
        const auto pb = stream_pos[static_cast<std::size_t>(x_.entries[b].stream)];
        return pa != pb ? pa < pb : a < b;
    });

    // Blocks are decoded ahead in the order pass 1 reads them, and the block
    // cache is told each block's last planned reader.
    std::vector<std::size_t> file_step_start(file_order.size(), 0);
    std::map<std::size_t, std::size_t> hardlink_step_start;
    std::map<std::size_t, std::size_t> dir_step_start;
    const unsigned threads = o_.threads ? o_.threads : std::max(1u, std::thread::hardware_concurrency());
    if (!o_.dry_run) {
        std::vector<std::uint64_t> streams;
        for (std::size_t k = 0; k < file_order.size(); ++k) {
            file_step_start[k] = streams.size();
            const Entry& e = x_.entries[file_order[k]];
            streams.push_back(e.stream);
            if (o_.alt_streams)
                for (const auto& a : e.meta.alt_streams)
                    streams.push_back(a.stream);
        }
        for (std::size_t i = 0; i < n; ++i) {
            const Entry& e = x_.entries[i];
            if (!items_[i].included || items_[i].dest.empty() || e.type != EntryType::hardlink)
                continue;
            const auto t = static_cast<std::size_t>(e.hardlink_target);
            if (o_.links == LinkPolicy::skip || !items_[t].included) {
                hardlink_step_start[i] = streams.size();
                const Entry& target = x_.entries[t];
                streams.push_back(target.stream);
                if (o_.alt_streams)
                    for (const auto& a : target.meta.alt_streams)
                        streams.push_back(a.stream);
            }
        }
        if (o_.alt_streams) {
            for (std::size_t i = n; i-- > 0;) {
                const Entry& e = x_.entries[i];
                if (!items_[i].included || items_[i].dest.empty() || e.type != EntryType::directory ||
                    e.meta.alt_streams.empty())
                    continue;
                dir_step_start[i] = streams.size();
                for (const auto& a : e.meta.alt_streams)
                    streams.push_back(a.stream);
            }
        }
        r_.plan_streams(streams);
        if (o_.last_job && r_.plans_large_buffers())
            sysinfo::return_large_buffers();
        if (threads > 1) {
            r_.decode_ahead(r_.read_order(streams), threads, o_.decode_ahead_bytes, stop_);
            if (o_.existing != ExistingPolicy::resume) {
                const std::uint64_t derived_budget =
                    std::min<std::uint64_t>(o_.decode_ahead_bytes / 4, 16ull << 20);
                if (derived_budget >= (1ull << 20))
                    r_.prefetch_derived(streams, threads, derived_budget, stop_);
            }
        }
    }

    // Pass 1a: regular files in block order, creating each file's ancestor
    // directories on demand. Pass 1b: remaining directories, rejected files,
    // and special entries in archive order. Pass 2: hard links. Pass 3:
    // symbolic links and junctions, created last so nothing is ever written
    // through them. Pass 4: directory metadata, deepest first.
    auto stopped = [&] { return rep_.stopped_early || stop_.stop_requested(); };
    struct PendingEvent {
        bool is_dir = false;
        bool dir_created_new = false;
        std::size_t entry_idx = 0;
        std::uint64_t bytes = 0;
        double read_seconds = 0.0;
        std::shared_ptr<SmallFilePool::Slot> slot;
    };
    std::optional<SmallFilePool> pool;
    std::size_t small_files = 0;
    for (const std::size_t idx : file_order) {
        const Entry& e = x_.entries[idx];
        if (e.size <= kSmallPoolMaxFile && e.meta.sparse_data_ranges.empty() && e.meta.alt_streams.empty())
            ++small_files;
    }
    const bool allow_pool = !o_.dry_run && threads > 1 && small_files >= kSmallPoolMinFiles &&
                            o_.existing != ExistingPolicy::resume &&
                            !g_before_commit_enabled.load(std::memory_order_acquire);
    if (allow_pool) {
        const unsigned nworkers = std::min<unsigned>(threads, 4u);
        const std::uint64_t max_bytes = (o_.decode_ahead_bytes && o_.decode_ahead_bytes < kSmallPoolMaxBytes)
                                            ? o_.decode_ahead_bytes
                                            : kSmallPoolMaxBytes;
        pool.emplace(nworkers, !o_.continue_on_error, max_bytes, stop_);
        if (!pool->active())
            pool.reset();
    }
    std::deque<PendingEvent> pending;
    std::vector<std::uint8_t> dir_scheduled;
    std::vector<std::uint8_t> dir_fresh;
    if (pool) {
        dir_scheduled.assign(n, 0);
        dir_fresh.assign(n, 0);
    }
    std::size_t next_seq = 0;
    bool rollback_mode = false;
    std::vector<std::filesystem::path> rollback_paths;

    auto finish_rollback = [&] {
        for (auto it = rollback_paths.rbegin(); it != rollback_paths.rend(); ++it) {
            std::error_code ec;
            std::filesystem::remove(*it, ec);
#if defined(_WIN32)
            if (ec) {
                const std::wstring w = fs::to_native_long_path(*it);
                const DWORD attrs = GetFileAttributesW(w.c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0) {
                    SetFileAttributesW(w.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
                    ec.clear();
                    std::filesystem::remove(*it, ec);
                }
            }
#endif
        }
        rollback_paths.clear();
    };
    auto parent_ready = [&](const Entry& e) -> bool {
        if (e.parent == 0)
            return true;
        const std::size_t p = static_cast<std::size_t>(e.parent - 1);
        return items_[p].ok || (!dir_scheduled.empty() && dir_scheduled[p] != 0);
    };
    auto drain_one = [&]() {
        PendingEvent ev = std::move(pending.front());
        pending.pop_front();
        if (ev.is_dir) {
            dir_scheduled[ev.entry_idx] = 0;
            if (rollback_mode) {
                if (ev.dir_created_new)
                    rollback_paths.push_back(items_[ev.entry_idx].dest);
                return;
            }
            Item& dit = items_[ev.entry_idx];
            pr_.set_item(dit.display);
            marks_[ev.entry_idx] |= kReached;
            dit.ok = true;
            ++rep_.directories;
            ++pr_.done_items;
            return;
        }
        pool->wait_slot(ev.slot);
        pool->release(ev.bytes);
        if (rollback_mode) {
            if (ev.slot->outcome.committed)
                rollback_paths.push_back(items_[ev.entry_idx].dest);
            Bytes{}.swap(ev.slot->task.data);
            return;
        }
        if (ev.slot->outcome.kind == SmallFileOutcome::Kind::needs_sync) {
            ev.slot->task.allow_replace = true;
            ev.slot->task.parent_fresh = false;
            ev.slot->outcome = run_small_file(ev.slot->task, stop_);
            Bytes{}.swap(ev.slot->task.data);
        }
        Item& it = items_[ev.entry_idx];
        const Entry& e = x_.entries[ev.entry_idx];
        const SmallFileOutcome& oc = ev.slot->outcome;
        pr_.set_item(it.display);
        marks_[ev.entry_idx] |= kReached;
        switch (oc.kind) {
        case SmallFileOutcome::Kind::ok:
            pr_.done_bytes += ev.bytes;
            pr_.output_bytes += ev.bytes;
            pr_.add_stage_time("decode and check", ev.read_seconds);
            pr_.add_stage_time("write files", oc.write_seconds);
            pr_.add_stage_time("metadata", oc.meta_seconds);
            it.ok = true;
            rep_.bytes_written += oc.bytes;
            ++rep_.files;
            if (e.meta.content_origin)
                ++rep_.reencoded;
            for (const auto& w : oc.meta_warnings)
                warn(it, w, false);
            ++pr_.done_items;
            break;
        case SmallFileOutcome::Kind::skipped:
            warn(it, oc.message, true);
            ++pr_.done_items;
            break;
        case SmallFileOutcome::Kind::failed: {
            const std::string msg =
                !oc.message.empty()
                    ? oc.message
                    : std::string(oc.fallback_message ? oc.fallback_message : "extraction failed");
            if (!fail(it, msg, oc.digest_failure, oc.resource_failure)) {
                pool->note_fail(ev.slot->task.seq);
                rollback_mode = true;
            }
            ++pr_.done_items;
            break;
        }
        case SmallFileOutcome::Kind::cancelled:
        case SmallFileOutcome::Kind::aborted:
            pool->note_fail(ev.slot->task.seq);
            rollback_mode = true;
            break;
        case SmallFileOutcome::Kind::needs_sync:
            break;
        }
    };
    auto drain_all = [&]() {
        while (!pending.empty())
            drain_one();
        finish_rollback();
    };
    auto ensure_ancestors = [&](std::size_t child) -> bool {
        std::vector<std::size_t> chain;
        for (std::uint64_t p = x_.entries[child].parent; p != 0;
             p = x_.entries[static_cast<std::size_t>(p - 1)].parent)
            chain.push_back(static_cast<std::size_t>(p - 1));
        for (auto it = chain.rbegin(); it != chain.rend() && !stopped(); ++it) {
            const std::size_t anc = *it;
            if (!items_[anc].included || (marks_[anc] & kReached) ||
                (!dir_scheduled.empty() && dir_scheduled[anc] != 0))
                continue;
            pr_.pause_point(stop_);
            if (stopped())
                return false;
            Item& dit = items_[anc];
            const Entry& de = x_.entries[anc];
            if (!pending.empty() && !dit.dest.empty() && parent_ready(de)) {
                const fs::PathKind pk = fs::probe(dit.dest);
                if (pk == fs::PathKind::directory) {
                    dir_scheduled[anc] = 1;
                    dir_uncompressed_[anc] = fs::directory_is_uncompressed(dit.dest) ? 1 : 0;
                    pending.push_back({true, false, anc, 0, 0.0, {}});
                    continue;
                }
                if (pk == fs::PathKind::none) {
                    if (auto cs = fs::create_directory(dit.dest); cs) {
                        dir_scheduled[anc] = 1;
                        dir_fresh[anc] = 1;
                        dir_uncompressed_[anc] = parent_uncompressed(de) ? 1 : 0;
                        pending.push_back({true, true, anc, 0, 0.0, {}});
                        continue;
                    }
                }
            }
            if (!pending.empty()) {
                drain_all();
                if (stopped() || rollback_mode)
                    return false;
            }
            pr_.set_item(dit.display);
            marks_[anc] |= kReached;
            if (!dit.dest.empty()) {
                if (!parent_ok(de)) {
                    if (!fail(dit, "parent directory could not be created")) {
                        ++pr_.done_items;
                        return false;
                    }
                } else {
                    bool created_new = false;
                    do_directory(anc, &created_new);
                    if (!dir_fresh.empty() && created_new && dit.ok)
                        dir_fresh[anc] = 1;
                    if (stopped()) {
                        ++pr_.done_items;
                        return false;
                    }
                }
            }
            ++pr_.done_items;
        }
        return !stopped() && !rollback_mode;
    };
    for (std::size_t k = 0; k < file_order.size(); ++k) {
        if (pool && pool->has_failure()) {
            drain_all();
            break;
        }
        const std::size_t i = file_order[k];
        if (stopped() || !ensure_ancestors(i))
            break;
        pr_.pause_point(stop_);
        if (stopped())
            break;
        cur_file_step_ = file_step_start[k];
        r_.set_stream_step(cur_file_step_);
        Item& it = items_[i];
        const Entry& e = x_.entries[i];
        const bool can_pool = pool && e.size <= kSmallPoolMaxFile && e.meta.sparse_data_ranges.empty() &&
                              e.meta.alt_streams.empty() && parent_ready(e);
        if (can_pool) {
            const bool parent_fresh = e.parent != 0 && dir_fresh[static_cast<std::size_t>(e.parent - 1)] != 0;
            // Match single-thread do_file(): under skip/fail or an existing
            // directory, handle it before reading the stream so a damaged block
            // does not turn a skipped item into a failure.
            if (!parent_fresh) {
                const fs::PathKind pk = fs::probe(it.dest);
                if (pk == fs::PathKind::directory ||
                    (pk != fs::PathKind::none &&
                     (o_.existing == ExistingPolicy::skip || o_.existing == ExistingPolicy::fail))) {
                    drain_all();
                    if (stopped() || rollback_mode)
                        break;
                    pr_.set_item(it.display);
                    marks_[i] |= kReached;
                    bool skip = false, replace = false;
                    if (!check_existing(it, skip, replace) && !skip && !o_.continue_on_error) {
                        ++pr_.done_items;
                        break;
                    }
                    ++pr_.done_items;
                    continue;
                }
            }
            while (!pending.empty() &&
                   (pending.front().is_dir || pending.front().slot->ready.load(std::memory_order_acquire))) {
                drain_one();
                if (stopped() || rollback_mode)
                    break;
            }
            if (stopped() || rollback_mode || pool->has_failure()) {
                drain_all();
                break;
            }
            while (!pending.empty() && !pool->can_submit_without_blocking(e.size)) {
                drain_one();
                if (stopped() || rollback_mode)
                    break;
            }
            if (stopped() || rollback_mode || pool->has_failure()) {
                drain_all();
                break;
            }
            const auto rt0 = std::chrono::steady_clock::now();
            Bytes data;
            data.reserve(static_cast<std::size_t>(e.size));
            bool oversized = false;
            auto rs = r_.read_stream(
                e.stream,
                [&](ByteSpan b) -> Status {
                    pr_.pause_point(stop_);
                    if (data.size() + b.size() > e.size) {
                        oversized = true;
                        return {};
                    }
                    data.insert(data.end(), b.begin(), b.end());
                    return {};
                },
                stop_);
            const double read_s = seconds_since(rt0);
            if (!rs || oversized || stop_.stop_requested()) {
                drain_all();
                if (stopped() || rollback_mode)
                    break;
                pr_.set_item(it.display);
                marks_[i] |= kReached;
                if (!rs) {
                    if (rs.error().code == ErrorCode::cancelled)
                        break;
                    if (!fail(it, rs.error().message,
                              rs.error().code == ErrorCode::verification_failed ||
                                  rs.error().code == ErrorCode::corrupt,
                              rs.error().code == ErrorCode::out_of_memory)) {
                        ++pr_.done_items;
                        break;
                    }
                } else {
                    if (!fail(it, "decoded content does not match the recorded digest; output removed",
                              true)) {
                        ++pr_.done_items;
                        break;
                    }
                }
                ++pr_.done_items;
                continue;
            }
            SmallFileTask task;
            task.seq = next_seq++;
            task.entry_idx = i;
            task.parent_id = e.parent;
            task.dest = it.dest;
            task.expected_size = e.size;
            task.expected_digest = e.digest;
            task.data = std::move(data);
            task.meta = &e.meta;
            task.meta_policy = &o_.metadata;
            task.archive = &archive_;
            task.existing = o_.existing;
            task.durable = o_.durable;
            task.allow_replace = o_.continue_on_error;
            task.parent_fresh = parent_fresh;
            task.parent_uncompressed = parent_uncompressed(e);
            const std::uint64_t sz = task.data.size();
            auto slot = pool->submit(std::move(task));
            pending.push_back({false, false, i, sz, read_s, std::move(slot)});
            continue;
        }
        if (!pending.empty()) {
            drain_all();
            if (stopped() || rollback_mode)
                break;
        }
        pr_.set_item(it.display);
        marks_[i] |= kReached;
        if (!parent_ok(e)) {
            if (!fail(it, "parent directory could not be created")) {
                ++pr_.done_items;
                break;
            }
            ++pr_.done_items;
            continue;
        }
        bool meta_applied = false;
        if (do_file(i, e.stream, e.size, e.digest, e, &meta_applied) && it.ok) {
            ++rep_.files;
            if (e.meta.content_origin)
                ++rep_.reencoded;
            if (!meta_applied) {
                const auto t0 = std::chrono::steady_clock::now();
                apply_meta(it, e);
                pr_.add_stage_time("metadata", seconds_since(t0));
            } else {
                pr_.add_stage_time("metadata", 0.0);
            }
        }
        ++pr_.done_items;
    }
    drain_all();
    pool.reset();
    for (int pass = 1; pass <= 3 && !stopped(); ++pass) {
        for (std::size_t i = 0; i < n && !stopped(); ++i) {
            Item& it = items_[i];
            if (!it.included || (marks_[i] & kReached))
                continue;
            pr_.pause_point(stop_);
            if (stopped())
                break;
            const Entry& e = x_.entries[i];
            const bool mine = (pass == 1 && (e.type == EntryType::directory || e.type == EntryType::file ||
                                             e.type == EntryType::special)) ||
                              (pass == 2 && e.type == EntryType::hardlink) ||
                              (pass == 3 && e.type == EntryType::symlink);
            if (!mine)
                continue;
            pr_.set_item(it.display);
            marks_[i] |= kReached;
            if (it.dest.empty()) { // rejected while planning names
                ++pr_.done_items;
                continue;
            }
            if (!parent_ok(e)) {
                if (!fail(it, "parent directory could not be created"))
                    break;
                ++pr_.done_items;
                continue;
            }
            switch (e.type) {
            case EntryType::directory:
                do_directory(i);
                break;
            case EntryType::file: {
                bool meta_applied = false;
                if (do_file(i, e.stream, e.size, e.digest, e, &meta_applied) && it.ok) {
                    ++rep_.files;
                    if (e.meta.content_origin)
                        ++rep_.reencoded;
                    if (!meta_applied) {
                        const auto t0 = std::chrono::steady_clock::now();
                        apply_meta(it, e);
                        pr_.add_stage_time("metadata", seconds_since(t0));
                    } else {
                        pr_.add_stage_time("metadata", 0.0);
                    }
                }
                break;
            }
            case EntryType::hardlink:
                if (const auto hs = hardlink_step_start.find(i); hs != hardlink_step_start.end()) {
                    cur_file_step_ = hs->second;
                    r_.set_stream_step(cur_file_step_);
                }
                if (do_hardlink(i) && it.ok)
                    apply_meta(it, x_.entries[static_cast<std::size_t>(e.hardlink_target)]);
                break;
            case EntryType::symlink:
                do_link(i);
                break;
            case EntryType::special:
                warn(it, "special file (device, FIFO, or socket) not created", true);
                break;
            }
            ++pr_.done_items;
        }
    }
    if (stop_.stop_requested())
        return make_error(ErrorCode::cancelled, "cancelled");
    bool has_dir_alt_streams = false;
    if (!o_.dry_run) {
        for (std::size_t i = n; i-- > 0;) {
            const Item& it = items_[i];
            const Entry& e = x_.entries[i];
            if (it.included && it.ok && e.type == EntryType::directory && !e.meta.alt_streams.empty()) {
                has_dir_alt_streams = true;
                break;
            }
        }
    }
    if (!o_.dry_run && threads > 1 && !has_dir_alt_streams && !stopped()) {
        std::map<std::size_t, std::vector<std::size_t>, std::greater<>> by_depth;
        for (std::size_t i = n; i-- > 0;) {
            const Item& it = items_[i];
            const Entry& e = x_.entries[i];
            if (!it.included || !it.ok || e.type != EntryType::directory)
                continue;
            std::size_t depth = 0;
            for (std::uint64_t p = e.parent; p != 0; p = x_.entries[static_cast<std::size_t>(p - 1)].parent)
                ++depth;
            by_depth[depth].push_back(i);
        }
        for (const auto& [depth, group] : by_depth) {
            (void)depth;
            if (stopped())
                break;
            if (group.size() < 4) {
                for (const std::size_t idx : group) {
                    if (stopped())
                        break;
                    apply_meta(items_[idx], x_.entries[idx]);
                }
                continue;
            }
            const std::size_t nworkers = std::min<std::size_t>(std::min<unsigned>(threads, 4u), group.size());
            std::vector<std::vector<std::string>> warns(group.size());
            std::atomic<std::size_t> next_idx{0};
            std::vector<TaskHandle<void>> tasks;
            tasks.reserve(nworkers);
            for (std::size_t w = 0; w < nworkers; ++w) {
                tasks.push_back(spawn_task([&] {
                    for (;;) {
                        if (stop_.stop_requested())
                            return;
                        const std::size_t k = next_idx.fetch_add(1, std::memory_order_relaxed);
                        if (k >= group.size())
                            return;
                        const std::size_t idx = group[k];
                        warns[k] = fs::apply_metadata(items_[idx].dest, x_.entries[idx].meta,
                                                      EntryType::directory, o_.metadata);
                    }
                }));
            }
            for (auto& t : tasks)
                t.get();
            if (stop_.stop_requested())
                break;
            for (std::size_t k = 0; k < group.size(); ++k) {
                Item& it = items_[group[k]];
                for (const auto& w : warns[k])
                    warn(it, w, false);
            }
        }
    } else {
        for (std::size_t i = n; i-- > 0 && !stopped();) {
            const Item& it = items_[i];
            const Entry& e = x_.entries[i];
            if (!it.included || !it.ok || e.type != EntryType::directory)
                continue;
            if (!o_.dry_run && !e.meta.alt_streams.empty()) {
                if (const auto ds = dir_step_start.find(i); ds != dir_step_start.end())
                    cur_file_step_ = ds->second;
                if (!do_alt_streams(it, e, it.dest, false) && !o_.continue_on_error)
                    break;
            }
            apply_meta(it, e);
        }
    }
    if (stop_.stop_requested())
        return make_error(ErrorCode::cancelled, "cancelled");
    return {};
}

} // namespace

const char* item_outcome_name(ItemOutcome o) noexcept {
    switch (o) {
    case ItemOutcome::restored:
        return "restored";
    case ItemOutcome::differs:
        return "restored with differences";
    case ItemOutcome::skipped:
        return "skipped";
    case ItemOutcome::failed:
        return "failed";
    case ItemOutcome::not_reached:
        return "not reached";
    }
    return "?";
}

const char* item_outcome_key(ItemOutcome o) noexcept {
    switch (o) {
    case ItemOutcome::restored:
        return "restored";
    case ItemOutcome::differs:
        return "restored_with_differences";
    case ItemOutcome::skipped:
        return "skipped";
    case ItemOutcome::failed:
        return "failed";
    case ItemOutcome::not_reached:
        return "not_reached";
    }
    return "?";
}

std::uint64_t ExtractReport::count(ItemOutcome o) const noexcept {
    return static_cast<std::uint64_t>(
        std::count_if(items.begin(), items.end(), [o](const ItemResult& x) { return x.outcome == o; }));
}

std::vector<std::vector<std::string>> item_notes(const ExtractReport& r) {
    std::vector<std::vector<std::string>> notes(r.items.size());
    for (const auto* v : {&r.failures, &r.warnings})
        for (const auto& i : *v) {
            if (i.entry == 0)
                continue;
            // Items are in archive order, so their entry indices ascend.
            const auto it =
                std::lower_bound(r.items.begin(), r.items.end(), i.entry - 1,
                                 [](const ItemResult& x, std::uint64_t e) { return x.entry < e; });
            if (it == r.items.end() || it->entry != i.entry - 1)
                continue;
            notes[static_cast<std::size_t>(it - r.items.begin())].push_back(
                i.path == it->path ? i.message : i.path + ": " + i.message);
        }
    return notes;
}

Result<ExtractReport> extract_archive(const ExtractOptions& o, Progress& pr, const std::stop_token& stop) {
    pr.reset(JobPhase::extracting);
    PACKER_TRY_ASSIGN(archive::ArchiveReader r,
                      archive::ArchiveReader::open(o.archive, o.limits, o.password));
    const auto& x = r.index();

    // Extraction preconditions: every decoder present and every block's decode memory
    // within the limit, checked before any byte is decoded.
    if (const auto missing = r.missing_methods(); !missing.empty()) {
        std::string list;
        for (const auto& m : missing) {
            const auto* e = Registry::instance().find(m.id);
            if (!list.empty())
                list += ", ";
            list += (e ? std::string(e->info.key) : std::format("method 0x{:04x}", m.id)) + " v" +
                    std::to_string(m.version);
            if (e && e->availability != Availability::available)
                list += " (" + std::string(e->unavailable_reason) + ")";
        }
        return make_error(ErrorCode::unsupported, "this build cannot decode the archive; missing: " + list);
    }
    for (std::size_t b = 0; b < x.blocks.size(); ++b) {
        PACKER_TRY_ASSIGN(const std::uint64_t need, archive::block_decode_memory(x.blocks[b]));
        if (need > o.limits.max_block_memory)
            return make_error(ErrorCode::limit_exceeded,
                              "block " + std::to_string(b) + " needs " + std::to_string(need >> 20) +
                                  " MiB to decode; the memory limit is " +
                                  std::to_string(o.limits.max_block_memory >> 20) + " MiB");
    }
    return extract_opened(r, o, {}, pr, stop);
}

Result<ExtractReport> extract_opened(archive::ArchiveReader& r, const ExtractOptions& o,
                                     std::vector<std::uint8_t> leave_out, Progress& pr,
                                     const std::stop_token& stop) {
    PACKER_TRY_ASSIGN(const fs::FileStamp archive, r.file_stamp());
    ExtractReport rep;
    rep.dry_run = o.dry_run;
    rep.destination = o.destination;
    rep.index_warning = r.index_warning();
    pr.phase = JobPhase::extracting;
    Job job(o, pr, stop, r, archive, std::move(leave_out), rep);
    const auto s = job.run();
    job.record_items();
    rep.blocks_decoded = r.blocks_decoded();
    if (!s) {
        if (s.error().message != "stopped") {
            pr.phase = s.error().code == ErrorCode::cancelled ? JobPhase::cancelled : JobPhase::failed;
            return std::unexpected(s.error());
        }
    }
    rep.seconds = pr.elapsed_seconds();
    pr.phase = rep.ok() ? JobPhase::finished : JobPhase::failed;
    return rep;
}

void testing::set_before_commit_hook(BeforeCommitHook hook) {
    const bool enable = static_cast<bool>(hook);
    {
        std::lock_guard lock(g_before_commit_mutex);
        before_commit_hook() = std::move(hook);
    }
    g_before_commit_enabled.store(enable, std::memory_order_release);
}

void testing::set_small_write_delay(unsigned milliseconds) {
    g_small_write_delay_ms.store(milliseconds, std::memory_order_relaxed);
}

testing::SmallQueuePeak testing::last_small_queue_peak() {
    return {.bytes = g_small_queue_peak_bytes.load(std::memory_order_relaxed),
            .files = g_small_queue_peak_files.load(std::memory_order_relaxed)};
}

} // namespace packer::engine
