#include "engine/search_ahead.hpp"

#include "analysis/identify.hpp"
#include "core/async.hpp"
#include "core/hash.hpp"
#include "filesystem/file.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <utility>

namespace packer::engine {
namespace {

// Smaller files are searched faster than they are handed over.
constexpr std::uint64_t kMinFile = 512;
// The search holds a file and its inflated parts: this many times the file, for
// most. For a JPEG image Brunsli keeps the coefficients and a word for each symbol.
constexpr std::uint64_t kHeldPerByte = 8, kHeldPerJpegByte = 48;
// Text below this size has no transform that is worth reading it twice.
constexpr std::uint64_t kSmallText = 64u << 10;

std::uint64_t estimate(std::uint64_t size) {
    return size * kHeldPerByte;
}

bool looks_like_text(ByteSpan head) {
    return std::ranges::none_of(
        head, [](std::uint8_t b) { return b == 0x7F || (b < 0x20 && b != '\t' && b != '\n' && b != '\r'); });
}

// Where a search puts the streams of a file: nowhere.
class Nowhere final : public DecompositionSink {
public:
    explicit Nowhere(bool shares_parts) : shares_parts_(shares_parts) {}
    Result<std::uint64_t> store(const Bytes&, const analysis::Classification&) override { return next_++; }
    Result<std::uint64_t> derive(const StreamTransform&, Bytes, std::vector<std::uint64_t>, std::uint64_t,
                                 const Digest256&) override {
        return next_++;
    }
    bool shares_parts() const override { return shares_parts_; }

private:
    bool shares_parts_;
    std::uint64_t next_ = 0;
};

} // namespace

SearchAhead::SearchAhead(std::vector<File> files, const config::Profile& profile,
                         const OptimizerConfig& guard, bool shares_parts, std::uint32_t deadline,
                         unsigned threads, std::uint64_t budget, const std::stop_token& stop)
    : files_(std::move(files)), profile_(profile), guard_(guard), shares_parts_(shares_parts),
      deadline_(deadline), budget_(budget) {
    guard_.second_thread = false; // the threads have files of their own
    std::size_t many = 0;
    for (const File& f : files_)
        if (worthwhile(f)) {
            ++many;
            left_ += f.size;
        }
    if (threads < 2 || many < 2)
        return;
    thread_count_ = threads;
    on_stop_.emplace(stop, Wake{this});
    const auto n = std::min<std::size_t>(threads, many);
    threads_.reserve(n);
    try {
        for (std::size_t i = 0; i < n; ++i)
            threads_.push_back(start_thread([this] { work(); }));
    } catch (const std::exception&) { // no memory for threads: the caller searches the rest
        const std::lock_guard lock(m_);
        next_ = files_.size();
    }
}

SearchAhead::~SearchAhead() {
    Wake{this}();
    for (auto& t : threads_)
        t.join();
}

void SearchAhead::Wake::operator()() const {
    self->stop_.request_stop();
    {
        const std::lock_guard lock(self->m_);
    }
    self->cv_.notify_all();
}

bool SearchAhead::worthwhile(const File& f) const {
    return f.size >= kMinFile && estimate(f.size) <= budget_;
}

// What the other files hold, without the first that is not done: the caller waits
// for that one, and would need as much for it.
std::uint64_t SearchAhead::beside(std::size_t i) const {
    std::uint64_t n = 0;
    bool first = true;
    for (const auto& [at, w] : work_) {
        if (at != i && (w.done || !first))
            n += w.held;
        first = first && w.done;
    }
    return n;
}

bool SearchAhead::room_for(const File& f) const {
    return running_ + work_.size() == 0 ||
           (beside(next_) + estimate(f.size) <= budget_ &&
            (running_ == 0 || expansion_ + decomposition_budget(profile_, f.size) <=
                                  profile_.resources.max_expanded_mib << 20));
}

std::shared_ptr<Findings> SearchAhead::take(std::size_t i) {
    if (threads_.empty())
        return nullptr;
    std::unique_lock lock(m_);
    bool freed = false;
    for (auto it = work_.begin(); it != work_.end() && it->first < i;) {
        cv_.wait(lock, [&] { return it->second.done; });
        it = work_.erase(it);
        freed = true;
    }
    if (freed)
        cv_.notify_all();
    std::shared_ptr<Findings> found;
    if (next_ <= i) {
        for (; next_ <= i; ++next_)
            left_ -= worthwhile(files_[next_]) ? files_[next_].size : 0;
    } else if (const auto it = work_.find(i); it != work_.end()) {
        cv_.wait(lock, [&] { return it->second.done; });
        found = it->second.found;
    }
    return found;
}

// Counts `more` bytes for file `i`, which a thread is at work on, or less, as soon
// as there is room; at least `least` while it works. The first file that is not
// done does not wait, since the caller may wait for it. False when the job ends.
bool SearchAhead::claim(std::size_t i, std::int64_t more, std::uint64_t least) {
    std::unique_lock lock(m_);
    Work& w = work_.at(i);
    w.least = std::max(w.least, least);
    const auto wanted = [&] {
        return std::max(w.least, static_cast<std::uint64_t>(std::max<std::int64_t>(0, w.taken + more)));
    };
    cv_.wait(lock, [&] {
        return stop_.stop_requested() || wanted() <= w.held || beside(i) + wanted() <= budget_ ||
               std::ranges::find_if(work_, [](const auto& o) { return !o.second.done; })->first == i;
    });
    const bool less = wanted() < w.held;
    w.held = wanted();
    w.taken += more;
    if (less)
        cv_.notify_all();
    return !stop_.stop_requested();
}

void SearchAhead::work() {
    std::unique_lock lock(m_);
    for (;;) {
        cv_.wait(lock, [&] {
            while (next_ < files_.size() && !worthwhile(files_[next_]))
                ++next_;
            return stop_.stop_requested() || next_ == files_.size() || room_for(files_[next_]);
        });
        if (stop_.stop_requested() || next_ == files_.size())
            return;
        const std::size_t i = next_++;
        const File& f = files_[i];
        Work& w = work_[i];
        w.held = w.least = estimate(f.size);
        w.expansion = decomposition_budget(profile_, f.size);
        expansion_ += w.expansion;
        ++running_;
        // As many threads as the file is of what is left, so that it does not end last.
        const auto threads = static_cast<unsigned>((f.size * thread_count_ + left_ - 1) / left_);
        lock.unlock();
        std::shared_ptr<Findings> found;
        try {
            found = search(i, threads);
        } catch (const std::exception&) { // the caller meets the same, or has more memory
            found = nullptr;
        }
        lock.lock();
        w.held = found ? found->bytes() : 0;
        expansion_ -= w.expansion;
        left_ -= f.size;
        --running_;
        w.found = std::move(found);
        w.done = true;
        cv_.notify_all();
    }
}

std::shared_ptr<Findings> SearchAhead::search(std::size_t i, unsigned threads) {
    const File& f = files_[i];
    const auto file = fs::InputFile::open_source(*f.path);
    if (!file)
        return nullptr;
    Bytes whole(static_cast<std::size_t>(f.size));
    std::size_t have = std::min<std::size_t>(whole.size(), 4096);
    if (!file->read_exact_at(0, MutableByteSpan(whole).first(have)) ||
        (f.size < kSmallText && looks_like_text(ByteSpan(whole).first(have))))
        return nullptr;
    // As much as the caller classifies a file from.
    const std::size_t head = std::min<std::size_t>(whole.size(), 4u << 20);
    if (!file->read_exact_at(have, MutableByteSpan(whole).subspan(have, head - have)))
        return nullptr;
    const auto cls = analysis::classify(ByteSpan(whole).first(head), f.size, f.name);
    if (!stream_transform_for(profile_, cls, f.name, f.size))
        return nullptr;
    if (cls.base_format == "jpeg" && !claim(i, 0, f.size * kHeldPerJpegByte))
        return nullptr;
    const auto start = std::chrono::steady_clock::now();
    if (!file->read_exact_at(head, MutableByteSpan(whole).subspan(head)))
        return nullptr;
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (deadline_)
        deadline = start + std::chrono::seconds(deadline_);
    const Digest256 digest = Blake3::hash(whole);
    {
        const std::lock_guard lock(m_);
        if (!searched_.insert(digest).second)
            return nullptr; // the caller shares the stream of the first
    }
    auto found = std::make_shared<Findings>();
    found->watch([this, i](std::int64_t more) { claim(i, more); });
    Nowhere sink(shares_parts_);
    std::vector<TransformRecord> records;
    std::vector<SkippedCandidate> skipped;
    Decomposer d(sink, records, profile_, f.name, deadline, stop_.get_token(), f.size, threads,
                 profile_.optimization.transform_guard ? &guard_ : nullptr, &skipped);
    d.fill(*found);
    const bool done = d.put(whole, cls, &digest, 0, {}).has_value();
    found->watch({});
    return done ? found : nullptr;
}

} // namespace packer::engine
