#include "archive/reader.hpp"

#include "archive/codec.hpp"
#include "archive/pipeline.hpp"
#include "core/async.hpp"
#include "core/checked.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace packer::archive {
namespace {

Result<Bytes> read_range(const fs::InputFile& f, std::uint64_t offset, std::uint64_t size) {
    const auto n = to_size(size);
    if (!n)
        return make_error(ErrorCode::limit_exceeded, "read too large");
    Bytes buf(*n);
    PACKER_TRY_STATUS(f.read_exact_at(offset, buf));
    return buf;
}

Status check_header(const fs::InputFile& f, std::uint64_t seed, bool encrypted, std::uint64_t id,
                    const BlockDesc& d) {
    PACKER_TRY_ASSIGN(const Bytes hb, read_range(f, d.offset, kBlockHeaderSize));
    PACKER_TRY_ASSIGN(const BlockHeader bh, decode_block_header(hb, seed));
    if (bh.block_id != id || bh.stored_size != d.stored_size || bh.raw_size != (encrypted ? 0 : d.raw_size) ||
        bh.payload_checksum != d.payload_checksum)
        return make_error(ErrorCode::corrupt,
                          "block " + std::to_string(id) + ": header disagrees with index");
    return {};
}

// Decoders so slow that several blocks are decoded at once even when that
// takes more memory than reading them one at a time.
bool slow_to_decode(const BlockDesc& d) {
    return std::any_of(d.stages.begin(), d.stages.end(), [](const auto& st) {
        const MethodEntry* e = Registry::instance().find(st.method.id);
        return e && (e->info.key == "bsc" || e->info.key == "ppmd" || e->info.key == "zpaq" ||
                     e->info.key == "kanzi" || e->info.key == "bzip2");
    });
}

bool is_picture(const StreamDesc& s) {
    const StreamTransform* tf =
        s.kind == StreamKind::derived ? Registry::instance().transform(s.method.id) : nullptr;
    return tf && tf->info().key.starts_with("jpeg-");
}

// What the encoder in the inverse of a transform takes beside the bytes, where
// that is much. An xz encoder takes up to 700 MiB, as the archive tells it.
std::uint64_t encoder_memory(const StreamTransform& tf) {
    const auto key = tf.info().key;
    if (key == "xz-rebuild" || key == "lzma-rebuild")
        return UINT64_MAX;
    if (key == "zstd-rebuild" || key == "brotli-rebuild" || key == "webp-rebuild" || key == "jxl-rebuild")
        return 32ull << 20;
    return 0;
}

using DependencyFetch = std::function<Result<Bytes>(std::uint64_t stream)>;
using DecodeWatch = ArchiveReader::DecodeWatch;

// Checks a block's header against the index, its decode memory (with
// `dependency_bytes`) against the limit, and its payload checksum, then
// decodes it, after opening it with `keys` in an encrypted archive.
// Dependencies, if any, come from `fetch`.
Result<std::shared_ptr<const Bytes>> decode_one(const fs::InputFile& f, std::uint64_t seed,
                                                const ArchiveKeys* keys, std::uint64_t id, const BlockDesc& d,
                                                std::uint64_t dependency_bytes,
                                                std::uint64_t max_block_memory, const DependencyFetch& fetch,
                                                const DecodeWatch& watch, std::stop_token stop) {
    PACKER_TRY_STATUS(check_header(f, seed, keys != nullptr, id, d));
    PACKER_TRY_ASSIGN(std::uint64_t need, block_decode_memory(d));
    need = checked_add(need, dependency_bytes).value_or(UINT64_MAX); // held while the block decodes
    if (keys)
        need = checked_add(need, d.stored_size).value_or(UINT64_MAX); // the opened payload
    if (need > max_block_memory)
        return make_error(ErrorCode::limit_exceeded, "block " + std::to_string(id) + " needs " +
                                                         std::to_string(need) +
                                                         " bytes to decode, above the configured limit");
    PACKER_TRY_ASSIGN(Bytes payload, read_range(f, d.offset + kBlockHeaderSize, d.stored_size));
    if (xxh3_64(payload, seed) != d.payload_checksum)
        return make_error(ErrorCode::corrupt, "block " + std::to_string(id) + ": payload checksum mismatch");
    if (keys) {
        PACKER_TRY_ASSIGN(payload, keys->open_block(id, payload));
    }
    // Dependencies (dictionaries, delta bases) are streams held in earlier
    // blocks; validation guarantees this recursion terminates.
    std::vector<Bytes> dep_data;
    dep_data.reserve(d.dependencies.size());
    for (auto dep : d.dependencies) {
        PACKER_TRY_ASSIGN(Bytes b, fetch(dep));
        dep_data.push_back(std::move(b));
    }
    std::vector<ByteSpan> deps(dep_data.begin(), dep_data.end());
    BlockContext ctx;
    ctx.dependencies = deps;
    ctx.stop = std::move(stop);
    auto out = std::make_shared<Bytes>(static_cast<std::size_t>(d.raw_size));
    if (watch)
        watch(id, false);
    const Status decoded = decode_block(payload, d, *out, ctx);
    if (watch)
        watch(id, true);
    if (const Status& s = decoded; !s) {
        Error e = s.error();
        e.message = "block " + std::to_string(id) + ": " + e.message;
        return std::unexpected(std::move(e));
    }
    return std::shared_ptr<const Bytes>(std::move(out));
}

} // namespace

// Planned blocks are decoded in plan order by worker threads, each with its
// own handle on the archive. The caller takes them in (about) the same
// order; taking one passes over every earlier block not yet taken, whose
// memory is released (a skipped file's blocks). Anything not available
// ahead is left to the caller, which decodes it itself.
class BlockPrefetcher {
public:
    // The stream that blocks read as their dictionary: a piece of a block that reads none.
    struct Dictionary {
        std::uint64_t chunk = 0;
        ChunkDesc piece;
        BlockDesc desc; // of the block that holds it
    };
    struct Planned {
        std::uint64_t id = 0;
        BlockDesc desc;
        std::uint64_t cost = 0; // decode memory plus payload
        std::shared_ptr<const Dictionary> dictionary;
    };

    BlockPrefetcher(fs::InputFile file, std::uint64_t seed, std::shared_ptr<const ArchiveKeys> keys,
                    std::uint64_t max_block_memory, std::vector<Planned> plan, unsigned threads,
                    std::uint64_t budget, DecodeWatch watch, const std::stop_token& stop)
        : file_(std::move(file)), seed_(seed), keys_(std::move(keys)), max_block_memory_(max_block_memory),
          budget_(budget), watch_(std::move(watch)) {
        slots_.reserve(plan.size());
        for (auto& p : plan) {
            at_.emplace(p.id, slots_.size());
            slots_.push_back({std::move(p)});
        }
        on_stop_.emplace(stop, Wake{this});
        threads = std::min({threads, 256u, static_cast<unsigned>(std::max<std::size_t>(1, slots_.size()))});
        threads_.reserve(threads);
        // A thread that cannot start (out of memory, a thread limit) stops
        // decoding ahead like a failed decode: the threads started finish
        // their block and the caller decodes the rest (D-0065).
        try {
            for (unsigned i = 0; i < threads; ++i)
                threads_.push_back(start_thread([this] { work(); }));
        } catch (const std::exception&) {
            std::lock_guard lock(m_);
            off_ = true;
        }
    }
    BlockPrefetcher(const BlockPrefetcher&) = delete;
    BlockPrefetcher& operator=(const BlockPrefetcher&) = delete;
    ~BlockPrefetcher() {
        stop_.request_stop();
        {
            std::lock_guard lock(m_);
        }
        work_cv_.notify_all();
        for (auto& t : threads_)
            t.join();
    }

    // The block decoded ahead (waiting for it if it is being decoded), or
    // false when the caller has to decode it.
    bool take(std::uint64_t id, std::shared_ptr<const Bytes>& data, std::optional<Error>& err) {
        std::unique_lock lock(m_);
        const auto it = at_.find(id);
        if (it == at_.end() || it->second < passed_)
            return false;
        const std::size_t p = it->second;
        for (std::size_t q = passed_; q < p; ++q) {
            Slot& o = slots_[q];
            if (o.state == State::ready) {
                held_ -= o.plan.cost;
                o.data.reset();
                o.err.reset();
                o.state = State::gone;
            } else if (o.state == State::waiting || o.state == State::declined) {
                o.state = State::gone;
            } else if (o.state == State::decoding) {
                o.abandoned = true;
            }
        }
        passed_ = p + 1;
        Slot& s = slots_[p];
        if (s.state == State::gone) // released
            return false;
        if (s.state == State::waiting) {
            s.state = State::gone;
            work_cv_.notify_all();
            return false;
        }
        done_cv_.wait(lock, [&] { return s.state == State::ready || s.state == State::declined; });
        if (s.state == State::declined) {
            s.state = State::gone;
            return false;
        }
        data = std::move(s.data);
        err = std::move(s.err);
        s.state = State::gone;
        held_ -= s.plan.cost;
        work_cv_.notify_all();
        return true;
    }

    // The caller has the block from elsewhere: it is not kept for it here.
    void release(std::uint64_t id) {
        std::lock_guard lock(m_);
        const auto it = at_.find(id);
        if (it == at_.end() || slots_[it->second].state != State::ready)
            return;
        Slot& s = slots_[it->second];
        held_ -= s.plan.cost;
        s.data.reset();
        s.err.reset();
        s.state = State::gone;
        work_cv_.notify_all();
    }

    // Shares decoded block payloads with DerivedPrefetcher so solid blocks are
    // not decoded twice in parallel. Returns true if the block was served or
    // produced an error (data or err populated); false if the caller must
    // decode the block itself (not planned, already gone, declined, or off).
    bool fetch_for_derived(std::uint64_t id, std::shared_ptr<const Bytes>& data, std::optional<Error>& err) {
        std::unique_lock lock(m_);
        const auto it = at_.find(id);
        if (it == at_.end())
            return false;
        Slot& s = slots_[it->second];
        if (s.state == State::gone || s.state == State::declined)
            return false;
        if (s.state == State::ready) {
            data = s.data;
            err = s.err;
            return true;
        }
        if (s.state == State::decoding) {
            done_cv_.wait(lock, [&] { return s.state != State::decoding; });
            if (s.state == State::ready) {
                data = s.data;
                err = s.err;
                return true;
            }
            return false;
        }
        if (stop_.stop_requested() || off_)
            return false;
        s.state = State::decoding;
        held_ += s.plan.cost;
        lock.unlock();
        std::shared_ptr<const Bytes> decoded_data;
        std::optional<Error> decoded_err;
        bool threw = false;
        try {
            auto r = decode(s.plan);
            if (r)
                decoded_data = std::move(*r);
            else
                decoded_err = std::move(r.error());
        } catch (...) {
            threw = true;
            decoded_err = Error{ErrorCode::out_of_memory,
                                "block " + std::to_string(id) + ": out of memory during prefetch"};
        }
        lock.lock();
        if (threw || (decoded_err && decoded_err->code == ErrorCode::out_of_memory)) {
            off_ = true;
            held_ -= s.plan.cost;
            s.state = s.abandoned ? State::gone : State::declined;
            done_cv_.notify_all();
            work_cv_.notify_all();
            err = std::move(decoded_err);
            return true;
        }
        if (s.abandoned) {
            held_ -= s.plan.cost;
            s.state = State::gone;
            done_cv_.notify_all();
            work_cv_.notify_all();
        } else {
            s.data = decoded_data;
            s.err = decoded_err;
            s.state = State::ready;
            done_cv_.notify_all();
        }
        data = std::move(decoded_data);
        err = std::move(decoded_err);
        return true;
    }

private:
    // declined: decoding it threw or ran out of memory; the caller decodes it.
    enum class State : std::uint8_t { waiting, decoding, ready, declined, gone };
    struct Slot {
        Planned plan;
        State state = State::waiting;
        bool abandoned = false; // passed over while decoding
        std::shared_ptr<const Bytes> data;
        std::optional<Error> err;
    };
    struct Wake {
        BlockPrefetcher* self;
        void operator()() const {
            self->stop_.request_stop();
            {
                std::lock_guard lock(self->m_);
            }
            self->work_cv_.notify_all();
        }
    };

