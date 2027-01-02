// Recursive decomposition of one stream (D-0033), shared by
// create, which stores the result, and analyze, which estimates it.
#pragma once

#include "analysis/identify.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "engine/optimizer.hpp"
#include "registry/method.hpp"
#include "transforms/transforms.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace packer::engine {

// Where a decomposition puts its streams; ids are the sink's own and inputs
// always refer to ids returned earlier.
class DecompositionSink {
public:
    virtual ~DecompositionSink() = default;
    // A stream stored as it is.
    virtual Result<std::uint64_t> store(const Bytes& data, const analysis::Classification& c) = 0;
    // A derived stream: `tf` applied to the inputs reproduces `size` bytes
    // with BLAKE3-256 `digest`.
    virtual Result<std::uint64_t> derive(const StreamTransform& tf, Bytes params,
                                         std::vector<std::uint64_t> inputs, std::uint64_t size,
                                         const Digest256& digest) = 0;
    // Deduplication (D-0034): whether parts are looked up before they are
    // decomposed; an identical part stored earlier (stream or derived
    // stream) is reused as it is.
    virtual bool shares_parts() const { return false; }
    virtual std::optional<std::uint64_t> find(const Digest256&, std::uint64_t,
                                              const analysis::Classification&) {
        return std::nullopt;
    }
    virtual void remember(const Digest256&, std::uint64_t, const analysis::Classification&, std::uint64_t) {}
};

// What taking a file apart found out, kept for a second Decomposer that takes
// the same file apart: the outputs of its transforms, and what the guard
// measured. It is looked up by a digest of everything it was made from, so it
// changes no result (D-0114).
class Findings {
public:
    // An output of a transform. `key` is set while it is being made for a Findings.
    struct Made {
        TransformOutput out;
        bool proven = false; // the inverse gave the input back
        std::optional<Digest256> key{};
    };
    // One for the whole input, or one for each of its sections; none when the
    // transform does not apply.
    struct Outputs {
        std::vector<Made> made;
        std::vector<transforms::Piece> sections;
    };
    void keep(const Digest256& key, Outputs o);
    std::optional<Outputs> take(const Digest256& key);
    void keep_size(const Digest256& key, std::uint64_t bytes);
    [[nodiscard]] std::optional<std::uint64_t> size(const Digest256& key) const;
    [[nodiscard]] std::uint64_t bytes() const; // that it holds
    // `more` hears of the memory that filling it takes, before it is taken, and of what is given back: the
    // outputs, their copies in a recording, and the encoders of a measurement. It may wait, and is called by
    // several threads at once.
    void watch(std::function<void(std::int64_t more)> more) { watch_ = std::move(more); }
    void tell(std::int64_t more) const {
        if (watch_)
            watch_(more);
    }

private:
    std::function<void(std::int64_t)> watch_;
    mutable std::mutex m_;
    std::map<Digest256, Outputs> outputs_;
    std::map<Digest256, std::uint64_t> sizes_;
};

// A stream is offered the transforms identification recommends, in order;
// the first whose inverse reproduces it becomes a derived stream, and each
// of its parts is decomposed the same way one level deeper. Every part
// counts against the item's budget; the depth limit, the budget, and the
// deadline end the descent, and the part is then stored as it is. Every
// attempt is appended to `records`.
//
// With `guard` (D-0061), the block selection of the profile, an item a
// transform applied to is written to the sink only when its stored parts,
// measured with that selection per solid lane, are estimated smaller than
// the item as it is (index entries included); otherwise the item is stored
// as it is and the records of its transforms say why.
class Decomposer {
public:
    Decomposer(DecompositionSink& sink, std::vector<TransformRecord>& records, const config::Profile& profile,
               std::string_view name, std::optional<std::chrono::steady_clock::time_point> deadline,
               std::stop_token stop, std::uint64_t item_size, unsigned threads,
               const OptimizerConfig* guard = nullptr, std::vector<SkippedCandidate>* skipped = nullptr);

    // What the parent knows about a part: a transform to try first and what
    // its forward needs to know (PartHint::context), that transform's output
    // when the parent already ran it (to decide whether to separate the
    // part), where independent sub-streams begin and the hints for them, and
    // whether the part is the parent's remainder (its first part:
    // deflate-rebuild's residual, container-split's skeleton), which is
    // offered only the named transform.
    struct Hint {
        std::string_view transform;
        std::vector<std::string_view> next_transforms{};
        ByteSpan context{};
        Findings::Made* ready = nullptr;
        const std::vector<std::uint64_t>* boundaries = nullptr;
        std::vector<const PartHint*> substreams{};
        bool remainder = false;
    };

    // Decomposes `data` and returns its id in the sink. `digest` is its
    // BLAKE3-256 when known.
    Result<std::uint64_t> put(const Bytes& data, const analysis::Classification& c, const Digest256* digest,
                              std::uint32_t depth, const std::string& part, const Hint& hint);
    // Without a hint (an overload: Clang refuses `Hint{}` as a default
    // argument inside this class, before Hint's initializers are complete).
    Result<std::uint64_t> put(const Bytes& data, const analysis::Classification& c, const Digest256* digest,
                              std::uint32_t depth, const std::string& part) {
        return put(data, c, digest, depth, part, Hint{});
    }

