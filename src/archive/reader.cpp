#include "archive/reader.hpp"

#include "archive/codec.hpp"
#include "archive/pipeline.hpp"
#include "core/async.hpp"
#include "core/checked.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>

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

using DependencyFetch = std::function<Result<Bytes>(std::uint64_t stream)>;

// Checks a block's header against the index, its decode memory (with
// `dependency_bytes`) against the limit, and its payload checksum, then
// decodes it, after opening it with `keys` in an encrypted archive.
// Dependencies, if any, come from `fetch`.
Result<std::shared_ptr<const Bytes>> decode_one(const fs::InputFile& f, std::uint64_t seed,
                                                const ArchiveKeys* keys, std::uint64_t id, const BlockDesc& d,
                                                std::uint64_t dependency_bytes,
                                                std::uint64_t max_block_memory, const DependencyFetch& fetch,
                                                std::stop_token stop) {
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
    if (auto s = decode_block(payload, d, *out, ctx); !s) {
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
    struct Planned {
        std::uint64_t id = 0;
        BlockDesc desc;
        std::uint64_t cost = 0; // decode memory plus payload
    };

    BlockPrefetcher(fs::InputFile file, std::uint64_t seed, std::shared_ptr<const ArchiveKeys> keys,
                    std::uint64_t max_block_memory, std::vector<Planned> plan, unsigned threads,
                    std::uint64_t budget, const std::stop_token& stop)
        : file_(std::move(file)), seed_(seed), keys_(std::move(keys)), max_block_memory_(max_block_memory),
          budget_(budget) {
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
            auto r = decode_one(file_, seed_, keys_.get(), s.plan.id, s.plan.desc, 0, max_block_memory_, {},
                                stop_.get_token());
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
                auto r = decode_one(file_, seed_, keys_.get(), s.plan.id, s.plan.desc, 0, max_block_memory_,
                                    {}, stop_.get_token());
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
    std::vector<Slot> slots_;
    std::unordered_map<std::uint64_t, std::size_t> at_; // block id -> slot
    std::mutex m_;
    std::condition_variable work_cv_, done_cv_;
    std::size_t next_ = 0;   // next slot to decode
    std::size_t passed_ = 0; // slots below this were taken or passed over
    std::uint64_t held_ = 0; // cost of slots decoding or ready
    bool off_ = false;       // a decode threw or a thread did not start: no more decoding ahead
    std::stop_source stop_;
    std::vector<std::thread> threads_;
    std::optional<std::stop_callback<Wake>> on_stop_; // destroyed first: no wake-up after the members go
};

// Reconstructs planned derived streams (e.g. deflate-rebuild, png-unfilter)
// ahead of use on worker threads. Holds copies of the referenced index metadata
// and its own file handle, and optionally borrows decoded leaf blocks from the
// sibling BlockPrefetcher (which outlives it) to avoid decoding blocks twice.
class DerivedPrefetcher {
public:
    using BlockList = std::vector<std::pair<std::uint64_t, std::shared_ptr<const Bytes>>>;

    DerivedPrefetcher(fs::InputFile file, std::uint64_t seed, std::shared_ptr<const ArchiveKeys> keys,
                      std::uint64_t max_block_memory, std::uint64_t max_whole_stream,
                      std::unordered_map<std::uint64_t, StreamDesc> streams,
                      std::unordered_map<std::uint64_t, ChunkDesc> chunks,
                      std::unordered_map<std::uint64_t, BlockDesc> blocks, std::vector<std::uint64_t> order,
                      std::vector<std::uint64_t> pictures,
                      const std::unordered_map<std::uint64_t, std::size_t>& reads, BlockPrefetcher* ahead,
                      unsigned threads, const std::stop_token& stop)
        : file_(std::move(file)), seed_(seed), keys_(std::move(keys)), max_block_memory_(max_block_memory),
          max_whole_stream_(max_whole_stream), streams_(std::move(streams)), chunks_(std::move(chunks)),
          blocks_(std::move(blocks)), order_(std::move(order)), pictures_(std::move(pictures)),
          ahead_(ahead) {
        for (const auto* list : {&order_, &pictures_})
            for (const auto sid : *list)
                slots_.emplace(sid, Slot{}).first->second.reads = reads.at(sid);
        for (const auto& [bid, _] : blocks_)
            block_slots_.emplace(bid, BlockSlot{});
        on_stop_.emplace(stop, Wake{this});
        const std::size_t jobs = order_.size() + (pictures_.empty() ? 0 : 1);
        const unsigned n = std::min({threads, 256u, static_cast<unsigned>(std::max<std::size_t>(1, jobs))});
        threads_.reserve(n);
        try {
            for (unsigned i = 0; i < n; ++i)
                threads_.push_back(start_thread([this, i] { work(i == 0); }));
        } catch (const std::exception&) {
            std::lock_guard lock(m_);
            off_ = true;
        }
    }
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

    // Returns true if `sid` was served (with `data` or `err`, plus decoded leaf
    // blocks to populate the reader cache); false if the caller must rebuild.
    // The last planned read takes the result, which is not kept after it.
    bool take(std::uint64_t sid, std::shared_ptr<const Bytes>& data, std::optional<Error>& err,
              BlockList& blocks) {
        std::unique_lock lock(m_);
        auto it = slots_.find(sid);
        if (it == slots_.end())
            return false;
        cv_.wait(lock, [&] {
            return it->second.state == State::ready || it->second.state == State::declined ||
                   it->second.state == State::waiting;
        });
        if (it->second.state == State::waiting) {
            it->second.state = State::declined;
            return false;
        }
        Slot& s = it->second;
        if (s.state == State::declined)
            return false;
        if (s.reads > 1) {
            --s.reads;
            data = s.data;
            err = s.err;
            blocks = s.blocks;
        } else {
            data = std::move(s.data);
            err = std::move(s.err);
            blocks = std::move(s.blocks);
            s.state = State::declined;
        }
        return true;
    }

private:
    enum class State : std::uint8_t { waiting, running, ready, declined };
    struct Slot {
        State state = State::waiting;
        std::size_t reads = 1; // planned reads left
        std::shared_ptr<const Bytes> data;
        std::optional<Error> err;
        BlockList blocks;
    };
    enum class BlockState : std::uint8_t { waiting, decoding, done };
    struct BlockSlot {
        BlockState state = BlockState::waiting;
        std::shared_ptr<const Bytes> data;
        std::optional<Error> err;
    };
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

    Result<std::shared_ptr<const Bytes>> get_block(std::uint64_t bid, BlockList& touched) {
        const auto desc_it = blocks_.find(bid);
        if (desc_it == blocks_.end())
            return make_error(ErrorCode::corrupt,
                              "block " + std::to_string(bid) + " missing from prefetch plan");
        BlockSlot* bs = nullptr;
        {
            std::unique_lock lock(m_);
            bs = &block_slots_.at(bid);
            if (bs->state != BlockState::waiting) {
                cv_.wait(lock, [bs] { return bs->state == BlockState::done; });
                if (bs->err)
                    return std::unexpected(*bs->err);
                if (bs->data)
                    touched.emplace_back(bid, bs->data);
                return bs->data;
            }
            bs->state = BlockState::decoding;
        }
        std::shared_ptr<const Bytes> data;
        std::optional<Error> err;
        bool threw = false;
        if (!ahead_ || !ahead_->fetch_for_derived(bid, data, err)) {
            data.reset();
            err.reset();
            try {
                auto r = decode_one(file_, seed_, keys_.get(), bid, desc_it->second, 0, max_block_memory_, {},
                                    stop_.get_token());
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
            bs->data = data;
            bs->err = err;
            bs->state = BlockState::done;
        }
        cv_.notify_all();
        if (err)
            return std::unexpected(*err);
        touched.emplace_back(bid, data);
        return data;
    }

    // An input of a transform: its bytes where the decoded block holds them in
    // one chunk, else rebuilt.
    struct Input {
        ByteSpan bytes;
        std::shared_ptr<const Bytes> owner;
    };
    Result<Input> read_input(std::uint64_t id, BlockList& touched) {
        const StreamDesc& s = streams_.at(id);
        if (s.kind == StreamKind::stored && s.chunks.size() == 1 && s.chunks[0].count == 1)
            return read_chunk(s.chunks[0].first, touched);
        PACKER_TRY_ASSIGN(Bytes b, rebuild_one(id, touched));
        Input in;
        in.owner = std::make_shared<const Bytes>(std::move(b));
        in.bytes = *in.owner;
        return in;
    }

    Result<Input> read_chunk(std::uint64_t c, BlockList& touched) {
        const auto cit = chunks_.find(c);
        if (cit == chunks_.end())
            return make_error(ErrorCode::corrupt, "chunk " + std::to_string(c) + " missing");
        const ChunkDesc& ch = cit->second;
        PACKER_TRY_ASSIGN(auto blk, get_block(ch.block, touched));
        const ByteSpan slice =
            ByteSpan(*blk).subspan(static_cast<std::size_t>(ch.offset), static_cast<std::size_t>(ch.length));
        if (Blake3::hash(slice) != ch.digest)
            return make_error(ErrorCode::verification_failed,
                              "chunk " + std::to_string(c) + " digest mismatch");
        return Input{slice, std::move(blk)};
    }

    Result<Bytes> rebuild_one(std::uint64_t id, BlockList& touched) {
        if (stop_.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const auto sit = streams_.find(id);
        if (sit == streams_.end())
            return make_error(ErrorCode::corrupt, "stream id out of range");
        const StreamDesc& s = sit->second;
        if (s.size > max_whole_stream_)
            return make_error(ErrorCode::limit_exceeded,
                              "stream " + std::to_string(id) + " exceeds the in-memory reconstruction limit");
        Bytes out;
        if (s.kind == StreamKind::stored) {
            out.reserve(static_cast<std::size_t>(s.size));
            for (const auto& r : s.chunks) {
                for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                    if (stop_.stop_requested())
                        return make_error(ErrorCode::cancelled, "cancelled");
                    PACKER_TRY_ASSIGN(const Input in, read_chunk(c, touched));
                    out.insert(out.end(), in.bytes.begin(), in.bytes.end());
                }
            }
            return out;
        }
        const auto& reg = Registry::instance();
        const StreamTransform* tf = reg.transform(s.method.id);
        if (!tf || !reg.can_decode(s.method.id, s.method.version))
            return make_error(ErrorCode::unsupported, "stream transform unavailable");
        std::vector<Input> parts;
        parts.reserve(s.inputs.size());
        std::uint64_t total = 0;
        for (const auto in : s.inputs) {
            const auto init = streams_.find(in);
            if (init == streams_.end())
                return make_error(ErrorCode::corrupt, "transform input missing");
            const auto t = checked_add(total, init->second.size);
            if (!t || *t > max_whole_stream_)
                return make_error(ErrorCode::limit_exceeded, "transform inputs exceed the in-memory limit");
            total = *t;
            PACKER_TRY_ASSIGN(Input part, read_input(in, touched));
            parts.push_back(std::move(part));
        }
        std::vector<ByteSpan> spans;
        spans.reserve(parts.size());
        for (const Input& part : parts)
            spans.push_back(part.bytes);
        TransformContext ctx;
        ctx.stop = stop_.get_token();
        ctx.method_version = s.method.version;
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

    // One thread takes the documents with pictures, and then helps the others.
    void work(bool pictures) {
        for (;;) {
            std::uint64_t sid = 0;
            {
                std::unique_lock lock(m_);
                pictures = pictures && next_picture_ < pictures_.size();
                if (stop_.stop_requested() || off_ || (!pictures && next_ >= order_.size()))
                    return;
                sid = pictures ? pictures_[next_picture_++] : order_[next_++];
                auto& s = slots_[sid];
                if (s.state != State::waiting)
                    continue;
                s.state = State::running;
                ++running_;
            }
            std::shared_ptr<const Bytes> data;
            std::optional<Error> err;
            BlockList touched;
            bool threw = false;
            try {
                auto r = rebuild_one(sid, touched);
                if (r)
                    data = std::make_shared<const Bytes>(std::move(*r));
                else
                    err = std::move(r.error());
            } catch (...) {
                threw = true;
            }
            // Deduplicate touched blocks by id (preserve first occurrence).
            BlockList unique_touched;
            unique_touched.reserve(touched.size());
            std::unordered_set<std::uint64_t> seen_b;
            for (auto& [bid, ptr] : touched)
                if (seen_b.insert(bid).second)
                    unique_touched.emplace_back(bid, std::move(ptr));
            {
                std::lock_guard lock(m_);
                auto& s = slots_[sid];
                if (threw ||
                    (err && (err->code == ErrorCode::out_of_memory || err->code == ErrorCode::cancelled))) {
                    if (threw || (err && err->code == ErrorCode::out_of_memory))
                        off_ = true;
                    s.state = State::declined;
                } else {
                    s.data = std::move(data);
                    s.err = std::move(err);
                    s.blocks = std::move(unique_touched);
                    s.state = State::ready;
                }
                if (--running_ == 0 && next_ >= order_.size() && next_picture_ >= pictures_.size())
                    for (auto& [bid, bs] : block_slots_)
                        bs.data.reset();
            }
            cv_.notify_all();
        }
    }

    fs::InputFile file_;
    std::uint64_t seed_;
    std::shared_ptr<const ArchiveKeys> keys_;
    std::uint64_t max_block_memory_;
    std::uint64_t max_whole_stream_;
    std::unordered_map<std::uint64_t, StreamDesc> streams_;
    std::unordered_map<std::uint64_t, ChunkDesc> chunks_;
    std::unordered_map<std::uint64_t, BlockDesc> blocks_;
    std::vector<std::uint64_t> order_;
    std::vector<std::uint64_t> pictures_; // documents with pictures inside
    BlockPrefetcher* ahead_ = nullptr;
    std::mutex m_;
    std::condition_variable cv_;
    std::unordered_map<std::uint64_t, Slot> slots_;
    std::unordered_map<std::uint64_t, BlockSlot> block_slots_;
    std::size_t next_ = 0;
    std::size_t next_picture_ = 0;
    std::size_t running_ = 0; // streams being rebuilt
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
        r.index_ = std::move(*primary);
    } else if (t.secondary_index_offset != 0 && primary.error().code == ErrorCode::corrupt) {
        auto secondary = load_index(t.secondary_index_offset);
        if (!secondary)
            return std::unexpected(primary.error());
        r.index_ = std::move(*secondary);
        r.index_warning_ =
            "primary index unusable (" + primary.error().message + "); using the secondary copy";
    } else {
        return std::unexpected(primary.error());
    }
    if (const std::uint64_t refs = chunk_references(r.index_); refs > limits.max_chunk_references)
        return make_error(
            ErrorCode::limit_exceeded,
            std::format("index: its streams make {} chunk references, more than the limit of {} (a "
                        "crafted index can repeat references without bound)",
                        refs, limits.max_chunk_references));
    PACKER_TRY_ASSIGN(r.graph_, StreamGraph::build(r.index_));
    if (r.keys_)
        r.encryption_overhead_ = archive::encryption_overhead(r.index_, t, segment_log);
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
    r.index_ = std::move(index);
    if (const std::uint64_t refs = chunk_references(r.index_); refs > limits.max_chunk_references)
        return make_error(
            ErrorCode::limit_exceeded,
            std::format("index: its streams make {} chunk references, more than the limit of {}", refs,
                        limits.max_chunk_references));
    PACKER_TRY_ASSIGN(r.graph_, StreamGraph::build(r.index_));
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
    if (id >= index_.streams.size())
        return make_error(ErrorCode::corrupt, "stream id out of range");
    if (index_.streams[static_cast<std::size_t>(id)].kind != StreamKind::derived)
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
    for (const auto& m : index_.required_methods)
        if (!reg.can_decode(m.id, m.version))
            out.push_back(m);
    return out;
}

Status ArchiveReader::check_block(std::uint64_t id) {
    if (id >= index_.blocks.size())
        return make_error(ErrorCode::invalid_argument, "block id out of range");
    return check_header(file_, seed_, keys_ != nullptr, id, index_.blocks[static_cast<std::size_t>(id)]);
}

Status ArchiveReader::check_block_payload(std::uint64_t id) {
    PACKER_TRY_STATUS(check_block(id));
    const BlockDesc& d = index_.blocks[static_cast<std::size_t>(id)];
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
    if (id >= index_.blocks.size())
        return make_error(ErrorCode::invalid_argument, "block id out of range");
    const BlockDesc& d = index_.blocks[static_cast<std::size_t>(id)];
    std::uint64_t dependency_bytes = 0;
    for (auto dep : d.dependencies)
        dependency_bytes = checked_add(dependency_bytes, index_.streams[static_cast<std::size_t>(dep)].size)
                               .value_or(UINT64_MAX);
    return decode_one(
        file_, seed_, keys_.get(), id, d, dependency_bytes, limits_.max_block_memory,
        [&](std::uint64_t dep) { return stream_bytes(dep, stop); }, stop);
}

void ArchiveReader::cache_drop(std::uint64_t id) {
    const auto it = cache_.find(id);
    if (it == cache_.end())
        return;
    cache_used_ -= it->second.first->size();
    lru_.erase(it->second.second);
    cache_.erase(it);
    if (id < last_step_.size())
        expiry_.erase({last_step_[static_cast<std::size_t>(id)], id});
}

void ArchiveReader::cache_put(std::uint64_t id, std::shared_ptr<const Bytes> data) {
    const std::uint64_t sz = data->size();
    if (sz > limits_.block_cache_bytes)
        return;
    // Blocks whose last planned reader is an earlier step.
    for (auto it = expiry_.begin(); it != expiry_.end() && it->first <= cur_step_;) {
        const std::uint64_t b = (it++)->second;
        ++expiry_checks_;
        if (active_chunk_block_ != b)
            cache_drop(b);
    }
    auto is_dead = [&](std::uint64_t b) {
        if (last_step_.empty() || b >= last_step_.size())
            return false;
        if (active_chunk_block_ && *active_chunk_block_ == b)
            return false;
        return last_step_[static_cast<std::size_t>(b)] <= cur_step_ + 1;
    };
    while (cache_used_ + sz > limits_.block_cache_bytes && !lru_.empty()) {
        auto victim_it = std::prev(lru_.end());
        if (!last_step_.empty()) {
            for (auto it = lru_.end(); it != lru_.begin();) {
                --it;
                if (is_dead(*it)) {
                    victim_it = it;
                    break;
                }
            }
        }
        cache_drop(*victim_it);
    }
    lru_.push_front(id);
    cache_.emplace(id, std::make_pair(std::move(data), lru_.begin()));
    cache_used_ += sz;
    if (id < last_step_.size() && last_step_[static_cast<std::size_t>(id)] != 0)
        expiry_.emplace(last_step_[static_cast<std::size_t>(id)], id);
}

Result<std::shared_ptr<const Bytes>> ArchiveReader::block(std::uint64_t id, std::stop_token stop) {
    if (auto it = cache_.find(id); it != cache_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second.second);
        return it->second.first;
    }
    std::shared_ptr<const Bytes> data;
    std::optional<Error> ahead_err;
    if (ahead_ && ahead_->take(id, data, ahead_err)) {
        if (ahead_err)
            return std::unexpected(std::move(*ahead_err));
    } else {
        auto loaded = load_block(id, std::move(stop));
        if (!loaded)
            return loaded;
        data = std::move(*loaded);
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
    std::vector<bool> block_seen(index_.blocks.size()), stream_seen(index_.streams.size());
    // Validation bounds derived-stream nesting and dependency chains, so the
    // recursion is shallow; a stream visited once has all its blocks seen.
    auto visit = [&](auto&& self, std::uint64_t id) -> void {
        if (id >= index_.streams.size() || stream_seen[static_cast<std::size_t>(id)])
            return;
        stream_seen[static_cast<std::size_t>(id)] = true;
        const StreamDesc& s = index_.streams[static_cast<std::size_t>(id)];
        if (s.kind == StreamKind::derived) {
            for (auto in : s.inputs)
                self(self, in);
            return;
        }
        for (const auto& r : s.chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                const std::uint64_t b = index_.chunks[static_cast<std::size_t>(c)].block;
                if (block_seen[static_cast<std::size_t>(b)])
                    continue;
                block_seen[static_cast<std::size_t>(b)] = true;
                const BlockDesc& d = index_.blocks[static_cast<std::size_t>(b)];
                if (d.dependencies.empty())
                    out.push_back(b);
                else
                    for (auto dep : d.dependencies)
                        self(self, dep);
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
    if (threads == 0 || blocks.empty())
        return;
    std::vector<BlockPrefetcher::Planned> plan;
    plan.reserve(blocks.size());
    for (const auto id : blocks) {
        if (id >= index_.blocks.size())
            continue;
        const BlockDesc& d = index_.blocks[static_cast<std::size_t>(id)];
        const auto decode = block_decode_memory(d);
        const auto need =
            decode ? checked_add(*decode, keys_ ? d.stored_size : 0) : std::nullopt; // + opened payload
        if (id < on_demand_.size() && on_demand_[static_cast<std::size_t>(id)] && !slow_to_decode(d))
            continue;
        // Anything the caller would refuse or that reads dependencies is left to it.
        if (!d.dependencies.empty() || !need || *need > limits_.max_block_memory)
            continue;
        plan.push_back({id, d, checked_add(*need, d.stored_size).value_or(UINT64_MAX)});
    }
    if (plan.empty())
        return;
    auto file = fs::InputFile::open(file_.path());
    if (!file)
        return; // decoded on demand, as without a plan
    ahead_ = std::make_unique<BlockPrefetcher>(std::move(*file), seed_, keys_, limits_.max_block_memory,
                                               std::move(plan), threads, budget, stop);
}

void ArchiveReader::prefetch_derived(std::span<const std::uint64_t> streams, unsigned threads,
                                     std::uint64_t budget, const std::stop_token& stop) {
    derived_ahead_.reset();
    if (threads <= 1 || streams.empty() || budget == 0)
        return;
    const auto& reg = Registry::instance();
    const std::uint64_t per_stream_cap = std::min<std::uint64_t>(4ull << 20, budget);
    const std::uint64_t block_raw_cap = std::min<std::uint64_t>(limits_.block_cache_bytes / 2, 64ull << 20);
    // Skip cloning deep nested container/PDF graphs or spawning workers for <2
    // eligible derived streams (avoids net startup overhead on small container sets).
    constexpr std::size_t kMaxDirectInputs = 32;
    constexpr std::size_t kMaxSubStreamsPerItem = 64;
    constexpr std::size_t kMaxTotalSubStreams = 256;
    std::size_t eligible = 0;
    for (const auto sid : streams) {
        if (sid >= index_.streams.size())
            continue;
        const StreamDesc& s = index_.streams[static_cast<std::size_t>(sid)];
        if (s.kind == StreamKind::derived && s.size <= per_stream_cap &&
            s.inputs.size() <= kMaxDirectInputs && !bulk_streams_.contains(sid))
            ++eligible;
    }
    if (eligible < 2)
        return;
    std::unordered_set<std::uint64_t> seen_top;
    std::unordered_map<std::uint64_t, StreamDesc> need_streams;
    std::unordered_map<std::uint64_t, ChunkDesc> need_chunks;
    std::unordered_map<std::uint64_t, BlockDesc> need_blocks;
    std::uint64_t total_out = 0;
    std::uint64_t total_block_raw = 0;
    std::vector<std::uint64_t> order;
    std::vector<std::uint64_t> pictures;

    auto collect = [&](auto&& self, std::uint64_t sid, std::unordered_set<std::uint64_t>& tmp_s,
                       std::unordered_set<std::uint64_t>& tmp_b, std::uint64_t& add_block_raw) -> bool {
        if (sid >= index_.streams.size())
            return false;
        const StreamDesc& s = index_.streams[static_cast<std::size_t>(sid)];
        if (!tmp_s.insert(sid).second)
            return true;
        if (tmp_s.size() > kMaxSubStreamsPerItem)
            return false;
        if (s.kind == StreamKind::derived) {
            if (s.inputs.size() > kMaxDirectInputs)
                return false;
            if (!reg.transform(s.method.id) || !reg.can_decode(s.method.id, s.method.version))
                return false;
            for (const auto in : s.inputs)
                if (!self(self, in, tmp_s, tmp_b, add_block_raw))
                    return false;
            return true;
        }
        for (const auto& r : s.chunks) {
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                if (c >= index_.chunks.size())
                    return false;
                const ChunkDesc& ch = index_.chunks[static_cast<std::size_t>(c)];
                if (ch.block >= index_.blocks.size())
                    return false;
                const BlockDesc& bd = index_.blocks[static_cast<std::size_t>(ch.block)];
                if (!bd.dependencies.empty())
                    return false;
                const auto decode = block_decode_memory(bd);
                const auto need = decode ? checked_add(*decode, keys_ ? bd.stored_size : 0) : std::nullopt;
                if (!need || *need > limits_.max_block_memory)
                    return false;
                if (!need_blocks.contains(ch.block) && tmp_b.insert(ch.block).second) {
                    const auto next_raw = checked_add(add_block_raw, bd.raw_size);
                    if (!next_raw || total_block_raw + *next_raw > block_raw_cap)
                        return false;
                    add_block_raw = *next_raw;
                }
            }
        }
        return true;
    };

    for (const auto sid : streams) {
        if (sid >= index_.streams.size() || !seen_top.insert(sid).second)
            continue;
        const StreamDesc& s = index_.streams[static_cast<std::size_t>(sid)];
        if (s.kind != StreamKind::derived || bulk_streams_.contains(sid))
            continue;
        if (s.size > per_stream_cap || s.inputs.size() > kMaxDirectInputs || !check_reconstruction(sid))
            continue;
        if (total_out + s.size > budget)
            continue;
        std::unordered_set<std::uint64_t> tmp_s;
        std::unordered_set<std::uint64_t> tmp_b;
        std::uint64_t add_block_raw = 0;
        if (!collect(collect, sid, tmp_s, tmp_b, add_block_raw))
            continue;
        if (need_streams.size() + tmp_s.size() > kMaxTotalSubStreams)
            continue;
        for (const auto id : tmp_s) {
            if (!need_streams.contains(id)) {
                const StreamDesc& sd = index_.streams[static_cast<std::size_t>(id)];
                need_streams.emplace(id, sd);
                if (sd.kind == StreamKind::stored) {
                    for (const auto& r : sd.chunks)
                        for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                            need_chunks.emplace(c, index_.chunks[static_cast<std::size_t>(c)]);
                }
            }
        }
        for (const auto bid : tmp_b)
            need_blocks.emplace(bid, index_.blocks[static_cast<std::size_t>(bid)]);
        total_block_raw += add_block_raw;
        total_out += s.size;
        // Rebuilding a picture takes ten times its size and more, for each
        // document that is rebuilt at the same time (D-0094).
        const bool picture = std::any_of(tmp_s.begin(), tmp_s.end(), [&](std::uint64_t id) {
            const StreamDesc& part = index_.streams[static_cast<std::size_t>(id)];
            return id != sid && part.kind == StreamKind::derived &&
                   reg.transform(part.method.id)->info().key.starts_with("jpeg-");
        });
        (picture ? pictures : order).push_back(sid);
    }
    if (order.size() + pictures.size() < 2)
        return;
    // Largest output first so long-running derived streams start immediately.
    auto larger = [&](std::uint64_t a, std::uint64_t b) {
        const std::uint64_t sa = index_.streams[static_cast<std::size_t>(a)].size;
        const std::uint64_t sb = index_.streams[static_cast<std::size_t>(b)].size;
        return sa != sb ? sa > sb : a < b;
    };
    std::sort(order.begin(), order.end(), larger);
    std::sort(pictures.begin(), pictures.end(), larger);
    auto file = fs::InputFile::open(file_.path());
    if (!file)
        return;
    std::unordered_map<std::uint64_t, std::size_t> reads;
    for (const auto sid : streams)
        ++reads[sid];
    derived_ahead_ = std::make_unique<DerivedPrefetcher>(
        std::move(*file), seed_, keys_, limits_.max_block_memory, limits_.max_whole_stream,
        std::move(need_streams), std::move(need_chunks), std::move(need_blocks), std::move(order),
        std::move(pictures), reads, ahead_.get(), threads, stop);
}

void ArchiveReader::plan_streams(std::span<const std::uint64_t> streams) {
    last_step_.assign(index_.blocks.size(), 0);
    expiry_.clear();
    cur_step_ = 0;
    active_chunk_block_.reset();
    bulk_streams_.clear();
    on_demand_.assign(index_.blocks.size(), false);
    if (streams.empty() || index_.blocks.empty())
        return;
    // Per stream: the highest 1-based step index that reads it.
    std::vector<std::size_t> s_last(index_.streams.size(), 0);
    for (std::size_t step = 0; step < streams.size(); ++step) {
        const std::uint64_t sid = streams[step];
        if (sid < s_last.size())
            s_last[static_cast<std::size_t>(sid)] = step + 1;
    }
    std::vector<bool> bulk = bulky_streams(index_);
    for (std::size_t sid = 0; sid < bulk.size(); ++sid) {
        bulk[sid] = bulk[sid] && s_last[sid] != 0;
        if (bulk[sid])
            bulk_streams_.insert(sid);
    }
    for (std::size_t sid = index_.streams.size(); sid-- > 0;) {
        if (s_last[sid] == 0)
            continue;
        const StreamDesc& s = index_.streams[sid];
        if (s.kind == StreamKind::derived) {
            for (const auto in : s.inputs)
                if (in < sid) {
                    s_last[static_cast<std::size_t>(in)] =
                        std::max(s_last[static_cast<std::size_t>(in)], s_last[sid]);
                    if (bulk[sid])
                        bulk[static_cast<std::size_t>(in)] = true;
                }
        } else {
            for (const auto& r : s.chunks)
                for (std::uint64_t c = r.first; c < r.first + r.count && c < index_.chunks.size(); ++c) {
                    const std::uint64_t b = index_.chunks[static_cast<std::size_t>(c)].block;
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
    for (std::size_t b = index_.blocks.size(); b-- > 0;) {
        if (last_step_[b] == 0)
            continue;
        for (const auto dep : index_.blocks[b].dependencies) {
            auto mark_dep = [&](auto&& self, std::uint64_t sid) -> void {
                if (sid >= index_.streams.size())
                    return;
                const StreamDesc& s = index_.streams[static_cast<std::size_t>(sid)];
                if (s.kind == StreamKind::derived) {
                    for (const auto in : s.inputs)
                        self(self, in);
                    return;
                }
                for (const auto& r : s.chunks)
                    for (std::uint64_t c = r.first; c < r.first + r.count && c < index_.chunks.size(); ++c) {
                        const std::uint64_t db = index_.chunks[static_cast<std::size_t>(c)].block;
                        if (db < last_step_.size())
                            last_step_[static_cast<std::size_t>(db)] =
                                std::max(last_step_[static_cast<std::size_t>(db)], last_step_[b]);
                    }
            };
            mark_dep(mark_dep, dep);
        }
    }
    for (const auto& [id, held] : cache_)
        if (last_step_[static_cast<std::size_t>(id)] != 0)
            expiry_.emplace(last_step_[static_cast<std::size_t>(id)], id);
}

// A derived stream reconstructed ahead of use, or null. The blocks it was made
// from go to the cache when a later step reads them.
Result<std::shared_ptr<const Bytes>> ArchiveReader::take_derived(std::uint64_t id) {
    std::shared_ptr<const Bytes> data;
    std::optional<Error> err;
    DerivedPrefetcher::BlockList blocks;
    if (!derived_ahead_ || !derived_ahead_->take(id, data, err, blocks))
        return std::shared_ptr<const Bytes>{};
    for (auto& [bid, block] : blocks) {
        if (!block || cache_.contains(bid))
            continue;
        ++blocks_decoded_;
        const std::size_t last = bid < last_step_.size() ? last_step_[static_cast<std::size_t>(bid)] : 0;
        if (last == 0 || last > cur_step_ + 1)
            cache_put(bid, std::move(block));
    }
    if (err)
        return std::unexpected(std::move(*err));
    return data;
}

Status ArchiveReader::read_stream(std::uint64_t id, const ByteSink& sink, const std::stop_token& stop) {
    if (id >= index_.streams.size())
        return make_error(ErrorCode::corrupt, "stream id out of range");
    const StreamDesc& s = index_.streams[static_cast<std::size_t>(id)];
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
    for (std::size_t ri = 0; ri < s.chunks.size(); ++ri) {
        const auto& r = s.chunks[ri];
        for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const ChunkDesc& ch = index_.chunks[static_cast<std::size_t>(c)];
            // If another chunk of this stream still reads an earlier block,
            // keep that block protected; otherwise only `ch.block` is active.
            active_chunk_block_ = ch.block;
            PACKER_TRY_ASSIGN(const auto blk, block(ch.block, stop));
            // Check whether `ch.block` is read again later in this same stream.
            bool needed_again = false;
            for (std::size_t rj = ri; rj < s.chunks.size() && !needed_again; ++rj) {
                const std::uint64_t start = rj == ri ? c + 1 : s.chunks[rj].first;
                for (std::uint64_t cj = start; cj < s.chunks[rj].first + s.chunks[rj].count; ++cj)
                    if (index_.chunks[static_cast<std::size_t>(cj)].block == ch.block) {
                        needed_again = true;
                        break;
                    }
            }
            if (!needed_again)
                active_chunk_block_.reset();
            const ByteSpan slice = ByteSpan(*blk).subspan(static_cast<std::size_t>(ch.offset),
                                                          static_cast<std::size_t>(ch.length));
            if (Blake3::hash(slice) != ch.digest)
                return make_error(ErrorCode::verification_failed,
                                  "chunk " + std::to_string(c) + " digest mismatch");
            PACKER_TRY_STATUS(sink(slice));
        }
    }
    active_chunk_block_.reset();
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
    const StreamDesc& s = index_.streams[static_cast<std::size_t>(stream)];
    if (s.kind == StreamKind::derived)
        return std::all_of(s.inputs.begin(), s.inputs.end(),
                           [&](std::uint64_t in) { return count_readers(in, seen); });
    std::unordered_set<std::uint64_t> blocks;
    for (const auto& r : s.chunks)
        for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
            if (blocks.insert(index_.chunks[static_cast<std::size_t>(c)].block).second)
                ++readers_[index_.chunks[static_cast<std::size_t>(c)].block];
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
            if (!p.rebuilt) {
                PACKER_TRY_ASSIGN(Bytes b, reader_.rebuild(p.id, stop_));
                p.rebuilt = std::make_shared<const Bytes>(std::move(b));
            }
            return PartView{ByteSpan(*p.rebuilt)
                                .subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(length)),
                            p.rebuilt};
        }
        const auto& ranges = desc(p.id).chunks;
        Cursor& cur = p.cursor;
        if (!p.started && !reader_.readers_.empty()) {
            std::uint64_t at = 0;
            std::unordered_map<std::uint64_t, std::uint64_t> last;
            for (const auto& r : ranges)
                for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                    last[reader_.index_.chunks[static_cast<std::size_t>(c)].block] = at++;
            p.last_use.reserve(last.size());
            for (const auto& [block, chunk] : last)
                p.last_use.emplace_back(chunk, block);
            std::sort(p.last_use.begin(), p.last_use.end());
        }
        p.started = true;
        if (offset < cur.at)
            cur = {};
        PartView out;
        std::uint64_t held = 0; // the block `out` views
        for (std::uint64_t done = 0; done < length;) {
            if (stop_.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            if (cur.range >= ranges.size())
                return make_error(ErrorCode::corrupt, "stream ends before its recorded size");
            if (cur.chunk >= ranges[cur.range].count) {
                ++cur.range;
                cur.chunk = 0;
                continue;
            }
            const std::uint64_t id = ranges[cur.range].first + cur.chunk;
            const ChunkDesc& ch = reader_.index_.chunks[static_cast<std::size_t>(id)];
            if (offset + done >= cur.at + ch.length) {
                if (p.uses_passed < p.last_use.size() && p.last_use[p.uses_passed].first == cur.passed) {
                    ++p.uses_passed;
                    reader_.done_reading(ch.block);
                }
                cur.at += ch.length;
                ++cur.chunk;
                ++cur.passed;
                continue;
            }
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
            const ByteSpan whole = ByteSpan(*blk).subspan(static_cast<std::size_t>(ch.offset),
                                                          static_cast<std::size_t>(ch.length));
            if (!checked_.contains(id)) {
                if (Blake3::hash(whole) != ch.digest)
                    return make_error(ErrorCode::verification_failed,
                                      "chunk " + std::to_string(id) + " digest mismatch");
                checked_.insert(id);
            }
            const std::uint64_t from = offset + done - cur.at;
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
        return out;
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
    };

    const StreamDesc& desc(std::uint64_t id) const {
        return reader_.index_.streams[static_cast<std::size_t>(id)];
    }

    ArchiveReader& reader_;
    const std::stop_token& stop_;
    std::vector<Part> parts_;
    std::unordered_set<std::uint64_t> checked_;
};

Result<Bytes> ArchiveReader::rebuild(std::uint64_t id, const std::stop_token& stop) {
    if (stop.stop_requested())
        return make_error(ErrorCode::cancelled, "cancelled");
    if (id >= index_.streams.size())
        return make_error(ErrorCode::corrupt, "stream id out of range");
    const StreamDesc& s = index_.streams[static_cast<std::size_t>(id)];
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
        const auto t = checked_add(total, index_.streams[static_cast<std::size_t>(in)].size);
        if (!t || *t > limits_.max_whole_stream)
            return make_error(ErrorCode::limit_exceeded, "transform inputs exceed the in-memory limit");
        total = *t;
    }
    InputParts parts(*this, s.inputs, stop);
    TransformContext ctx; // threads stays 1: InputParts::read is not made for several
    ctx.stop = stop;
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