    Result<std::shared_ptr<const Bytes>> decode(const Planned& p) {
        const Dictionary* d = p.dictionary.get();
        return decode_one(
            file_, seed_, keys_.get(), p.id, p.desc, d ? d->piece.length : 0, max_block_memory_,
            [&](std::uint64_t) { return bytes_of(*d); }, watch_, stop_.get_token());
    }

    // The last dictionary is kept: blocks that follow each other read the same one.
    Result<Bytes> bytes_of(const Dictionary& d) {
        std::lock_guard lock(dictionary_m_);
        if (!dictionary_ || dictionary_chunk_ != d.chunk) {
            dictionary_.reset();
            PACKER_TRY_ASSIGN(const auto block, decode_one(file_, seed_, keys_.get(), d.piece.block, d.desc,
                                                           0, max_block_memory_, {}, {}, stop_.get_token()));
            const ByteSpan bytes = ByteSpan(*block).subspan(static_cast<std::size_t>(d.piece.offset),
                                                            static_cast<std::size_t>(d.piece.length));
            if (Blake3::hash(bytes) != d.piece.digest)
                return make_error(ErrorCode::verification_failed,
                                  "chunk " + std::to_string(d.chunk) + " digest mismatch");
            dictionary_.emplace(bytes.begin(), bytes.end());
            dictionary_chunk_ = d.chunk;
        }
        return *dictionary_;
    }

    void work() {
        std::unique_lock lock(m_);
        for (;;) {
            work_cv_.wait(lock, [&] {
                while (next_ < slots_.size() && slots_[next_].state != State::waiting)
                    ++next_;
                return stop_.stop_requested() || off_ || next_ >= slots_.size() || held_ == 0 ||
                       held_ + slots_[next_].plan.cost <= budget_;
            });
            if (stop_.stop_requested() || off_ || next_ >= slots_.size())
                return;
            Slot& s = slots_[next_++];
            s.state = State::decoding;
            held_ += s.plan.cost;
            lock.unlock();
            // Nothing thrown may leave the thread. On an exception or running
            // out of memory, decoding ahead stops (releasing what it held) and
            // the caller decodes this block and the rest itself, where a
            // failure is reported as usual.
            std::shared_ptr<const Bytes> decoded_data;
            std::optional<Error> decoded_err;
            bool threw = false;
            try {
                auto r = decode(s.plan);
                if (r)
                    decoded_data = std::move(*r);
                else
                    decoded_err = std::move(r.error());
            } catch (...) {
                threw = true;
            }
            lock.lock();
            if (threw || (decoded_err && decoded_err->code == ErrorCode::out_of_memory)) {
                off_ = true;
                held_ -= s.plan.cost;
                s.state = s.abandoned ? State::gone : State::declined;
                done_cv_.notify_all();
                work_cv_.notify_all();
                continue;
            }
            if (s.abandoned) {
                held_ -= s.plan.cost;
                s.state = State::gone;
                done_cv_.notify_all();
                work_cv_.notify_all();
            } else {
                s.data = std::move(decoded_data);
                s.err = std::move(decoded_err);
                s.state = State::ready;
                done_cv_.notify_all();
            }
        }
    }

    fs::InputFile file_;
    std::uint64_t seed_;
    std::shared_ptr<const ArchiveKeys> keys_;
    std::uint64_t max_block_memory_;
    std::uint64_t budget_;
    DecodeWatch watch_;
    std::vector<Slot> slots_;
    std::unordered_map<std::uint64_t, std::size_t> at_; // block id -> slot
    std::mutex m_;
    std::condition_variable work_cv_, done_cv_;
    std::size_t next_ = 0;   // next slot to decode
    std::size_t passed_ = 0; // slots below this were taken or passed over
    std::uint64_t held_ = 0; // cost of slots decoding or ready
    bool off_ = false;       // a decode threw or a thread did not start: no more decoding ahead
    std::mutex dictionary_m_;
    std::optional<Bytes> dictionary_;
    std::uint64_t dictionary_chunk_ = 0;
    std::stop_source stop_;
    std::vector<std::thread> threads_;
    std::optional<std::stop_callback<Wake>> on_stop_; // destroyed first: no wake-up after the members go
};

// Rebuilds planned derived streams (e.g. deflate-rebuild, png-unfilter) ahead of
// use on worker threads. The plan lists them in the order in which they are
// read, and a window moves along it: what the caller takes or passes over makes
// room for the next ones (D-0114). It has a file handle of its own. Blocks come
// from the sibling BlockPrefetcher (which outlives it) or from the caller where
// those have them, so that none is decoded twice.
// A thread that has no stream left to start helps with the inputs of another's,
// so the pictures of one document are rebuilt side by side too.
// What this takes does not depend on what an archive says: the results in the
// window, the blocks under them, and what the streams in work hold beside both
// have limits, and a stream above one of them is left to the caller. What
// pictures need besides their bytes stays within a limit as well; a larger one
// waits until it is the only one.
class DerivedPrefetcher {
public:
    using BlockList = std::vector<std::pair<std::uint64_t, std::shared_ptr<const Bytes>>>;
    using HeldBlocks = std::function<std::shared_ptr<const Bytes>(std::uint64_t block)>;
    struct Planned {
        std::uint64_t id = 0;
        std::size_t first = 0, last = 0; // steps that read it
        std::size_t reads = 1;
    };

    DerivedPrefetcher(fs::InputFile file, std::uint64_t seed, std::shared_ptr<const ArchiveKeys> keys,
                      std::uint64_t max_block_memory, std::shared_ptr<const Index> index,
                      std::vector<Planned> plan, std::uint64_t budget, BlockPrefetcher* ahead,
                      DecodeWatch watch)
        : file_(std::move(file)), seed_(seed), keys_(std::move(keys)), max_block_memory_(max_block_memory),
          index_(std::move(index)), plan_(std::move(plan)), max_results_(budget), max_work_(3 * budget),
          max_raw_(4 * budget), ahead_(ahead), watch_(std::move(watch)) {}
    DerivedPrefetcher(const DerivedPrefetcher&) = delete;
    DerivedPrefetcher& operator=(const DerivedPrefetcher&) = delete;
    ~DerivedPrefetcher() {
        stop_.request_stop();
        {
            std::lock_guard lock(m_);
        }
        cv_.notify_all();
        for (auto& t : threads_)
            t.join();
    }

    // Starts the threads, after the first advance(). False when there is not
    // enough for them: one stream alone, unless it holds several pictures.
    bool start(unsigned threads, const std::stop_token& stop) {
        std::size_t jobs = plan_.size() - planned_, pictures = 0;
        for (const auto& [_, s] : items_) {
            jobs += s.derived;
            pictures += s.pictures;
        }
        if (jobs == 0 || (plan_.size() < 2 && pictures < 2))
            return false;
        on_stop_.emplace(stop, Wake{this});
        thread_count_ = static_cast<unsigned>(std::min<std::size_t>({threads, 256, jobs}));
        threads_.reserve(thread_count_);
        try {
            for (unsigned i = 0; i < thread_count_; ++i)
                threads_.push_back(start_thread([this] { work(); }));
        } catch (const std::exception&) {
            std::lock_guard lock(m_);
            off_ = true;
        }
        return true;
    }

    // The caller is at `step` of the plan: drops what it passed over, and takes
    // the next streams into the window while they fit. `held` gives the blocks
    // that the caller has decoded.
    void advance(std::size_t step, const HeldBlocks& held) {
        if (passed_ < plan_.size() && plan_[passed_].last < step) {
            std::lock_guard lock(m_);
            for (; passed_ < plan_.size() && plan_[passed_].last < step; ++passed_)
                if (const auto it = items_.find(plan_[passed_].id); it != items_.end())
                    pass_over(it);
            if (planned_ < passed_) {
                planned_ = passed_;
                next_.reset();
            }
        }
        bool news = false;
        while (planned_ < plan_.size()) {
            if (!next_)
                next_ = measure(planned_);
            if (!next_) {
                ++planned_;
                continue;
            }
            std::lock_guard lock(m_);
            if (!enter(*next_, held))
                break;
            next_.reset();
            ++planned_;
            news = true;
        }
        if (planned_ == plan_.size() && !all_planned_) {
            std::lock_guard lock(m_);
            all_planned_ = true;
            news = true;
        }
        if (news)
            cv_.notify_all();
    }

    // Returns true if `sid` was served (with `data` or `err`, plus decoded leaf
    // blocks to populate the reader cache); false if the caller must rebuild.
    // One that no thread has started is rebuilt here, with the others' help.
    // The last planned read takes the result, which is not kept after it.
    bool take(std::uint64_t sid, std::shared_ptr<const Bytes>& data, std::optional<Error>& err,
              BlockList& blocks) {
        std::unique_lock lock(m_);
        const auto it = items_.find(sid);
        if (it == items_.end() || it->second.passed)
            return false;
        Item& s = it->second;
        if (s.state == State::waiting) {
            if (stop_.stop_requested() || off_) {
                waiting_.erase(s.rank);
                s.state = State::declined;
            } else {
                rebuild_planned(lock, s);
            }
        }
        cv_.wait(lock, [&] { return s.state == State::ready || s.state == State::declined; });
        if (s.state == State::declined) {
            remove(it);
            return false;
        }
        blocks.reserve(s.blocks.size());
        for (const auto bid : s.blocks)
            if (const Block& b = blocks_.at(bid); b.data)
                blocks.emplace_back(bid, b.data);
        if (s.reads > 1) {
            --s.reads;
            data = s.data;
            err = s.err;
        } else {
            data = std::move(s.data);
            err = std::move(s.err);
            remove(it);
        }
        return true;
    }

    // A block that the caller is about to decode. When a stream of the window
    // reads it too, one of both decodes it: `data` is set when a thread here did,
    // and otherwise the threads wait for what the caller puts there.
    class Claim {
    public:
        Claim(DerivedPrefetcher* p, std::uint64_t id) : p_(p), id_(id) {
            if (!p_)
                return;
            std::unique_lock lock(p_->m_);
            const auto it = p_->blocks_.find(id);
            if (it == p_->blocks_.end()) {
                p_ = nullptr;
                return;
            }
            Block& b = it->second;
            ++b.users;
            p_->cv_.wait(lock, [&] { return b.state != BlockState::decoding; });
            if (b.state == BlockState::done) {
                data = b.data;
                p_->leave(id);
                p_ = nullptr;
            } else {
                b.state = BlockState::decoding;
            }
        }
        Claim(const Claim&) = delete;
        Claim& operator=(const Claim&) = delete;
        ~Claim() {
            if (!p_)
                return;
            {
                std::lock_guard lock(p_->m_);
                Block& b = p_->blocks_.at(id_);
                b.state = data ? BlockState::done : BlockState::waiting;
                b.data = data;
                p_->leave(id_);
            }
            p_->cv_.notify_all();
        }
        std::shared_ptr<const Bytes> data;