    // Fidelity "content" (D-0069): when no transform is kept for the item
    // as it is, `make(max_inflated)` gives a re-encoding with the same
    // decoded content, or nothing; it is decomposed with its own budget and
    // kept when a transform is kept for it, measured against the item as it
    // is, and reencoded() then holds it. Otherwise the item is stored as it
    // is.
    struct Reencoded {
        Bytes data;
        Digest256 digest{};
    };
    void allow_reencoding(std::function<std::optional<Bytes>(std::uint64_t)> make) {
        reencode_ = std::move(make);
    }
    const std::optional<Reencoded>& reencoded() const { return reencoded_; }

    // Keeps what it finds out in `f`, or uses what another found out (null: nothing).
    void fill(Findings& f) { filled_ = &f; }
    void use(Findings* f) { used_ = f; }

private:
    Result<std::uint64_t> item(const Bytes& data, const analysis::Classification& c, const Digest256* digest,
                               const std::string& part, const Hint& hint);
    Result<std::optional<std::uint64_t>> recorded(const Bytes& data, const analysis::Classification& c,
                                                  const Digest256* digest, const std::string& part,
                                                  const Hint& hint, const Bytes& as_is);
    Result<std::uint64_t> estimate(const std::vector<ByteSpan>& pieces, const BlockHint& hint,
                                   std::uint64_t sample_cap = 1u << 20) const;
    Result<std::uint64_t> measure(const std::vector<ByteSpan>& pieces, const BlockHint& hint,
                                  std::uint64_t sample_cap, std::vector<SkippedCandidate>& skipped) const;
    Result<std::uint64_t> measure_now(const std::vector<ByteSpan>& pieces, const BlockHint& hint,
                                      std::uint64_t sample_cap, std::vector<SkippedCandidate>& skipped) const;
    Result<std::uint64_t> place(const Bytes& data, const analysis::Classification& c, const Digest256* digest,
                                std::uint32_t depth, const std::string& part, const Hint& hint);
    std::vector<const StreamTransform*> candidates(const Bytes& data, const analysis::Classification& c,
                                                   const Hint& hint) const;
    const StreamTransform* hinted(std::string_view key, std::size_t size) const;
    bool worth_separating(ByteSpan piece) const;
    bool room_below(std::uint32_t depth) const;
    std::string memory_cap_text() const;
    std::uint32_t stream_inflation_limit() const;
    TransformRecord record(const StreamTransform& tf, std::uint32_t depth, const std::string& part) const;
    Result<std::optional<std::uint64_t>> split_substreams(const Bytes& data,
                                                          const std::vector<std::uint64_t>& at,
                                                          const std::vector<const PartHint*>& hints,
                                                          const Digest256* digest, std::uint32_t depth,
                                                          const std::string& part);
    // With `sections`, deflate-rebuild may cut the data into sections instead
    // (transforms::deflate_rebuild_sections).
    Result<std::optional<Findings::Made>> run(const StreamTransform& tf, ByteSpan data, ByteSpan context,
                                              TransformRecord& rec,
                                              Findings::Outputs* sections = nullptr) const;
    void keep(Findings::Made made); // for the one who decomposes the file again
    Result<std::optional<std::uint64_t>> apply_sections(const Bytes& data, Findings::Outputs& sections,
                                                        const Digest256* digest, std::uint32_t depth,
                                                        const std::string& part);
    Result<std::optional<std::uint64_t>> attempt(const StreamTransform& tf, const Bytes& data,
                                                 const Digest256* digest, std::uint32_t depth,
                                                 const std::string& part, ByteSpan context,
                                                 Findings::Made* ready,
                                                 std::span<const std::string_view> next_hints = {},
                                                 std::vector<std::string_view>* fallback_hints = nullptr);
    Result<std::optional<std::uint64_t>> apply(const StreamTransform& tf, const Bytes& data,
                                               Findings::Made& made, const Digest256* digest,
                                               std::uint32_t depth, const std::string& part,
                                               std::span<const std::string_view> skeleton_hints,
                                               std::vector<std::optional<Findings::Made>>* ready = nullptr);

    DecompositionSink* sink_;
    std::vector<TransformRecord>& records_;
    const config::Profile& profile_;
    std::string_view name_;
    std::optional<std::chrono::steady_clock::time_point> deadline_;
    std::stop_token stop_;
    unsigned threads_;
    const OptimizerConfig* guard_;
    std::vector<SkippedCandidate>* skipped_;
    std::uint64_t budget_;
    // Nesting depth reachable from the stream being placed: the profile's
    // limit, lowered by depth:<n> (and no_transforms or store) rules of the
    // streams above it and of itself.
    std::uint32_t limit_;
    bool for_dedup_ = false;
    bool measure_ = false;  // a transform asked for it (TransformOutput::measure_parts)
    bool pixels_ = false;   // most bytes of the parts being measured are pixels
    bool pictures_ = false; // they have more pixels than a sample holds
    bool document_ = false; // the item is a PDF or an old Office file
    bool zip_ = false;      // the item is a ZIP file or made as one
    std::uint64_t item_size_;
    std::function<std::optional<Bytes>(std::uint64_t)> reencode_;
    std::optional<Reencoded> reencoded_;
    Findings* filled_ = nullptr;
    Findings* used_ = nullptr;
};

// The profile settings a decomposition depends on: with the guard, block
// selection as well as the transforms, format rules, and decomposition
// limits, so every setting but the name and description. Profiles with
// equal keys decompose every stream identically when no deadline applies.
std::string decomposition_key(const config::Profile& p);

} // namespace packer::engine
