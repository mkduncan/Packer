"""Prototype: at creation the transforms of the next files are searched side by side, one file on each thread, at most 64 MiB of files ahead.
The results (outputs of transforms, estimates of the guard) are kept for each file; the main thread then walks through the files as before and finds them ready, so the archive is the same."""
import pathlib
def edit(name, pairs):
    p = pathlib.Path(name); s = p.read_text(encoding="utf-8")
    for a, b in pairs:
        assert s.count(a) == 1, (name, a, s.count(a)); s = s.replace(a, b)
    p.write_text(s, encoding="utf-8")
pathlib.Path("src/engine/side.hpp").write_text(r'''#pragma once
#include "core/bytes.hpp"
#include "core/hash.hpp"
#include "engine/optimizer.hpp"
#include "registry/method.hpp"
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
namespace packer::engine::side {
struct Memo {
    std::unordered_map<std::string, std::optional<TransformOutput>> runs;
    std::unordered_map<std::string, std::uint64_t> sizes;
};
inline Memo* current = nullptr;              // of the file the main thread works on
inline thread_local Memo* filling = nullptr; // of the file this thread works on ahead
inline std::string run_key(std::string_view tf, ByteSpan data, ByteSpan context, std::uint64_t budget) {
    return std::string(tf) + "|" + std::to_string(data.size()) + "|" + std::to_string(budget) + "|" + to_hex(Blake3::hash(data)) + to_hex(Blake3::hash(context));
}
inline std::string size_key(const std::vector<ByteSpan>& pieces, const BlockHint& h, std::uint64_t cap, bool a, bool b) {
    Blake3 x;
    std::string k = h.lane + "|" + h.force_codec + "|" + std::to_string(h.max_block) + (h.force_store ? "s" : "-") + (h.allow_split ? "s" : "-") + (a ? "a" : "-") + (b ? "b" : "-") + std::to_string(cap);
    for (const auto& [f, n] : h.formats) k += "|" + f + std::to_string(n);
    for (const auto& [f, n] : h.filters) k += "|" + f + std::to_string(n);
    for (const auto& p : pieces) { k += "," + std::to_string(p.size()); x.update(p); }
    return k + to_hex(x.finalize());
}
} // namespace packer::engine::side
''', encoding="utf-8")
edit("src/engine/decompose.cpp", [
('#include "engine/policy.hpp"\n', '#include "engine/policy.hpp"\n#include "engine/side.hpp"\n'),
("    TransformContext tc;\n    tc.stop = stop_;\n    tc.max_expansion = budget_;\n", """    std::string side_key;
    if (side::filling || side::current)
        side_key = side::run_key(tf.info().key, data, context, budget_);
    if (!side::filling && side::current) {
        if (const auto it = side::current->runs.find(side_key); it != side::current->runs.end()) {
            if (it->second) {
                std::optional<TransformOutput> o = std::move(it->second);
                side::current->runs.erase(it);
                return o;
            }
            rec.note = "not applied: the transform found nothing to rebuild or store more compactly";
            return std::optional<TransformOutput>{};
        }
    }
    TransformContext tc;
    tc.stop = stop_;
    tc.max_expansion = budget_;
"""),
("    if (!r && r.error().code == ErrorCode::cancelled)\n        return std::unexpected(r.error());\n    if (!r && r.error().code == ErrorCode::out_of_memory) {\n        const std::string cap = memory_cap_text();\n        rec.note", """    if (side::filling && r)
        side::filling->runs.emplace(side_key, *r);
    if (!r && r.error().code == ErrorCode::cancelled)
        return std::unexpected(r.error());
    if (!r && r.error().code == ErrorCode::out_of_memory) {
        const std::string cap = memory_cap_text();
        rec.note"""),
("                                          std::vector<SkippedCandidate>& skipped) const {\n    const DedupSettings d", """                                          std::vector<SkippedCandidate>& skipped) const {
    side::Memo* const fill = side::filling;
    const side::Memo* const ready = fill ? nullptr : side::current;
    if (!fill && !ready)
        return measure_now(pieces, hint, sample_cap, skipped);
    const std::string k = side::size_key(pieces, hint, sample_cap, pixels_, pictures_);
    if (ready)
        if (const auto it = ready->sizes.find(k); it != ready->sizes.end())
            return it->second;
    auto r = measure_now(pieces, hint, sample_cap, skipped);
    if (fill && r)
        fill->sizes.emplace(k, *r);
    return r;
}

Result<std::uint64_t> Decomposer::measure_now(const std::vector<ByteSpan>& pieces, const BlockHint& hint,
                                              std::uint64_t sample_cap,
                                              std::vector<SkippedCandidate>& skipped) const {
    const DedupSettings d"""),
])
edit("src/engine/decompose.hpp", [("    std::vector<const StreamTransform*> candidates(const Bytes& data", """    Result<std::uint64_t> measure_now(const std::vector<ByteSpan>& pieces, const BlockHint& hint,
                                      std::uint64_t sample_cap, std::vector<SkippedCandidate>& skipped) const;
    std::vector<const StreamTransform*> candidates(const Bytes& data""")])