    private:
        DerivedPrefetcher* p_;
        std::uint64_t id_;
    };

private:
    enum class State : std::uint8_t { waiting, running, ready, declined };
    // What is started first takes longest: pictures, then the largest output.
    struct Rank {
        std::uint64_t picture_bytes = 0, size = 0;
        std::size_t at = 0; // in the plan
        std::uint64_t work = 0;
        friend bool operator<(const Rank& a, const Rank& b) {
            return std::tie(b.picture_bytes, b.size, a.at) < std::tie(a.picture_bytes, a.size, b.at);
        }
    };
    // A planned stream in the window.
    struct Item {
        State state = State::waiting;
        bool passed = false; // the caller went on without it while it was rebuilt
        std::size_t reads = 1;
        Rank rank;
        std::size_t derived = 0, pictures = 0; // streams under it, with itself; pictures in it
        std::uint64_t encoders = 0;            // see encoder_memory()
        std::uint64_t raw = 0;                 // of its blocks
        std::vector<std::uint64_t> blocks;
        std::shared_ptr<const Bytes> data;
        std::optional<Error> err;
    };
    using Items = std::unordered_map<std::uint64_t, Item>;
    enum class BlockState : std::uint8_t { waiting, decoding, done };
    struct Block {
        std::size_t users = 0; // streams of the window that read it
        BlockState state = BlockState::waiting;
        std::shared_ptr<const Bytes> data;
        std::optional<Error> err;
    };
    // The derived inputs of a stream that is being rebuilt, the largest first.
    struct Group {
        struct Input {
            std::uint64_t id = 0;
            std::uint64_t size = 0;
            std::size_t at = 0; // among all inputs
            Result<Bytes> bytes = Bytes{};
        };
        std::vector<Input> inputs;
        std::size_t next = 0, running = 0;
        std::uint64_t left = 0; // bytes of those that no thread has taken
        bool threw = false;
    };
    // What the coefficients of pictures may take together, inside documents and
    // for files that are pictures.
    struct PictureLimit {
        std::uint64_t most = 0;
        std::uint64_t held = 0;
        std::uint64_t turns = 0; // asked for
        std::uint64_t turn = 0;  // the next to get its share
    };
    static constexpr std::uint64_t kPictureMemory = 24ull << 20;
    static constexpr std::uint64_t kPhotoMemory = 160ull << 20;
    static constexpr std::uint64_t kSharedInputs = 256ull << 10; // inputs of fewer bytes are not shared out
    struct Wake {
        DerivedPrefetcher* self;
        void operator()() const {
            self->stop_.request_stop();
            {
                std::lock_guard lock(self->m_);
            }
            self->cv_.notify_all();
        }
    };

    const StreamDesc& stream(std::uint64_t id) const { return index_->streams[static_cast<std::size_t>(id)]; }
    const BlockDesc& block(std::uint64_t id) const { return index_->blocks[static_cast<std::size_t>(id)]; }

    // The planned stream at `at` with what it takes, or nothing when it is left to the caller.
    std::optional<Item> measure(std::size_t at) const {
        Item s;
        s.reads = plan_[at].reads;
        s.rank.at = at;
        s.rank.size = stream(plan_[at].id).size;
        std::unordered_set<std::uint64_t> seen;
        if (!add_need(plan_[at].id, true, s, seen))
            return std::nullopt;
        s.rank.work += std::min(s.encoders, max_work_ - s.rank.work);
        return s;
    }

    // Adds what a stream under `s` holds while that is rebuilt, counted once for
    // each use. Every stream and chunk counts for something, so that a walk over a
    // crafted index ends.
    bool add_need(std::uint64_t id, bool top, Item& s, std::unordered_set<std::uint64_t>& seen) const {
        const auto add = [&](std::uint64_t bytes) {
            s.rank.work = checked_add(s.rank.work, bytes).value_or(UINT64_MAX);
            return s.rank.work <= max_work_;
        };
        const StreamDesc& d = stream(id);
        if (!add(128))
            return false;
        if (d.kind == StreamKind::derived) {
            const auto& reg = Registry::instance();
            const StreamTransform* tf = reg.transform(d.method.id);
            if (!tf || !reg.can_decode(d.method.id, d.method.version) || !add(d.size))
                return false;
            s.encoders = std::max(s.encoders, encoder_memory(*tf));
            ++s.derived;
            if (!top && is_picture(d)) {
                ++s.pictures;
                s.rank.picture_bytes += d.size;
            }
            return std::ranges::all_of(d.inputs,
                                       [&](std::uint64_t in) { return add_need(in, false, s, seen); });
        }
        if (!is_slice(d) && !add(d.size))
            return false;
        for (const auto& r : d.chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                const std::uint64_t bid = index_->chunks[static_cast<std::size_t>(c)].block;
                if (!add(8))
                    return false;
                if ((!s.blocks.empty() && s.blocks.back() == bid) || !seen.insert(bid).second)
                    continue;
                const BlockDesc& b = block(bid);
                if (!b.dependencies.empty())
                    return false;
                const auto decode = block_decode_memory(b);
                const auto need = decode ? checked_add(*decode, keys_ ? b.stored_size : 0) : std::nullopt;
                if (!need || *need > max_block_memory_ || b.raw_size > max_raw_ - s.raw)
                    return false;
                s.raw += b.raw_size;
                s.blocks.push_back(bid);
            }
        return true;
    }

    // Takes a stream into the window. False when there is no room for it now.
    bool enter(Item& s, const HeldBlocks& held) {
        std::uint64_t raw = 0;
        for (const auto bid : s.blocks)
            if (!blocks_.contains(bid))
                raw += block(bid).raw_size;
        if (results_ + s.rank.size > max_results_ || raw_ + raw > max_raw_)
            return false;
        for (const auto bid : s.blocks) {
            Block& b = blocks_[bid];
            if (b.users++ != 0)
                continue;
            raw_ += block(bid).raw_size;
            b.data = held(bid);
            if (b.data)
                b.state = BlockState::done;
        }
        results_ += s.rank.size;
        const Rank rank = s.rank;
        items_.emplace(plan_[rank.at].id, std::move(s));
        waiting_.insert(rank);
        return true;
    }

    void leave(std::uint64_t bid) {
        const auto it = blocks_.find(bid);
        if (--it->second.users != 0)
            return;
        raw_ -= block(bid).raw_size;
        blocks_.erase(it);
    }

    void remove(Items::iterator it) {
        for (const auto bid : it->second.blocks)
            leave(bid);
        results_ -= it->second.rank.size;
        items_.erase(it);
    }

    void pass_over(Items::iterator it) {
        Item& s = it->second;
        if (s.state == State::running) {
            s.passed = true;
            return;
        }
        if (s.state == State::waiting)
            waiting_.erase(s.rank);
        remove(it);
    }

    Result<std::shared_ptr<const Bytes>> get_block(std::uint64_t bid) {
        Block* b = nullptr;
        {
            std::unique_lock lock(m_);
            b = &blocks_.at(bid);
            cv_.wait(lock, [b] { return b->state != BlockState::decoding; });
            if (b->state == BlockState::done) {
                if (b->err)
                    return std::unexpected(*b->err);
                return b->data;
            }
            b->state = BlockState::decoding;
        }
        std::shared_ptr<const Bytes> data;
        std::optional<Error> err;
        bool threw = false;
        if (!ahead_ || !ahead_->fetch_for_derived(bid, data, err)) {
            data.reset();
            err.reset();
            try {
                auto r = decode_one(file_, seed_, keys_.get(), bid, block(bid), 0, max_block_memory_, {},
                                    watch_, stop_.get_token());
                if (r)
                    data = std::move(*r);
                else
                    err = std::move(r.error());
            } catch (...) {
                threw = true;
                err = Error{ErrorCode::out_of_memory,
                            "block " + std::to_string(bid) + ": out of memory during prefetch"};
            }
        }
        {
            std::lock_guard lock(m_);
            if (threw || (err && err->code == ErrorCode::out_of_memory))
                off_ = true;
            b->data = data;
            b->err = err;
            b->state = BlockState::done;
        }
        cv_.notify_all();
        if (err)
            return std::unexpected(*err);
        return data;
    }

    // An input of a transform: its bytes where the decoded block holds them in
    // one chunk, else rebuilt.
    struct Input {
        ByteSpan bytes;
        std::shared_ptr<const Bytes> owner;
    };
    static bool is_slice(const StreamDesc& s) {
        return s.kind == StreamKind::stored && s.chunks.size() == 1 && s.chunks[0].count == 1;
    }
    Result<Input> read_input(std::uint64_t id) {
        if (const StreamDesc& s = stream(id); is_slice(s))
            return read_chunk(s.chunks[0].first);
        PACKER_TRY_ASSIGN(Bytes b, rebuild_one(id));
        Input in;
        in.owner = std::make_shared<const Bytes>(std::move(b));
        in.bytes = *in.owner;
        return in;
    }

    Result<Input> read_chunk(std::uint64_t c) {
        const ChunkDesc& ch = index_->chunks[static_cast<std::size_t>(c)];
        PACKER_TRY_ASSIGN(auto blk, get_block(ch.block));
        const ByteSpan slice =
            ByteSpan(*blk).subspan(static_cast<std::size_t>(ch.offset), static_cast<std::size_t>(ch.length));
        if (Blake3::hash(slice) != ch.digest)
            return make_error(ErrorCode::verification_failed,
                              "chunk " + std::to_string(c) + " digest mismatch");
        return Input{slice, std::move(blk)};
    }

    // `threads`: for a planned stream, those that have nothing else to do.
    Result<Bytes> rebuild_one(std::uint64_t id, std::optional<unsigned> threads = std::nullopt) {
        if (stop_.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const StreamDesc& s = stream(id);
        Bytes out;
        if (s.kind == StreamKind::stored) {
            out.reserve(static_cast<std::size_t>(s.size));
            for (const auto& r : s.chunks) {
                for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                    if (stop_.stop_requested())
                        return make_error(ErrorCode::cancelled, "cancelled");
                    PACKER_TRY_ASSIGN(const Input in, read_chunk(c));
                    out.insert(out.end(), in.bytes.begin(), in.bytes.end());
                }
            }
            return out;
        }
        const StreamTransform* tf = Registry::instance().transform(s.method.id);
        Group group;
        for (std::size_t i = 0; i < s.inputs.size(); ++i) {
            const StreamDesc& in = stream(s.inputs[i]);
            if (in.kind == StreamKind::derived) {
                group.left += in.size;
                group.inputs.push_back({s.inputs[i], in.size, i});
            }
        }
        if (group.inputs.size() < 2 || group.left < kSharedInputs)
            group.inputs.clear();
        else
            rebuild_together(group);
        std::vector<Input> parts;
        parts.reserve(s.inputs.size());
        auto shared = group.inputs.begin();
        for (std::size_t i = 0; i < s.inputs.size(); ++i) {
            if (shared == group.inputs.end() || shared->at != i) {
                PACKER_TRY_ASSIGN(Input part, read_input(s.inputs[i]));
                parts.push_back(std::move(part));
                continue;
            }
            if (!shared->bytes)
                return std::unexpected(std::move(shared->bytes.error()));
            Input part;
            part.owner = std::make_shared<const Bytes>(std::move(*shared->bytes));
            part.bytes = *part.owner;
            parts.push_back(std::move(part));
            ++shared;
        }
        std::vector<ByteSpan> spans;
        spans.reserve(parts.size());
        for (const Input& part : parts)
            spans.push_back(part.bytes);
        TransformContext ctx;
        ctx.stop = stop_.get_token();
        ctx.threads = threads.value_or(1);
        ctx.method_version = s.method.version;
        auto need = tf->working_memory(spans);
        // A JPEG XL file does not say what it needs. Small ones are taken four at a time.
        if (threads && !need && s.size <= (4ull << 20))
            need = kPhotoMemory / 4;
        const PictureMemory memory(*this, threads ? photos_ : pictures_, need);
        PACKER_TRY_ASSIGN(out, tf->inverse(spans, s.params, s.size, ctx));
        if (out.size() != s.size)
            return make_error(ErrorCode::verification_failed,
                              "stream " + std::to_string(id) +
                                  ": reconstructed size differs from the recorded size");
        if (Blake3::hash(out) != s.digest)
            return make_error(ErrorCode::verification_failed,
                              "stream " + std::to_string(id) +
                                  ": reconstructed bytes fail digest verification");
        return out;
    }

