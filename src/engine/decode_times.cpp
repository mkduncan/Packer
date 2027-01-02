#include "engine/decode_times.hpp"

#include "engine/optimizer.hpp"
#include "registry/registry.hpp"

#include <memory>
#include <string>
#include <unordered_map>

namespace packer::engine {
namespace {

struct Expected {
    std::size_t task = 0;
    std::string kind; // as the block optimizer names what it measured
    double modeled = 0;
};

Expected expected_for(const archive::BlockDesc& d) {
    Expected x;
    x.kind = "decode ";
    for (std::size_t i = 0; i < d.stages.size(); ++i) {
        const MethodEntry* e = Registry::instance().find(d.stages[i].method.id);
        if (!e)
            continue;
        const auto params = parse_params(e->info, d.stages[i].params, d.stages[i].method.version);
        const ParamValues p = params ? *params : ParamValues{};
        x.modeled += static_cast<double>(d.raw_size) / 1e6 / modeled_speed(e->info.key, p).decode_mbps;
        x.kind += e->info.key;
        if (i + 1 < d.stages.size())
            x.kind += '+';
        else if (!p.empty())
            x.kind += ":" + std::to_string(p[0]);
    }
    return x;
}

} // namespace

void watch_decoding(archive::ArchiveReader& r, std::span<const std::uint64_t> blocks, unsigned threads,
                    WorkMeter& meter) {
    meter.reset(threads);
    auto known = std::make_shared<std::unordered_map<std::uint64_t, Expected>>();
    for (const std::uint64_t b : blocks) {
        const archive::BlockDesc& d = r.index().blocks[static_cast<std::size_t>(b)];
        Expected x = expected_for(d);
        x.task = meter.add(d.raw_size, x.kind, x.modeled);
        known->emplace(b, std::move(x));
    }
    r.watch_decoding([known, &meter](std::uint64_t block, bool done) {
        const auto it = known->find(block);
        if (it == known->end())
            return;
        const Expected& x = it->second;
        if (!done)
            meter.run(x.task, meter.expect(x.kind, x.modeled), 0);
        else if (const auto took = meter.finish(x.task))
            meter.measured(x.task, x.kind, x.modeled, *took);
    });
}

} // namespace packer::engine