edit("src/engine/create.cpp", [
('#include "engine/policy.hpp"\n', '#include "engine/policy.hpp"\n#include "engine/side.hpp"\n#include <fstream>\n'),
("// Reads one data stream (file content or alternate stream) into the builder\n", r'''struct NowhereSink final : DecompositionSink {
    std::uint64_t n = 0;
    Result<std::uint64_t> store(const Bytes&, const analysis::Classification&) override { return n++; }
    Result<std::uint64_t> derive(const StreamTransform&, Bytes, std::vector<std::uint64_t>, std::uint64_t,
                                 const Digest256&) override { return n++; }
};

class SideBySide {
public:
    struct Item {
        std::filesystem::path path;
        std::string name;
        std::uint64_t size = 0;
        int state = 0; // 0 waiting, 1 in work, 2 ready, 3 left to the main thread
        side::Memo memo{};
    };
    SideBySide(std::vector<Item> items, const config::Profile& profile, const OptimizerConfig& cfg,
               std::stop_token stop, unsigned threads)
        : items_(std::move(items)), profile_(profile), cfg_(cfg), stop_(std::move(stop)) {
        if (threads > 1 && items_.size() > 1)
            for (unsigned i = 0; i < threads; ++i)
                th_.push_back(start_thread([this] { work(); }));
    }
    ~SideBySide() {
        { const std::lock_guard g(m_); end_ = true; }
        cv_.notify_all();
        for (auto& t : th_) t.join();
        side::current = nullptr;
    }
    void enter(std::size_t i) {
        if (th_.empty()) return;
        std::unique_lock g(m_);
        if (items_[i].state == 0) { items_[i].state = 3; return; }
        cv_.wait(g, [&] { return items_[i].state == 2; });
        side::current = &items_[i].memo;
    }
    void leave(std::size_t i) {
        if (th_.empty()) return;
        side::current = nullptr;
        {
            const std::lock_guard g(m_);
            if (items_[i].state == 2) used_ -= items_[i].size;
            items_[i].memo = {};
        }
        cv_.notify_all();
    }

private:
    void work() {
        for (;;) {
            std::size_t i = 0;
            {
                std::unique_lock g(m_);
                cv_.wait(g, [&] { return end_ || next_ >= items_.size() || used_ == 0 || used_ + items_[next_].size <= (64ull << 20); });
                if (end_ || next_ >= items_.size()) return;
                i = next_++;
                if (items_[i].state == 3) continue;
                items_[i].state = 1;
                used_ += items_[i].size;
            }
            try { search(items_[i]); } catch (...) { items_[i].memo = {}; }
            side::filling = nullptr;
            { const std::lock_guard g(m_); items_[i].state = 2; }
            cv_.notify_all();
        }
    }
    void search(Item& it) {
        if (it.size < 32 || it.size > (256ull << 20)) return;
        std::ifstream f(it.path, std::ios::binary);
        Bytes whole(static_cast<std::size_t>(std::min<std::uint64_t>(it.size, 4u << 20)));
        if (!f.read(reinterpret_cast<char*>(whole.data()), static_cast<std::streamsize>(whole.size()))) return;
        const auto cls = analysis::classify(whole, it.size, it.name);
        if (!stream_transform_for(profile_, cls, it.name, it.size)) return;
        const std::size_t had = whole.size();
        whole.resize(static_cast<std::size_t>(it.size));
        if (whole.size() > had && !f.read(reinterpret_cast<char*>(whole.data() + had), static_cast<std::streamsize>(whole.size() - had))) return;
        const Digest256 digest = Blake3::hash(whole);
        NowhereSink sink;
        std::vector<TransformRecord> records;
        std::vector<SkippedCandidate> skipped;
        Decomposer d(sink, records, profile_, it.name, std::nullopt, stop_, it.size, 1,
                     profile_.optimization.transform_guard ? &cfg_ : nullptr, &skipped);
        side::filling = &it.memo;
        (void)d.put(whole, cls, &digest, 0, {});
    }
    std::vector<Item> items_;
    const config::Profile& profile_;
    const OptimizerConfig cfg_;
    std::stop_token stop_;
    std::mutex m_;
    std::condition_variable cv_;
    std::size_t next_ = 0;
    std::uint64_t used_ = 0;
    bool end_ = false;
    std::vector<std::thread> th_;
};

// Reads one data stream (file content or alternate stream) into the builder
'''),
("        for (const std::size_t i : ingest_indices) {\n            read_time();", """        std::vector<detail::SideBySide::Item> side_items;
        for (const std::size_t i : ingest_indices)
            side_items.push_back({scan.entries[i].source, paths[i], scan.entries[i].entry.size});
        detail::SideBySide side_by_side(std::move(side_items), o.profile, b.cfg(), stop, threads);
        std::size_t side_at = 0;
        for (const std::size_t i : ingest_indices) {
            read_time();"""),
("            PACKER_TRY_STATUS(ingest_one_file(i));\n        }\n", """            side_by_side.enter(side_at);
            auto side_status = ingest_one_file(i);
            side_by_side.leave(side_at++);
            PACKER_TRY_STATUS(std::move(side_status));
        }
"""),
])
print("patched: side by side at creation")