    // Holds a share of a PictureLimit while a stream is rebuilt. Shares are given
    // out in the order asked for, so that a large one does not wait for all others.
    class PictureMemory {
    public:
        PictureMemory(DerivedPrefetcher& p, PictureLimit& limit, std::optional<std::uint64_t> need)
            : p_(p), limit_(limit), bytes_(std::min(need.value_or(limit.most), limit.most)) {
            if (bytes_ == 0)
                return;
            std::unique_lock lock(p_.m_);
            const std::uint64_t turn = limit_.turns++;
            p_.cv_.wait(lock, [&] { return limit_.turn == turn && limit_.held + bytes_ <= limit_.most; });
            limit_.held += bytes_;
            ++limit_.turn;
            p_.cv_.notify_all();
        }
        PictureMemory(const PictureMemory&) = delete;
        PictureMemory& operator=(const PictureMemory&) = delete;
        ~PictureMemory() {
            if (bytes_ == 0)
                return;
            {
                std::lock_guard lock(p_.m_);
                limit_.held -= bytes_;
            }
            p_.cv_.notify_all();
        }

    private:
        DerivedPrefetcher& p_;
        PictureLimit& limit_;
        std::uint64_t bytes_;
    };

    // Rebuilds the inputs of `g`, which threads without work help with.
    void rebuild_together(Group& g) {
        std::ranges::stable_sort(g.inputs, std::greater{}, &Group::Input::size);
        std::unique_lock lock(m_);
        groups_.push_back(&g);
        cv_.notify_all();
        while (g.next < g.inputs.size())
            rebuild_input(lock, g);
        cv_.wait(lock, [&] { return g.running == 0; });
        if (g.threw)
            throw std::bad_alloc();
        std::ranges::sort(g.inputs, {}, &Group::Input::at);
    }

    void rebuild_input(std::unique_lock<std::mutex>& lock, Group& g) {
        Group::Input& in = g.inputs[g.next++];
        g.left -= in.size;
        if (g.next == g.inputs.size())
            std::erase(groups_, &g);
        ++g.running;
        lock.unlock();
        bool threw = false;
        try {
            in.bytes = rebuild_one(in.id);
        } catch (...) {
            threw = true;
        }
        lock.lock();
        g.threw = g.threw || threw;
        --g.running;
        cv_.notify_all();
    }

    // Rebuilds a planned stream that is waiting. It gets the threads that have no
    // stream of their own, so that a few large ones are as fast as one by one.
    void rebuild_planned(std::unique_lock<std::mutex>& lock, Item& s) {
        const std::uint64_t sid = plan_[s.rank.at].id;
        waiting_.erase(s.rank);
        s.state = State::running;
        ++running_;
        work_ += s.rank.work;
        const auto threads =
            static_cast<unsigned>(std::max<std::size_t>(1, thread_count_ / (running_ + waiting_.size())));
        lock.unlock();
        std::shared_ptr<const Bytes> data;
        std::optional<Error> err;
        bool threw = false;
        try {
            auto r = rebuild_one(sid, threads);
            if (r)
                data = std::make_shared<const Bytes>(std::move(*r));
            else
                err = std::move(r.error());
        } catch (...) {
            threw = true;
        }
        lock.lock();
        if (threw || (err && (err->code == ErrorCode::out_of_memory || err->code == ErrorCode::cancelled))) {
            if (threw || err->code == ErrorCode::out_of_memory)
                off_ = true;
            s.state = State::declined;
        } else {
            s.data = std::move(data);
            s.err = std::move(err);
            s.state = State::ready;
        }
        --running_;
        work_ -= s.rank.work;
        if (s.passed)
            remove(items_.find(sid));
        cv_.notify_all();
    }

    // The next waiting stream for which there is room beside those in work.
    Item* next_to_start() {
        for (const Rank& r : waiting_)
            if (running_ == 0 || work_ + r.work <= max_work_)
                return &items_.at(plan_[r.at].id);
        return nullptr;
    }

    void work() {
        std::unique_lock lock(m_);
        for (;;) {
            Item* next = nullptr;
            cv_.wait(lock, [&] {
                next = next_to_start();
                return stop_.stop_requested() || off_ || !groups_.empty() || next ||
                       (all_planned_ && waiting_.empty() && running_ == 0);
            });
            if (stop_.stop_requested() || off_)
                return;
            if (!groups_.empty())
                rebuild_input(lock, **std::ranges::max_element(groups_, {}, &Group::left));
            else if (next)
                rebuild_planned(lock, *next);
            else
                return;
        }
    }

    fs::InputFile file_;
    std::uint64_t seed_;
    std::shared_ptr<const ArchiveKeys> keys_;
    std::uint64_t max_block_memory_;
    std::shared_ptr<const Index> index_;
    std::vector<Planned> plan_;
    std::uint64_t max_results_, max_work_, max_raw_;
    BlockPrefetcher* ahead_ = nullptr;
    DecodeWatch watch_;
    // Only the caller's thread uses these.
    std::size_t passed_ = 0;   // planned streams before this one are read or skipped
    std::size_t planned_ = 0;  // those before this one have been in the window, or are left to the caller
    std::optional<Item> next_; // measured, and waiting for room
    unsigned thread_count_ = 0;
    std::mutex m_;
    std::condition_variable cv_;
    Items items_;
    std::set<Rank> waiting_;
    std::unordered_map<std::uint64_t, Block> blocks_;
    std::uint64_t results_ = 0, raw_ = 0; // bytes of the streams in the window and of their blocks
    std::uint64_t work_ = 0;              // what those in work hold
    std::size_t running_ = 0;             // planned streams being rebuilt
    bool all_planned_ = false;
    std::vector<Group*> groups_; // those with inputs that no thread has taken
    PictureLimit pictures_{kPictureMemory}, photos_{kPhotoMemory};
    bool off_ = false;
    std::stop_source stop_;
    std::vector<std::thread> threads_;
    std::optional<std::stop_callback<Wake>> on_stop_;
};

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
ArchiveReader::ArchiveReader(ArchiveReader&&) noexcept = default;
ArchiveReader& ArchiveReader::operator=(ArchiveReader&&) noexcept = default;
ArchiveReader::~ArchiveReader() = default;

Result<ArchiveReader> ArchiveReader::open(const std::filesystem::path& path, const ReadLimits& limits,
                                          const PasswordSource& password) {
    ArchiveReader r;
    r.limits_ = limits;
    PACKER_TRY_ASSIGN(r.file_, fs::InputFile::open(path));
    PACKER_TRY_ASSIGN(const fs::FileStamp st, r.file_.stamp());
    const std::uint64_t size = st.size;
    if (size < kHeaderSize + kTrailerSize)
        return make_error(ErrorCode::corrupt, "archive: file too small");
    PACKER_TRY_ASSIGN(const Bytes hb, read_range(r.file_, 0, kHeaderSize));
    PACKER_TRY_ASSIGN(r.header_, decode_header(hb));
    PACKER_TRY_ASSIGN(const Bytes tb, read_range(r.file_, size - kTrailerSize, kTrailerSize));
    PACKER_TRY_ASSIGN(r.trailer_, decode_trailer(tb));
    const Trailer& t = r.trailer_;
    if (t.archive_size != size)
        return make_error(ErrorCode::corrupt, "archive: recorded size " + std::to_string(t.archive_size) +
                                                  " differs from file size " + std::to_string(size) +
                                                  " (truncated or extended)");
    if (t.uuid != r.header_.uuid)
        return make_error(ErrorCode::corrupt, "archive: header and trailer identifiers differ");
    r.seed_ = uuid_seed(r.header_.uuid);
    const std::uint64_t begin = data_begin(r.header_.mandatory_features);
    std::uint32_t segment_log = 0;
    if (size < begin + kTrailerSize)
        return make_error(ErrorCode::corrupt, "archive: file too small");
    if (r.header_.mandatory_features & mandatory::encryption) {
        PACKER_TRY_ASSIGN(const Bytes eb, read_range(r.file_, kHeaderSize, kEncryptionRecordSize));
        PACKER_TRY_ASSIGN(const EncryptionRecord rec, decode_encryption_record(eb, r.seed_));
        if (!password)
            return make_error(ErrorCode::authentication_failed,
                              "the archive is encrypted; a password is needed");
        PACKER_TRY_ASSIGN(const SecretBytes pw, password());
        PACKER_TRY_ASSIGN(ArchiveKeys k,
                          ArchiveKeys::open(pw.view(), rec, r.header_.uuid, limits.max_kdf_memory));
        r.keys_ = std::make_shared<const ArchiveKeys>(std::move(k));
        r.encryption_record_ = rec;
        segment_log = rec.segment_log;
    }
    const std::uint64_t index_area_end = size - kTrailerSize;
    auto record_ok = [&](std::uint64_t off) {
        return off >= begin && t.index_record_size >= kIndexHeaderSize &&
               range_within(off, t.index_record_size, index_area_end);
    };
    if (!record_ok(t.primary_index_offset))
        return make_error(ErrorCode::corrupt, "archive: index offset out of range");
    if (t.secondary_index_offset != 0 &&
        (!record_ok(t.secondary_index_offset) ||
         t.secondary_index_offset < t.primary_index_offset + t.index_record_size))
        return make_error(ErrorCode::corrupt, "archive: secondary index offset out of range");
    const std::uint64_t max_raw = std::min(limits.max_index_raw, limits::max_index_raw);

    auto load_index = [&](std::uint64_t off) -> Result<Index> {
        PACKER_TRY_ASSIGN(const Bytes rec, read_range(r.file_, off, t.index_record_size));
        PACKER_TRY_ASSIGN(Index idx, decode_index_record(rec, r.seed_, max_raw, r.keys_.get()));
        PACKER_TRY_STATUS(validate_index(idx, begin, t.primary_index_offset));
        if (idx.mandatory_features != r.header_.mandatory_features)
            return make_error(ErrorCode::corrupt, "index: feature bits differ from header");
        return idx;
    };
    auto primary = load_index(t.primary_index_offset);
    if (primary) {
        r.index_ = std::make_shared<const Index>(std::move(*primary));
    } else if (t.secondary_index_offset != 0 && primary.error().code == ErrorCode::corrupt) {
        auto secondary = load_index(t.secondary_index_offset);
        if (!secondary)
            return std::unexpected(primary.error());
        r.index_ = std::make_shared<const Index>(std::move(*secondary));
        r.index_warning_ =
            "primary index unusable (" + primary.error().message + "); using the secondary copy";
    } else {
        return std::unexpected(primary.error());
    }
    if (const std::uint64_t refs = chunk_references(*r.index_); refs > limits.max_chunk_references)
        return make_error(
            ErrorCode::limit_exceeded,
            std::format("index: its streams make {} chunk references, more than the limit of {} (a "
                        "crafted index can repeat references without bound)",
                        refs, limits.max_chunk_references));
    PACKER_TRY_ASSIGN(r.graph_, StreamGraph::build(*r.index_));
    if (r.keys_)
        r.encryption_overhead_ = archive::encryption_overhead(*r.index_, t, segment_log);
    return r;
}

