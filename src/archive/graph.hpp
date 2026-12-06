#pragma once
// Typed transformation graph of an archive index (Sections 2.4 and 11).
// Every derived stream is a node naming its method and version and its
// inputs, which are explicit dependencies; stored streams are the leaves.
// Building the graph rejects missing inputs, dependency cycles (whatever the
// identifiers' order), and nesting beyond a depth limit. The graph gives the
// order in which a stream's dependencies are reconstructed and accounts for
// the resources that takes, so a reader can refuse a reconstruction before
// starting it.

#include "archive/format.hpp"
#include "core/error.hpp"

#include <cstdint>
#include <vector>

namespace packer::archive {

class StreamGraph {
public:
    static Result<StreamGraph> build(const Index& index, std::uint64_t max_depth = limits::max_derived_depth);

    // Derived streams on the longest path from `id` to stored data (0 for a
    // stored stream).
    [[nodiscard]] std::uint32_t depth(std::uint64_t id) const {
        return nodes_[static_cast<std::size_t>(id)].depth;
    }
    // Most bytes held at once while `id` is reconstructed whole in memory the
    // way ArchiveReader::stream_bytes does it: the inputs already rebuilt
    // while the next one is rebuilt, then all inputs plus the output.
    [[nodiscard]] std::uint64_t peak_memory(std::uint64_t id) const {
        return nodes_[static_cast<std::size_t>(id)].peak;
    }
    // Bytes the inverse transforms produce while reconstructing `id`: the
    // size of every derived stream on the way, counted once per use.
    [[nodiscard]] std::uint64_t expanded_bytes(std::uint64_t id) const {
        return nodes_[static_cast<std::size_t>(id)].expanded;
    }
    // `id` and every stream it depends on, each once, every stream after all
    // of its inputs (`index` is the one the graph was built from).
    [[nodiscard]] static std::vector<std::uint64_t> reconstruction_order(const Index& index,
                                                                         std::uint64_t id);

private:
    struct Node {
        std::uint32_t depth = 0;
        std::uint64_t peak = 0;     // saturating
        std::uint64_t expanded = 0; // saturating
    };
    std::vector<Node> nodes_;
};

} // namespace packer::archive
