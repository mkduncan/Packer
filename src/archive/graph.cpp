#include "archive/graph.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

namespace packer::archive {
namespace {

std::uint64_t sat_add(std::uint64_t a, std::uint64_t b) {
    return a > std::numeric_limits<std::uint64_t>::max() - b ? std::numeric_limits<std::uint64_t>::max()
                                                             : a + b;
}

Error graph_error(std::uint64_t id, const std::string& what) {
    return Error{ErrorCode::corrupt, "stream graph: stream " + std::to_string(id) + ": " + what};
}

} // namespace

Result<StreamGraph> StreamGraph::build(const Index& index, std::uint64_t max_depth) {
    StreamGraph g;
    const auto& streams = index.streams;
    g.nodes_.resize(streams.size());
    // Iterative depth-first search; a node is finished once all its inputs
    // are. Reaching a node that is still open closes a cycle.
    enum : std::uint8_t { fresh, open, done };
    std::vector<std::uint8_t> state(streams.size(), fresh);
    std::vector<std::pair<std::size_t, std::size_t>> stack; // node, next input
    for (std::size_t root = 0; root < streams.size(); ++root) {
        if (state[root] != fresh)
            continue;
        stack.emplace_back(root, 0);
        state[root] = open;
        while (!stack.empty()) {
            auto& [n, next] = stack.back();
            const StreamDesc& s = streams[n];
            if (s.kind == StreamKind::derived && s.inputs.empty())
                return std::unexpected(graph_error(n, "derived stream without inputs"));
            if (s.kind == StreamKind::derived && next < s.inputs.size()) {
                const std::uint64_t in = s.inputs[next++];
                if (in >= streams.size())
                    return std::unexpected(graph_error(n, "input " + std::to_string(in) + " does not exist"));
                const auto j = static_cast<std::size_t>(in);
                if (state[j] == open)
                    return std::unexpected(
                        graph_error(n, "dependency cycle through stream " + std::to_string(in)));
                if (state[j] == fresh) {
                    state[j] = open;
                    stack.emplace_back(j, 0);
                }
                continue;
            }
            Node& node = g.nodes_[n];
            if (s.kind == StreamKind::stored) {
                node.peak = s.size;
            } else {
                std::uint64_t held = 0, peak = 0, expanded = s.size, depth = 0;
                for (const auto in : s.inputs) {
                    const Node& c = g.nodes_[static_cast<std::size_t>(in)];
                    peak = std::max(peak, sat_add(held, c.peak));
                    held = sat_add(held, streams[static_cast<std::size_t>(in)].size);
                    expanded = sat_add(expanded, c.expanded);
                    depth = std::max<std::uint64_t>(depth, c.depth);
                }
                node.peak = std::max(peak, sat_add(held, s.size));
                node.expanded = expanded;
                if (depth + 1 > max_depth)
                    return std::unexpected(
                        graph_error(n, "nesting depth exceeds " + std::to_string(max_depth)));
                node.depth = static_cast<std::uint32_t>(depth + 1);
            }
            state[n] = done;
            stack.pop_back();
        }
    }
    return g;
}

std::vector<std::uint64_t> StreamGraph::reconstruction_order(const Index& index, std::uint64_t id) {
    std::vector<std::uint64_t> order;
    std::vector<bool> seen(index.streams.size(), false);
    std::vector<std::pair<std::uint64_t, std::size_t>> stack{{id, 0}};
    seen[static_cast<std::size_t>(id)] = true;
    while (!stack.empty()) {
        auto& [n, next] = stack.back();
        const StreamDesc& s = index.streams[static_cast<std::size_t>(n)];
        if (s.kind == StreamKind::derived && next < s.inputs.size()) {
            const std::uint64_t in = s.inputs[next++];
            if (!seen[static_cast<std::size_t>(in)]) {
                seen[static_cast<std::size_t>(in)] = true;
                stack.emplace_back(in, 0);
            }
            continue;
        }
        order.push_back(n);
        stack.pop_back();
    }
    return order;
}

} // namespace packer::archive