Result<ArchiveReader> ArchiveReader::open_salvaged(fs::InputFile file, Header header, Trailer trailer,
                                                   Index index, std::shared_ptr<const ArchiveKeys> keys,
                                                   const ReadLimits& limits, std::string index_warning) {
    ArchiveReader r;
    r.file_ = std::move(file);
    r.header_ = header;
    r.trailer_ = trailer;
    r.seed_ = uuid_seed(header.uuid);
    r.keys_ = std::move(keys);
    r.limits_ = limits;
    r.index_warning_ = std::move(index_warning);
    r.index_ = std::make_shared<const Index>(std::move(index));
    if (const std::uint64_t refs = chunk_references(*r.index_); refs > limits.max_chunk_references)
        return make_error(
            ErrorCode::limit_exceeded,
            std::format("index: its streams make {} chunk references, more than the limit of {}", refs,
                        limits.max_chunk_references));
    PACKER_TRY_ASSIGN(r.graph_, StreamGraph::build(*r.index_));
    return r;
}

Status ArchiveReader::check_index_copy() const {
    const Trailer& t = trailer_;
    if (t.secondary_index_offset == 0 || !index_warning_.empty())
        return {};
    constexpr std::uint64_t kChunk = 1u << 20;
    for (std::uint64_t done = 0; done < t.index_record_size; done += kChunk) {
        const std::uint64_t n = std::min(kChunk, t.index_record_size - done);
        PACKER_TRY_ASSIGN(const Bytes a, read_range(file_, t.primary_index_offset + done, n));
        PACKER_TRY_ASSIGN(const Bytes b, read_range(file_, t.secondary_index_offset + done, n));
        if (a != b)
            return make_error(
                ErrorCode::corrupt,
                std::format("the index copy differs from the index at byte {} of the record; one of "
                            "them is damaged (the archive restores from the index in use)",
                            done + static_cast<std::uint64_t>(
                                       std::mismatch(a.begin(), a.end(), b.begin()).first - a.begin())));
    }
    return {};
}

Status ArchiveReader::check_reconstruction(std::uint64_t id) const {
    if (id >= index_->streams.size())
        return make_error(ErrorCode::corrupt, "stream id out of range");
    if (index_->streams[static_cast<std::size_t>(id)].kind != StreamKind::derived)
        return {};
    if (const auto peak = graph_.peak_memory(id); peak > limits_.max_whole_stream)
        return make_error(ErrorCode::limit_exceeded,
                          "stream " + std::to_string(id) + ": reconstruction needs " + std::to_string(peak) +
                              " bytes in memory (limit " + std::to_string(limits_.max_whole_stream) + ")");
    if (const auto out = graph_.expanded_bytes(id); out > limits_.max_reconstruction_bytes)
        return make_error(ErrorCode::limit_exceeded,
                          "stream " + std::to_string(id) + ": reconstruction produces " +
                              std::to_string(out) + " bytes (limit " +
                              std::to_string(limits_.max_reconstruction_bytes) + ")");
    return {};
}

std::vector<MethodRef> ArchiveReader::missing_methods() const {
    std::vector<MethodRef> out;
    const auto& reg = Registry::instance();
    for (const auto& m : index_->required_methods)
        if (!reg.can_decode(m.id, m.version))
            out.push_back(m);
    return out;
}

Result<Bytes> ArchiveReader::read_block_payload(std::uint64_t id) const {
    if (id >= index_->blocks.size())
        return make_error(ErrorCode::invalid_argument, "block id out of range");
    const BlockDesc& d = index_->blocks[static_cast<std::size_t>(id)];
    PACKER_TRY_STATUS(check_header(file_, seed_, keys_ != nullptr, id, d));
    const std::uint64_t need =
        keys_ ? checked_add(d.stored_size, d.stored_size).value_or(UINT64_MAX) : d.stored_size;
    if (need > limits_.max_block_memory)
        return make_error(ErrorCode::limit_exceeded, "block " + std::to_string(id) + " payload needs " +
                                                         std::to_string(need) +
                                                         " bytes, above the configured limit");
    PACKER_TRY_ASSIGN(Bytes payload, read_range(file_, d.offset + kBlockHeaderSize, d.stored_size));
    if (xxh3_64(payload, seed_) != d.payload_checksum)
        return make_error(ErrorCode::corrupt, "block " + std::to_string(id) + ": payload checksum mismatch");
    if (keys_) {
        PACKER_TRY_ASSIGN(payload, keys_->open_block(id, payload));
    }
    return payload;
}

Result<Bytes> ArchiveReader::peek_block_payload(std::uint64_t id, std::uint64_t bytes) const {
    if (id >= index_->blocks.size())
        return make_error(ErrorCode::invalid_argument, "block id out of range");
    if (keys_)
        return Bytes{};
    const BlockDesc& d = index_->blocks[static_cast<std::size_t>(id)];
    return read_range(file_, d.offset + kBlockHeaderSize, std::min(bytes, d.stored_size));
}

Status ArchiveReader::check_block(std::uint64_t id) {
    if (id >= index_->blocks.size())
        return make_error(ErrorCode::invalid_argument, "block id out of range");
    return check_header(file_, seed_, keys_ != nullptr, id, index_->blocks[static_cast<std::size_t>(id)]);
}

Status ArchiveReader::check_block_payload(std::uint64_t id) {
    PACKER_TRY_STATUS(check_block(id));
    const BlockDesc& d = index_->blocks[static_cast<std::size_t>(id)];
    Xxh3Stream h(seed_);
    Bytes buf(static_cast<std::size_t>(std::min<std::uint64_t>(d.stored_size, 4u << 20)));
    for (std::uint64_t off = 0; off < d.stored_size;) {
        const std::size_t n =
            static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), d.stored_size - off));
        PACKER_TRY_STATUS(
            file_.read_exact_at(d.offset + kBlockHeaderSize + off, MutableByteSpan(buf).first(n)));
        h.update(ByteSpan(buf).first(n));
        off += n;
    }
    if (h.digest() != d.payload_checksum)
        return make_error(ErrorCode::corrupt, "block " + std::to_string(id) + ": payload checksum mismatch");
    return {};
}

Result<std::shared_ptr<const Bytes>> ArchiveReader::load_block(std::uint64_t id, std::stop_token stop) {
    if (id >= index_->blocks.size())
        return make_error(ErrorCode::invalid_argument, "block id out of range");
    const BlockDesc& d = index_->blocks[static_cast<std::size_t>(id)];
    std::uint64_t dependency_bytes = 0;
    for (auto dep : d.dependencies)
        dependency_bytes = checked_add(dependency_bytes, index_->streams[static_cast<std::size_t>(dep)].size)
                               .value_or(UINT64_MAX);
    return decode_one(
        file_, seed_, keys_.get(), id, d, dependency_bytes, limits_.max_block_memory,
        [&](std::uint64_t dep) { return stream_bytes(dep, stop); }, watch_, stop);
}

void ArchiveReader::cache_drop(std::uint64_t id) {
    const auto it = cache_.find(id);
    if (it == cache_.end())
        return;
    cache_used_ -= it->second.data->size();
    if (!last_step_.empty())
        expiry_.erase({last_step_[static_cast<std::size_t>(id)], it->second.used, id});
    lru_.erase(it->second.recent);
    cache_.erase(it);
}

// The held block that leaves a full cache: the longest unused one that no later
// step reads, or else the longest unused one.
std::uint64_t ArchiveReader::cache_victim() {
    ++expiry_checks_;
    std::uint64_t victim = lru_.back();
    if (last_step_.empty())
        return victim;
    // cache_put has dropped the blocks of earlier steps, which leaves those that
    // no planned step reads (0) and those of the current one.
    std::uint64_t used = UINT64_MAX;
    for (const std::size_t step : {std::size_t{0}, cur_step_ + 1}) {
        const auto it = expiry_.lower_bound({step, 0, 0});
        if (it == expiry_.end())
            continue;
        ++expiry_checks_;
        if (it->last_step == step && it->used < used) {
            victim = it->block;
            used = it->used;
        }
    }
    return victim;
}

void ArchiveReader::cache_put(std::uint64_t id, std::shared_ptr<const Bytes> data) {
    const std::uint64_t sz = data->size();
    if (sz > limits_.block_cache_bytes)
        return;
    // Blocks whose last planned reader is an earlier step.
    for (auto it = expiry_.lower_bound({1, 0, 0}); it != expiry_.end() && it->last_step <= cur_step_;) {
        ++expiry_checks_;
        cache_drop((it++)->block);
    }
    while (cache_used_ + sz > limits_.block_cache_bytes && !lru_.empty())
        cache_drop(cache_victim());
    // Everything that allocates comes before the first change, so that a failure
    // leaves the three containers in step.
    std::list<std::uint64_t> recent{id};
    std::set<Expiry> expiry;
    if (!last_step_.empty())
        expiry.insert({last_step_[static_cast<std::size_t>(id)], use_clock_ + 1, id});
    cache_.emplace(id, HeldBlock{std::move(data), recent.begin(), ++use_clock_});
    lru_.splice(lru_.begin(), recent);
    expiry_.merge(expiry);
    cache_used_ += sz;
}

Result<std::shared_ptr<const Bytes>> ArchiveReader::block(std::uint64_t id, std::stop_token stop) {
    if (auto it = cache_.find(id); it != cache_.end()) {
        HeldBlock& held = it->second;
        if (held.recent != lru_.begin()) {
            lru_.splice(lru_.begin(), lru_, held.recent);
            const std::uint64_t before = std::exchange(held.used, ++use_clock_);
            if (!last_step_.empty()) {
                auto entry = expiry_.extract({last_step_[static_cast<std::size_t>(id)], before, id});
                entry.value().used = held.used;
                expiry_.insert(std::move(entry));
            }
        }
        return held.data;
    }
    std::shared_ptr<const Bytes> data;
    {
        DerivedPrefetcher::Claim claim(derived_ahead_.get(), id);
        std::optional<Error> ahead_err;
        const bool taken = ahead_ && ahead_->take(id, data, ahead_err);
        if (claim.data) {
            data = claim.data;
        } else if (taken) {
            if (ahead_err)
                return std::unexpected(std::move(*ahead_err));
        } else {
            auto loaded = load_block(id, std::move(stop));
            if (!loaded)
                return loaded;
            data = std::move(*loaded);
        }
        claim.data = data;
    }
    ++blocks_decoded_;
    cache_put(id, data);
    return data;
}

// Per stream: it is rebuilt from more than 16 MiB of stored bytes, and from
// more than four times its own size (D-0094).
static std::vector<bool> bulky_streams(const Index& x) {
    constexpr std::uint64_t kBulkInputs = 16ull << 20;
    std::vector<std::uint64_t> stored(x.streams.size(), 0);
    std::vector<bool> bulky(x.streams.size(), false);
    for (std::size_t sid = 0; sid < x.streams.size(); ++sid) {
        const StreamDesc& s = x.streams[sid];
        if (s.kind != StreamKind::derived) {
            stored[sid] = s.size;
            continue;
        }
        for (const auto in : s.inputs)
            if (in < sid)
                stored[sid] =
                    checked_add(stored[sid], stored[static_cast<std::size_t>(in)]).value_or(UINT64_MAX);
        bulky[sid] = stored[sid] > kBulkInputs && stored[sid] / 4 > s.size;
    }
    return bulky;
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> stream_positions(const Index& x) {
    constexpr auto kNone = std::pair<std::uint64_t, std::uint64_t>{~std::uint64_t{0}, 0};
    std::vector<std::pair<std::uint64_t, std::uint64_t>> pos(x.streams.size(), kNone);
    for (std::size_t sid = 0; sid < x.streams.size(); ++sid) {
        const StreamDesc& s = x.streams[sid];
        if (s.kind == StreamKind::stored) {
            for (const auto& r : s.chunks)
                if (r.count > 0 && r.first < x.chunks.size()) {
                    const ChunkDesc& c = x.chunks[static_cast<std::size_t>(r.first)];
                    pos[sid] = {c.block, c.offset};
                    break;
                }
        } else {
            for (const auto in : s.inputs)
                if (in < sid)
                    pos[sid] = std::min(pos[sid], pos[static_cast<std::size_t>(in)]);
        }
    }
    const std::vector<bool> bulky = bulky_streams(x);
    for (std::size_t sid = 0; sid < pos.size(); ++sid)
        if (pos[sid] == kNone)
            pos[sid] = {0, 0};
        else if (bulky[sid])
            pos[sid].first += x.blocks.size();
    return pos;
}

std::vector<std::uint64_t> ArchiveReader::read_order(std::span<const std::uint64_t> streams) const {
    std::vector<std::uint64_t> out;
    std::vector<bool> block_seen(index_->blocks.size()), stream_seen(index_->streams.size());
    // Validation bounds derived-stream nesting and dependency chains, so the
    // recursion is shallow; a stream visited once has all its blocks seen.
    auto visit = [&](auto&& self, std::uint64_t id) -> void {
        if (id >= index_->streams.size() || stream_seen[static_cast<std::size_t>(id)])
            return;
        stream_seen[static_cast<std::size_t>(id)] = true;
        const StreamDesc& s = index_->streams[static_cast<std::size_t>(id)];
        if (s.kind == StreamKind::derived) {
            for (auto in : s.inputs)
                self(self, in);
            return;
        }
        for (const auto& r : s.chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                const std::uint64_t b = index_->chunks[static_cast<std::size_t>(c)].block;
                if (block_seen[static_cast<std::size_t>(b)])
                    continue;
                block_seen[static_cast<std::size_t>(b)] = true;
                const BlockDesc& d = index_->blocks[static_cast<std::size_t>(b)];
                for (auto dep : d.dependencies)
                    self(self, dep);
                out.push_back(b);
            }
    };
    for (const auto id : streams)
        visit(visit, id);
    return out;
}

void ArchiveReader::decode_ahead(const std::vector<std::uint64_t>& blocks, unsigned threads,
                                 std::uint64_t budget, const std::stop_token& stop) {
    derived_ahead_.reset();
    ahead_.reset();
    rebuild_threads_ = std::max(1u, threads);
    rebuild_budget_ = std::min<std::uint64_t>(budget, 64ull << 20);
    if (threads == 0 || blocks.empty())
        return;
    // Of a stream that Packer stored as a dictionary, which is a small block of its own. A delta base may be
    // larger and is left to the caller, like every block that reads one.
    constexpr std::uint64_t kLargestDictionary = 1ull << 20;
    std::unordered_map<std::uint64_t, std::shared_ptr<const BlockPrefetcher::Dictionary>> dictionaries;
    auto dictionary_of = [&](const BlockDesc& d) -> std::shared_ptr<const BlockPrefetcher::Dictionary> {
        if (d.dependencies.size() != 1)
            return nullptr;
        const auto [it, fresh] = dictionaries.try_emplace(d.dependencies[0]);
        const StreamDesc& s = index_->streams[static_cast<std::size_t>(d.dependencies[0])];
        if (!fresh || s.kind != StreamKind::stored || s.chunks.size() != 1 || s.chunks[0].count != 1)
            return it->second;
        const ChunkDesc& piece = index_->chunks[static_cast<std::size_t>(s.chunks[0].first)];
        const BlockDesc& held = index_->blocks[static_cast<std::size_t>(piece.block)];
        if (held.dependencies.empty() && held.raw_size <= kLargestDictionary)
            it->second = std::make_shared<BlockPrefetcher::Dictionary>(
                BlockPrefetcher::Dictionary{s.chunks[0].first, piece, held});
        return it->second;
    };
    std::vector<BlockPrefetcher::Planned> plan;
    plan.reserve(blocks.size());
    for (const auto id : blocks) {
        if (id >= index_->blocks.size())
            continue;
        const BlockDesc& d = index_->blocks[static_cast<std::size_t>(id)];
        const auto dictionary = dictionary_of(d);
        const auto decode = block_decode_memory(d);
        const auto need = decode ? checked_add(*decode, (keys_ ? d.stored_size : 0) + // the opened payload
                                                            (dictionary ? dictionary->piece.length : 0))
                                 : std::nullopt;
        if (id < on_demand_.size() && on_demand_[static_cast<std::size_t>(id)] && !slow_to_decode(d))
            continue;
        // Anything the caller would refuse or that reads other dependencies is left to it.
        if (!d.dependencies.empty() || !need || *need > limits_.max_block_memory)
            continue;
        plan.push_back({id, d, checked_add(*need, d.stored_size).value_or(UINT64_MAX), dictionary});
    }
    if (plan.empty())
        return;
    auto file = fs::InputFile::open(file_.path());
    if (!file)
        return; // decoded on demand, as without a plan
    ahead_ = std::make_unique<BlockPrefetcher>(std::move(*file), seed_, keys_, limits_.max_block_memory,
                                               std::move(plan), threads, budget, watch_, stop);
}

void ArchiveReader::prefetch_derived(std::span<const std::uint64_t> streams, unsigned threads,
                                     std::uint64_t budget, const std::stop_token& stop) {
    derived_ahead_.reset();
    if (threads <= 1)
        return;
    // A stream is kept for the reads that follow its first within so many steps.
    constexpr std::size_t kKeptFor = 64;
    std::vector<DerivedPrefetcher::Planned> plan;
    std::unordered_map<std::uint64_t, std::size_t> at;
    for (std::size_t step = 0; step < streams.size(); ++step) {
        const std::uint64_t sid = streams[step];
        if (sid >= index_->streams.size())
            continue;
        const StreamDesc& s = index_->streams[static_cast<std::size_t>(sid)];
        if (s.kind != StreamKind::derived || s.size > budget || bulk_streams_.contains(sid) ||
            !check_reconstruction(sid))
            continue;
        const auto [it, fresh] = at.emplace(sid, plan.size());
        if (fresh)
            plan.push_back({sid, step, step, 1});
        else if (auto& p = plan[it->second]; step - p.first <= kKeptFor) {
            ++p.reads;
            p.last = step;
        }
    }
    if (plan.empty())
        return;
    auto file = fs::InputFile::open(file_.path());
    if (!file)
        return;
    derived_ahead_ =
        std::make_unique<DerivedPrefetcher>(std::move(*file), seed_, keys_, limits_.max_block_memory, index_,
                                            std::move(plan), budget, ahead_.get(), watch_);
    move_window();
    if (derived_ahead_ && !derived_ahead_->start(threads, stop))
        derived_ahead_.reset();
}

void ArchiveReader::move_window() {
    if (cur_step_ != 0)
        return;
    try {
        derived_ahead_->advance(cur_step_, [this](std::uint64_t id) {
            const auto it = cache_.find(id);
            return it == cache_.end() ? nullptr : it->second.data;
        });
    } catch (const std::bad_alloc&) {
        derived_ahead_.reset(); // the caller rebuilds the rest
    }
}

void ArchiveReader::set_stream_step(std::size_t step) {
    cur_step_ = step;
    if (derived_ahead_)
        move_window();
}

void ArchiveReader::plan_streams(std::span<const std::uint64_t> streams) {
    last_step_.clear();
    expiry_.clear();
    cur_step_ = 0;
    bulky_.clear();
    bulk_streams_.clear();
    large_buffers_ = false;
    on_demand_.assign(index_->blocks.size(), false);
    if (streams.empty() || index_->blocks.empty())
        return;
    last_step_.assign(index_->blocks.size(), 0);
    // Per stream: the highest 1-based step index that reads it.
    std::vector<std::size_t> s_last(index_->streams.size(), 0);
    for (std::size_t step = 0; step < streams.size(); ++step) {
        const std::uint64_t sid = streams[step];
        if (sid < s_last.size())
            s_last[static_cast<std::size_t>(sid)] = step + 1;
    }
    bulky_ = bulky_streams(*index_);
    std::vector<bool> bulk = bulky_;
    for (std::size_t sid = 0; sid < bulk.size(); ++sid) {
        bulk[sid] = bulk[sid] && s_last[sid] != 0;
        if (bulk[sid])
            bulk_streams_.insert(sid);
    }
    large_buffers_ = !bulk_streams_.empty();
    for (std::size_t sid = index_->streams.size(); sid-- > 0;) {
        if (s_last[sid] == 0)
            continue;
        const StreamDesc& s = index_->streams[sid];
        if (s.kind == StreamKind::derived) {
            large_buffers_ = large_buffers_ || std::ranges::any_of(s.inputs, [&](std::uint64_t in) {
                                 return in < sid && is_picture(index_->streams[static_cast<std::size_t>(in)]);
                             });
            for (const auto in : s.inputs)
                if (in < sid) {
                    s_last[static_cast<std::size_t>(in)] =
                        std::max(s_last[static_cast<std::size_t>(in)], s_last[sid]);
                    if (bulk[sid])
                        bulk[static_cast<std::size_t>(in)] = true;
                }
        } else {
            for (const auto& r : s.chunks)
                for (std::uint64_t c = r.first; c < r.first + r.count && c < index_->chunks.size(); ++c) {
                    const std::uint64_t b = index_->chunks[static_cast<std::size_t>(c)].block;
                    if (b < last_step_.size()) {
                        last_step_[static_cast<std::size_t>(b)] =
                            std::max(last_step_[static_cast<std::size_t>(b)], s_last[sid]);
                        if (bulk[sid] && s.size > (8ull << 20))
                            on_demand_[static_cast<std::size_t>(b)] = true;
                    }
                }
        }
    }
    // Dependency streams (dictionaries / delta bases) stay live through the
    // last block that reads them.
    for (std::size_t b = index_->blocks.size(); b-- > 0;) {
        if (last_step_[b] == 0)
            continue;
        for (const auto dep : index_->blocks[b].dependencies) {
            auto mark_dep = [&](auto&& self, std::uint64_t sid) -> void {
                if (sid >= index_->streams.size())
                    return;
                const StreamDesc& s = index_->streams[static_cast<std::size_t>(sid)];
                if (s.kind == StreamKind::derived) {
                    for (const auto in : s.inputs)
                        self(self, in);
                    return;
                }
                for (const auto& r : s.chunks)
                    for (std::uint64_t c = r.first; c < r.first + r.count && c < index_->chunks.size(); ++c) {
                        const std::uint64_t db = index_->chunks[static_cast<std::size_t>(c)].block;
                        if (db < last_step_.size())
                            last_step_[static_cast<std::size_t>(db)] =
                                std::max(last_step_[static_cast<std::size_t>(db)], last_step_[b]);
                    }
            };
            mark_dep(mark_dep, dep);
        }
    }
    for (const auto& [id, held] : cache_)
        expiry_.insert({last_step_[static_cast<std::size_t>(id)], held.used, id});
}

// A derived stream reconstructed ahead of use, or null. The blocks it was made
// from go to the cache when a later step reads them.
Result<std::shared_ptr<const Bytes>> ArchiveReader::take_derived(std::uint64_t id) {
    std::shared_ptr<const Bytes> data;
    std::optional<Error> err;
    DerivedPrefetcher::BlockList blocks;
    if (!derived_ahead_ || !derived_ahead_->take(id, data, err, blocks))
        return std::shared_ptr<const Bytes>{};
    ++streams_ahead_;
    for (auto& [bid, block] : blocks) {
        if (ahead_)
            ahead_->release(bid);
        if (!block || cache_.contains(bid))
            continue;
        ++blocks_decoded_;
        const std::size_t last = bid < last_step_.size() ? last_step_[static_cast<std::size_t>(bid)] : 0;
        if (last == 0 || last > cur_step_ + 1)
            cache_put(bid, std::move(block));
    }
    move_window();
    if (err)
        return std::unexpected(std::move(*err));
    return data;
}

Status ArchiveReader::read_stream(std::uint64_t id, const ByteSink& sink, const std::stop_token& stop) {
    if (id >= index_->streams.size())
        return make_error(ErrorCode::corrupt, "stream id out of range");
    const StreamDesc& s = index_->streams[static_cast<std::size_t>(id)];
    if (s.kind == StreamKind::derived) {
        PACKER_TRY_STATUS(check_reconstruction(id));
        PACKER_TRY_ASSIGN(const auto ahead, take_derived(id));
        if (ahead)
            return sink(*ahead);
        readers_.clear();
        if (bulk_streams_.contains(id)) {
            std::unordered_set<std::uint64_t> seen;
            if (!count_readers(id, seen))
                readers_.clear();
        }
        PACKER_TRY_ASSIGN(const Bytes data, stream_bytes(id, stop));
        return sink(data);
    }
    for (const auto& r : s.chunks) {
        for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const ChunkDesc& ch = index_->chunks[static_cast<std::size_t>(c)];
            ++chunk_lookups_;
            PACKER_TRY_ASSIGN(const auto blk, block(ch.block, stop));
            const ByteSpan slice = ByteSpan(*blk).subspan(static_cast<std::size_t>(ch.offset),
                                                          static_cast<std::size_t>(ch.length));
            if (Blake3::hash(slice) != ch.digest)
                return make_error(ErrorCode::verification_failed,
                                  "chunk " + std::to_string(c) + " digest mismatch");
            PACKER_TRY_STATUS(sink(slice));
        }
    }
    return {};
}

Result<Bytes> ArchiveReader::stream_bytes(std::uint64_t id, const std::stop_token& stop) {
    PACKER_TRY_STATUS(check_reconstruction(id));
    PACKER_TRY_ASSIGN(const auto ahead, take_derived(id));
    if (ahead)
        return *ahead;
    return rebuild(id, stop);
}

// Counts, for each block, the stored streams under `stream` that read it.
// False when a stream is reached twice: its blocks are then read twice.
bool ArchiveReader::count_readers(std::uint64_t stream, std::unordered_set<std::uint64_t>& seen) {
    if (!seen.insert(stream).second)
        return false;
    const StreamDesc& s = index_->streams[static_cast<std::size_t>(stream)];
    if (s.kind == StreamKind::derived)
        return std::all_of(s.inputs.begin(), s.inputs.end(),
                           [&](std::uint64_t in) { return count_readers(in, seen); });
    std::unordered_set<std::uint64_t> blocks;
    for (const auto& r : s.chunks)
        for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
            if (blocks.insert(index_->chunks[static_cast<std::size_t>(c)].block).second)
                ++readers_[index_->chunks[static_cast<std::size_t>(c)].block];
    return true;
}

// A stored input has read `block` for the last time.
void ArchiveReader::done_reading(std::uint64_t block) {
    const auto it = readers_.find(block);
    if (it == readers_.end() || --it->second != 0)
        return;
    readers_.erase(it);
    if (block < last_step_.size() && last_step_[static_cast<std::size_t>(block)] <= cur_step_ + 1)
        cache_drop(block);
}

// The inputs of a derived stream. A stored input is read range by range from
// the decoded blocks, without a copy where a range lies in one of them, so
// its whole size is never needed on top of theirs. A derived input is rebuilt
// at its first use and kept. Reads that move forward resume where the last one
// ended; nothing is stored per chunk, because an index may repeat a range often.
class ArchiveReader::InputParts final : public PartSource {
    using Leaves = std::unordered_map<std::uint64_t, PartView>;

public:
    InputParts(ArchiveReader& reader, const std::vector<std::uint64_t>& inputs, const std::stop_token& stop)
        : reader_(reader), stop_(stop) {
        parts_.reserve(inputs.size());
        for (const auto in : inputs)
            parts_.push_back({in, {}, {}, {}});
    }
    InputParts(const InputParts&) = delete;
    InputParts& operator=(const InputParts&) = delete;
    ~InputParts() override {
        for (const Part& p : parts_)
            for (std::size_t i = p.uses_passed; i < p.last_use.size(); ++i)
                reader_.done_reading(p.last_use[i].second);
    }

    std::size_t count() const override { return parts_.size(); }
    std::uint64_t size(std::size_t part) const override { return desc(parts_[part].id).size; }

    Result<PartView> read(std::size_t part, std::uint64_t offset, std::uint64_t length) override {
        Part& p = parts_[part];
        if (length == 0)
            return PartView{};
        if (desc(p.id).kind == StreamKind::derived) {
            PACKER_TRY_STATUS(rebuild(p));
            return PartView{ByteSpan(*p.rebuilt)
                                .subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(length)),
                            p.rebuilt};
        }
        start(p);
        PartView out;
        std::uint64_t held = 0; // the block `out` views
        for (std::uint64_t done = 0; done < length;) {
            if (stop_.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            if (!seek(p, offset + done))
                return make_error(ErrorCode::corrupt, "stream ends before its recorded size");
            const std::uint64_t id = chunk_at(p, p.cursor);
            const ChunkDesc& ch = reader_.index_->chunks[static_cast<std::size_t>(id)];
            // The bytes read so far are copied when they end in another block, so
            // that block can go before this one is decoded.
            if (out.owner && ch.block != held) {
                out.copy.reserve(static_cast<std::size_t>(length));
                out.copy.assign(out.bytes.begin(), out.bytes.end());
                out.bytes = out.copy;
                out.owner.reset();
            }
            held = ch.block;
            PACKER_TRY_ASSIGN(auto blk, reader_.block(ch.block, stop_));
            p.loaded = ch.block;
            const ByteSpan whole = ByteSpan(*blk).subspan(static_cast<std::size_t>(ch.offset),
                                                          static_cast<std::size_t>(ch.length));
            if (!checked_.contains(id)) {
                if (Blake3::hash(whole) != ch.digest)
                    return make_error(ErrorCode::verification_failed,
                                      "chunk " + std::to_string(id) + " digest mismatch");
                checked_.insert(id);
            }
            const std::uint64_t from = offset + done - p.cursor.at;
            const std::uint64_t n = std::min(ch.length - from, length - done);
            const ByteSpan piece = whole.subspan(static_cast<std::size_t>(from), static_cast<std::size_t>(n));
            if (done == 0) {
                out.bytes = piece;
                out.owner = std::move(blk);
            } else if (out.owner == blk && out.bytes.data() + out.bytes.size() == piece.data()) {
                out.bytes = {out.bytes.data(), out.bytes.size() + piece.size()};
            } else {
                if (out.owner) {
                    out.copy.reserve(static_cast<std::size_t>(length));
                    out.copy.assign(out.bytes.begin(), out.bytes.end());
                    out.owner.reset();
                }
                out.copy.insert(out.copy.end(), piece.begin(), piece.end());
                out.bytes = out.copy;
            }
            done += n;
        }
        if (offset + length == size(part))
            (void)seek(p, offset + length); // its last block is read
        return out;
    }

    PartRun run(std::size_t part, std::uint64_t offset, std::uint64_t limit) override {
        Part& p = parts_[part];
        if (desc(p.id).kind == StreamKind::derived)
            return {limit, !p.rebuilt};
        start(p);
        PartRun out;
        if (!seek(p, offset))
            return out;
        const auto& ranges = desc(p.id).chunks;
        std::uint64_t block = 0, end = 0; // where the run goes on
        for (Cursor cur = p.cursor; out.length < limit && cur.range < ranges.size();) {
            if (cur.chunk >= ranges[cur.range].count) {
                ++cur.range;
                cur.chunk = 0;
                continue;
            }
            const ChunkDesc& ch = reader_.index_->chunks[static_cast<std::size_t>(chunk_at(p, cur))];
            if (out.length == 0) {
                block = ch.block;
                out.loads = p.loaded != ch.block;
                out.length = cur.at + ch.length - offset;
            } else if (ch.block == block && ch.offset == end) {
                out.length += ch.length;
            } else {
                break;
            }
            end = ch.offset + ch.length;
            cur.at += ch.length;
            ++cur.chunk;
        }
        out.length = std::min(out.length, limit);
        return out;
    }

    // Rebuilds the derived inputs that are not bulky, before any part is read.
    Status rebuild_small() {
        rebuild_together();
        for (Part& p : parts_)
            if (is_small(p))
                PACKER_TRY_STATUS(rebuild(p));
        return {};
    }

    // Rebuilds derived inputs that are not bulky side by side (D-0102). The
    // caller's thread reads the stored streams under them, in order, and other
    // threads run the transforms. There is room for all of it within the budget
    // before it is read. An input that fails or needs more than the budget is
    // left to rebuild().
    void rebuild_together() {
        constexpr std::uint64_t kWorthwhile = 256ull << 10; // of rebuilt bytes in all
        constexpr std::uint64_t kBatch = 2ull << 20;        // small inputs share a thread
        const std::uint64_t budget = reader_.rebuild_budget_;
        std::uint64_t bytes = 0;
        std::size_t inputs = 0;
        for (const Part& p : parts_)
            if (is_small(p)) {
                bytes += desc(p.id).size;
                ++inputs;
            }
        if (reader_.rebuild_threads_ < 2 || inputs < 2 || bytes < kWorthwhile || budget < kBatch)
            return;
        struct Batch {
            std::vector<Part*> parts{};
            std::shared_ptr<Leaves> leaves = std::make_shared<Leaves>();
            std::uint64_t need = 0;
            TaskHandle<std::vector<std::shared_ptr<const Bytes>>> task{};
        };
        std::deque<Batch> running;
        Batch batch; // the next to run
        std::uint64_t held = 0;
        auto finish_first = [&] {
            Batch done = std::move(running.front());
            running.pop_front();
            auto rebuilt = done.task.get();
            for (std::size_t i = 0; i < rebuilt.size(); ++i) {
                reader_.inputs_shared_ += rebuilt[i] != nullptr;
                done.parts[i]->rebuilt = std::move(rebuilt[i]);
            }
            held -= done.need;
        };
        auto run_batch = [&] {
            if (batch.parts.empty())
                return;
            if (running.size() >= reader_.rebuild_threads_)
                finish_first();
            std::vector<std::uint64_t> ids;
            ids.reserve(batch.parts.size());
            for (const Part* p : batch.parts)
                ids.push_back(p->id);
            batch.task = spawn_task([&index = *reader_.index_, ids = std::move(ids),
                                     leaves = std::move(batch.leaves), stop = stop_] {
                std::vector<std::shared_ptr<const Bytes>> out(ids.size());
                try {
                    for (std::size_t i = 0; i < ids.size(); ++i)
                        if (auto b = rebuild_from(index, ids[i], *leaves, stop))
                            out[i] = std::make_shared<const Bytes>(std::move(*b));
                } catch (const std::bad_alloc&) {
                    out.clear(); // left to rebuild()
                }
                return out;
            });
            held += batch.need;
            running.push_back(std::exchange(batch, Batch{}));
        };
        auto make_room = [&](std::uint64_t need) {
            if (batch.need + need > budget)
                run_batch();
            while (held + batch.need + need > budget)
                finish_first();
        };
        for (Part& p : parts_) {
            if (stop_.stop_requested())
                break;
            std::uint64_t need = 0;
            if (!is_small(p) || !add_need(p.id, need))
                continue;
            make_room(need);
            Leaves leaves;
            if (!gather(p.id, leaves, need))
                continue;
            make_room(need);
            batch.parts.push_back(&p);
            batch.leaves->merge(leaves);
            batch.need += need;
            if (batch.need >= kBatch)
                run_batch();
        }
        run_batch();
        while (!running.empty())
            finish_first();
    }

private:
    struct Cursor {
        std::size_t range = 0;
        std::uint64_t chunk = 0;  // within the range
        std::uint64_t at = 0;     // where that chunk begins in the stream
        std::uint64_t passed = 0; // chunks before it
    };
    struct Part {
        std::uint64_t id = 0;
        Cursor cursor{};
        std::shared_ptr<const Bytes> rebuilt{};
        // While the reader counts readers: the last chunk that reads each block,
        // in reading order, as {chunk, block}, and how many of them are passed.
        std::vector<std::pair<std::uint64_t, std::uint64_t>> last_use{};
        std::size_t uses_passed = 0;
        bool started = false;
        std::optional<std::uint64_t> loaded{}; // the block read last
    };

    const StreamDesc& desc(std::uint64_t id) const {
        return reader_.index_->streams[static_cast<std::size_t>(id)];
    }
    std::uint64_t chunk_at(const Part& p, const Cursor& cur) const {
        return desc(p.id).chunks[cur.range].first + cur.chunk;
    }

    // Whether it is a derived input that holds little while it is rebuilt.
    bool is_small(const Part& p) const {
        return desc(p.id).kind == StreamKind::derived &&
               (reader_.bulky_.empty() || !reader_.bulky_[static_cast<std::size_t>(p.id)]);
    }

    // Adds up what the stored streams under a derived one take, and what the
    // streams rebuilt from them do. False when it cannot be rebuilt or needs more
    // than the budget.
    bool add_need(std::uint64_t id, std::uint64_t& need) const {
        const StreamDesc& s = desc(id);
        const auto& reg = Registry::instance();
        const std::uint64_t budget = reader_.rebuild_budget_;
        const std::uint64_t most = std::min(reader_.limits_.max_whole_stream, budget);
        if (s.size > most || !reg.transform(s.method.id) || !reg.can_decode(s.method.id, s.method.version))
            return false;
        need += 2 * s.size;
        std::uint64_t total = 0;
        for (const auto in : s.inputs) {
            const StreamDesc& d = desc(in);
            if (d.size > most - total)
                return false;
            total += d.size;
            if (d.kind != StreamKind::derived)
                need += d.size;
            else if (!add_need(in, need))
                return false;
            if (need > budget)
                return false;
        }
        return need <= budget;
    }

    // Reads the stored streams under a derived one. They tell how much more
    // pictures need. False when that is not known or too much, and when a stream
    // cannot be read.
    bool gather(std::uint64_t id, Leaves& leaves, std::uint64_t& need) {
        const StreamDesc& s = desc(id);
        std::vector<ByteSpan> stored;
        InputParts own(reader_, s.inputs, stop_);
        for (std::size_t i = 0; i < s.inputs.size(); ++i) {
            const std::uint64_t in = s.inputs[i];
            if (desc(in).kind == StreamKind::derived) {
                if (!gather(in, leaves, need))
                    return false;
                continue;
            }
            auto it = leaves.find(in);
            if (it == leaves.end()) {
                auto view = own.read(i, 0, own.size(i));
                if (!view)
                    return false;
                view->keep_only_bytes();
                it = leaves.emplace(in, std::move(*view)).first;
            }
            stored.push_back(it->second.bytes);
        }
        if (stored.size() != s.inputs.size())
            stored.clear(); // some are not rebuilt yet
        const auto more = Registry::instance().transform(s.method.id)->working_memory(stored);
        if (!more || *more > reader_.rebuild_budget_ - need)
            return false;
        need += *more;
        return true;
    }

    // A derived stream from the stored streams under it, or nothing.
    static std::optional<Bytes> rebuild_from(const Index& index, std::uint64_t id, const Leaves& leaves,
                                             const std::stop_token& stop) {
        const StreamDesc& s = index.streams[static_cast<std::size_t>(id)];
        std::vector<Bytes> derived;
        derived.reserve(s.inputs.size());
        std::vector<ByteSpan> parts;
        for (const auto in : s.inputs) {
            if (index.streams[static_cast<std::size_t>(in)].kind != StreamKind::derived) {
                parts.push_back(leaves.at(in).bytes);
                continue;
            }
            auto b = rebuild_from(index, in, leaves, stop);
            if (!b)
                return std::nullopt;
            derived.push_back(std::move(*b));
            parts.push_back(derived.back());
        }
        TransformContext ctx;
        ctx.stop = stop;
        ctx.method_version = s.method.version;
        auto out = Registry::instance().transform(s.method.id)->inverse(parts, s.params, s.size, ctx);
        if (!out || out->size() != s.size || Blake3::hash(*out) != s.digest)
            return std::nullopt;
        return std::move(*out);
    }

    Status rebuild(Part& p) {
        if (p.rebuilt)
            return {};
        PACKER_TRY_ASSIGN(Bytes b, reader_.rebuild(p.id, stop_));
        p.rebuilt = std::make_shared<const Bytes>(std::move(b));
        return {};
    }

    // Before the first read of a stored part: finds the last use of each block.
    void start(Part& p) {
        if (std::exchange(p.started, true) || reader_.readers_.empty())
            return;
        std::uint64_t at = 0;
        std::unordered_map<std::uint64_t, std::uint64_t> last;
        for (const auto& r : desc(p.id).chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                last[reader_.index_->chunks[static_cast<std::size_t>(c)].block] = at++;
        p.last_use.reserve(last.size());
        for (const auto& [block, chunk] : last)
            p.last_use.emplace_back(chunk, block);
        std::sort(p.last_use.begin(), p.last_use.end());
    }

    // Moves the cursor to the chunk that holds `offset`. The blocks that the
    // passed chunks were the last to read may go. False at the end of the part.
    bool seek(Part& p, std::uint64_t offset) {
        const auto& ranges = desc(p.id).chunks;
        Cursor& cur = p.cursor;
        if (offset < cur.at)
            cur = {};
        while (cur.range < ranges.size()) {
            if (cur.chunk >= ranges[cur.range].count) {
                ++cur.range;
                cur.chunk = 0;
                continue;
            }
            const ChunkDesc& ch = reader_.index_->chunks[static_cast<std::size_t>(chunk_at(p, cur))];
            if (offset < cur.at + ch.length)
                return true;
            if (p.uses_passed < p.last_use.size() && p.last_use[p.uses_passed].first == cur.passed) {
                ++p.uses_passed;
                reader_.done_reading(ch.block);
            }
            cur.at += ch.length;
            ++cur.chunk;
            ++cur.passed;
        }
        return false;
    }

    ArchiveReader& reader_;
    const std::stop_token& stop_;
    std::vector<Part> parts_;
    std::unordered_set<std::uint64_t> checked_;
};

Result<Bytes> ArchiveReader::rebuild(std::uint64_t id, const std::stop_token& stop) {
    if (stop.stop_requested())
        return make_error(ErrorCode::cancelled, "cancelled");
    if (id >= index_->streams.size())
        return make_error(ErrorCode::corrupt, "stream id out of range");
    const StreamDesc& s = index_->streams[static_cast<std::size_t>(id)];
    if (s.size > limits_.max_whole_stream)
        return make_error(ErrorCode::limit_exceeded,
                          "stream " + std::to_string(id) + " exceeds the in-memory reconstruction limit");
    Bytes out;
    if (s.kind == StreamKind::stored) {
        out.reserve(static_cast<std::size_t>(s.size));
        PACKER_TRY_STATUS(read_stream(
            id,
            [&](ByteSpan b) -> Status {
                out.insert(out.end(), b.begin(), b.end());
                return {};
            },
            stop));
        return out;
    }
    const auto& reg = Registry::instance();
    const StreamTransform* tf = reg.transform(s.method.id);
    if (!tf || !reg.can_decode(s.method.id, s.method.version)) {
        const auto* e = reg.find(s.method.id);
        return make_error(ErrorCode::unsupported,
                          "stream transform " + (e ? std::string(e->info.key) : std::to_string(s.method.id)) +
                              " is not available in this build" +
                              (e && e->availability != Availability::available
                                   ? " (" + std::string(e->unavailable_reason) + ")"
                                   : std::string()));
    }
    std::uint64_t total = 0;
    for (auto in : s.inputs) {
        const auto t = checked_add(total, index_->streams[static_cast<std::size_t>(in)].size);
        if (!t || *t > limits_.max_whole_stream)
            return make_error(ErrorCode::limit_exceeded, "transform inputs exceed the in-memory limit");
        total = *t;
    }
    InputParts parts(*this, s.inputs, stop);
    // The small inputs come first, so that the blocks they lie in are gone when
    // the large one is read.
    if (!bulky_.empty() && bulky_[static_cast<std::size_t>(id)])
        PACKER_TRY_STATUS(parts.rebuild_small());
    else
        parts.rebuild_together();
    TransformContext ctx;
    ctx.stop = stop;
    ctx.threads = rebuild_threads_;
    ctx.method_version = s.method.version;
    PACKER_TRY_ASSIGN(out, tf->inverse_from(parts, s.params, s.size, ctx));
    if (out.size() != s.size)
        return make_error(ErrorCode::verification_failed,
                          "stream " + std::to_string(id) +
                              ": reconstructed size differs from the recorded size");
    if (Blake3::hash(out) != s.digest)
        return make_error(ErrorCode::verification_failed,
                          "stream " + std::to_string(id) + ": reconstructed bytes fail digest verification");
    return out;
}

} // namespace packer::archive
