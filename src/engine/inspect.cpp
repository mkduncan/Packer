#include "engine/inspect.hpp"

#include "archive/pipeline.hpp"
#include "archive/recovery.hpp"
#include "core/unicode.hpp"
#include "engine/content_settings.hpp"
#include "engine/report_json.hpp"
#include "engine/verify.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>

namespace packer::engine {

namespace {

std::string method_key(const archive::MethodRef& m) {
    const MethodEntry* e = Registry::instance().find(m.id);
    return e ? std::string(e->info.key) : std::format("unknown-{:#06x}", m.id);
}

// Depth first over the stream graph (validated acyclic by the reader). A
// shared input appears once per use, so the listing is capped.
DecomposedFile decomposition(const archive::Index& x, std::uint64_t entry) {
    DecomposedFile f;
    f.path = entry_display_path(x, entry);
    struct Item {
        std::uint64_t id;
        std::string part;
        std::uint32_t level;
    };
    std::vector<Item> stack{{x.entries[static_cast<std::size_t>(entry)].stream, {}, 0}};
    while (!stack.empty()) {
        if (f.nodes.size() == kMaxTreeNodes) {
            f.truncated = true;
            break;
        }
        Item it = std::move(stack.back());
        stack.pop_back();
        const auto& st = x.streams[static_cast<std::size_t>(it.id)];
        const bool derived = st.kind == archive::StreamKind::derived;
        f.nodes.push_back({it.part, it.level, derived ? method_key(st.method) : "stored", st.size});
        if (!derived)
            continue;
        for (std::size_t k = st.inputs.size(); k-- > 0;)
            stack.push_back({st.inputs[k],
                             it.part.empty() ? std::to_string(k + 1) : it.part + "/" + std::to_string(k + 1),
                             it.level + 1});
    }
    return f;
}

} // namespace

ArchiveSummary summarize(const archive::ArchiveReader& r, bool trees) {
    using namespace archive;
    ArchiveSummary s;
    const Index& x = r.index();
    s.path = path_text(r.path());
    s.format_major = r.header().format_major;
    s.format_minor = r.header().format_minor;
    s.uuid_hex = to_hex(ByteSpan(r.header().uuid.data(), r.header().uuid.size()));
    s.writer = unicode::to_display_utf8(x.writer);
    s.archive_size = r.archive_size();
    s.encryption_overhead_bytes = r.encryption_overhead();
    if (r.header().optional_features & optional_feature::recovery_record)
        if (const auto file = fs::InputFile::open(r.path()))
            if (const auto record = find_recovery_record(*file, s.archive_size, [](std::uint64_t) {
                                        return Status{};
                                    }).value_or(std::nullopt)) {
                const RecoveryLayout& l = record->layout;
                s.recovery_bytes = l.archive_size - kTrailerSize - l.record_offset;
                s.recovery_data_sectors = l.record_offset / kSectorSize;
                s.recovery_parity_sectors = l.parity;
            }
    s.index_warning = r.index_warning();
    s.entries = x.entries.size();
    for (const auto& e : x.entries) {
        switch (e.type) {
        case EntryType::file:
            ++s.files;
            s.content_bytes += e.size;
            break;
        case EntryType::directory:
            ++s.directories;
            break;
        case EntryType::symlink:
            ++s.symlinks;
            break;
        case EntryType::hardlink:
            ++s.hardlinks;
            break;
        case EntryType::special:
            ++s.specials;
            break;
        }
    }
    s.blocks = x.blocks.size();
    s.chunks = x.chunks.size();
    s.streams = x.streams.size();
    std::map<std::pair<std::uint16_t, std::uint16_t>, MethodUse> uses;
    std::map<std::pair<std::uint16_t, std::uint16_t>, std::map<std::string, std::uint64_t>> settings;
    std::set<std::uint64_t> dep_streams;
    for (const auto& b : x.blocks) {
        if (!b.dependencies.empty())
            ++s.dependent_blocks;
        for (const auto dep : b.dependencies)
            if (dep < x.streams.size() && dep_streams.insert(dep).second)
                s.dependency_bytes += x.streams[static_cast<std::size_t>(dep)].size;
        s.raw_block_bytes += b.raw_size;
        s.stored_block_bytes += b.stored_size;
        if (auto m = block_decode_memory(b)) {
            s.max_block_decode_memory = std::max(s.max_block_decode_memory, *m);
        } else {
            // Unavailable method: fall back to the descriptor's recorded figure.
            std::uint64_t inter = 0;
            for (std::size_t k = 1; k < b.stages.size(); ++k)
                inter = std::max(inter, b.stages[k].input_size);
            const std::uint64_t mult = b.stages.size() > 2 ? 2 : 1;
            const std::uint64_t est = b.raw_size + inter * mult + b.decode_memory;
            s.max_block_decode_memory = std::max(s.max_block_decode_memory, est);
        }
        for (const auto& st : b.stages) {
            ++uses[{st.method.id, st.method.version}].blocks;
            const MethodEntry* e = Registry::instance().find(st.method.id);
            if (!e || !e->block || std::ranges::none_of(e->info.params, [](const ParamSpec& p) {
                    return p.general.has_value();
                }))
                continue;
            auto params = parse_params(e->info, st.params, st.method.version);
            if (!params)
                continue;
            if (&st == &b.stages.back()) // it wrote the packed data
                if (const auto start = r.peek_block_payload(static_cast<std::uint64_t>(&b - x.blocks.data()),
                                                            BlockMethod::kPeek))
                    e->block->read_from_data(*start, *params);
            if (const std::string special = special_values(e->info, *params); !special.empty())
                ++settings[{st.method.id, st.method.version}][special];
        }
    }
    s.dependency_streams = dep_streams.size();
    std::vector<std::uint32_t> chunk_refs(x.chunks.size(), 0), stream_refs(x.streams.size(), 0);
    auto ref_stream = [&](std::uint64_t id) {
        if (id >= x.streams.size())
            return;
        if (stream_refs[static_cast<std::size_t>(id)]++ > 0) {
            ++s.shared_stream_refs;
            s.shared_stream_bytes += x.streams[static_cast<std::size_t>(id)].size;
        }
    };
    for (const auto& e : x.entries) {
        if (e.type == EntryType::file)
            ref_stream(e.stream);
        for (const auto& a : e.meta.alt_streams)
            ref_stream(a.stream);
    }
    for (const auto& st : x.streams) {
        if (st.kind == StreamKind::derived) {
            for (const auto in : st.inputs)
                ref_stream(in);
            continue;
        }
        for (const auto& rg : st.chunks)
            for (std::uint64_t c = rg.first; c < rg.first + rg.count && c < x.chunks.size(); ++c)
                ++chunk_refs[static_cast<std::size_t>(c)];
    }
    // Block bytes referenced more than once: a chunk referenced again, or a
    // chunk descriptor over bytes another descriptor covers (D-0034).
    std::map<std::uint64_t, std::vector<std::pair<std::uint64_t, std::uint64_t>>>
        regions; // block -> [offset, end)
    std::uint64_t referenced = 0;
    for (std::size_t c = 0; c < x.chunks.size(); ++c) {
        if (!chunk_refs[c])
            continue;
        const auto& ch = x.chunks[c];
        referenced += chunk_refs[c] * ch.length;
        s.duplicate_chunk_refs += chunk_refs[c] - 1;
        regions[ch.block].emplace_back(ch.offset, ch.offset + ch.length);
    }
    std::uint64_t distinct = 0;
    for (auto& [block, rs] : regions) {
        std::sort(rs.begin(), rs.end());
        std::uint64_t lo = rs.front().first, hi = rs.front().second;
        for (std::size_t k = 1; k < rs.size(); ++k) {
            if (rs[k].first < hi) {
                ++s.duplicate_chunk_refs;
                hi = std::max(hi, rs[k].second);
                continue;
            }
            distinct += hi - lo;
            lo = rs[k].first;
            hi = rs[k].second;
        }
        distinct += hi - lo;
    }
    s.duplicate_chunk_bytes = referenced - distinct;
    for (std::uint64_t i = 0; i < x.streams.size(); ++i) {
        const auto& st = x.streams[static_cast<std::size_t>(i)];
        if (st.kind != StreamKind::derived)
            continue;
        ++s.derived_streams;
        ++uses[{st.method.id, st.method.version}].streams;
        s.max_nesting = std::max(s.max_nesting, r.graph().depth(i));
    }
    if (trees)
        for (std::uint64_t e = 0; e < x.entries.size(); ++e) {
            const auto& en = x.entries[static_cast<std::size_t>(e)];
            if (en.type == EntryType::file && en.size && en.stream < x.streams.size() &&
                x.streams[static_cast<std::size_t>(en.stream)].kind == StreamKind::derived)
                s.decompositions.push_back(decomposition(x, e));
        }
    const auto& reg = Registry::instance();
    for (auto& [k, u] : uses) {
        u.id = k.first;
        u.version = k.second;
        u.settings.assign(settings[k].begin(), settings[k].end());
        const MethodEntry* e = reg.find(u.id);
        u.key = e ? std::string(e->info.key) : std::format("unknown-{:#06x}", u.id);
        u.available = reg.can_decode(u.id, u.version);
        if (!u.available) {
            if (!e)
                u.reason = "method identifier unknown to this build";
            else if (e->availability != Availability::available)
                u.reason = std::string(e->unavailable_reason);
            else
                u.reason = std::format("archive uses method version {}, this build decodes up to {}",
                                       u.version, e->info.version);
            s.decodable = false;
        }
        s.methods.push_back(u);
    }
    const auto mf = x.mandatory_features;
    if (mf & mandatory::shared_chunks)
        s.mandatory_features.push_back("shared_chunks");
    if (mf & mandatory::derived_streams)
        s.mandatory_features.push_back("derived_streams");
    if (mf & mandatory::block_dependencies)
        s.mandatory_features.push_back("block_dependencies");
    if (mf & mandatory::compact_index)
        s.mandatory_features.push_back("compact_index");
    if (mf & mandatory::encryption)
        s.mandatory_features.push_back("encryption");
    const auto of = x.optional_features;
    if (of & optional_feature::redundant_index)
        s.optional_features.push_back("redundant_index");
    if (of & optional_feature::deterministic)
        s.optional_features.push_back("deterministic");
    if (of & optional_feature::statistics)
        s.optional_features.push_back("statistics");
    if (of & optional_feature::recovery_record)
        s.optional_features.push_back("recovery_record");
    return s;
}

std::string summary_to_json(const ArchiveSummary& s) {
    nlohmann::json j;
    j["path"] = s.path;
    j["format"] = std::format("{}.{}", s.format_major, s.format_minor);
    j["uuid"] = s.uuid_hex;
    j["writer"] = s.writer;
    j["archive_size"] = s.archive_size;
    j["encryption_overhead_bytes"] = s.encryption_overhead_bytes;
    if (s.recovery_bytes)
        j["recovery_record"] = {{"bytes", s.recovery_bytes},
                                {"data_sectors", s.recovery_data_sectors},
                                {"repairable_sectors", s.recovery_parity_sectors}};
    j["entries"] = {{"total", s.entries},     {"files", s.files},         {"directories", s.directories},
                    {"symlinks", s.symlinks}, {"hardlinks", s.hardlinks}, {"special", s.specials}};
    j["content_bytes"] = s.content_bytes;
    j["expansion"] =
        s.archive_size ? static_cast<double>(s.content_bytes) / static_cast<double>(s.archive_size) : 0.0;
    j["blocks"] = s.blocks;
    j["chunks"] = s.chunks;
    j["streams"] = s.streams;
    j["derived_streams"] = s.derived_streams;
    j["max_nesting"] = s.max_nesting;
    j["raw_block_bytes"] = s.raw_block_bytes;
    j["stored_block_bytes"] = s.stored_block_bytes;
    j["max_block_decode_memory"] = s.max_block_decode_memory;
    j["deduplication"] = {{"duplicate_chunk_refs", s.duplicate_chunk_refs},
                          {"duplicate_chunk_bytes", s.duplicate_chunk_bytes},
                          {"shared_stream_refs", s.shared_stream_refs},
                          {"shared_stream_bytes", s.shared_stream_bytes}};
    j["dependencies"] = {{"blocks", s.dependent_blocks},
                         {"streams", s.dependency_streams},
                         {"stream_bytes", s.dependency_bytes}};
    j["mandatory_features"] = s.mandatory_features;
    j["optional_features"] = s.optional_features;
    nlohmann::json m = nlohmann::json::array();
    for (const auto& u : s.methods) {
        nlohmann::json o = {{"id", u.id},         {"version", u.version},
                            {"key", u.key},       {"available", u.available},
                            {"blocks", u.blocks}, {"streams", u.streams}};
        if (!u.available)
            o["reason"] = u.reason;
        for (const auto& [setting, blocks] : u.settings)
            o["settings"][setting] = blocks;
        m.push_back(std::move(o));
    }
    j["methods"] = std::move(m);
    j["decodable"] = s.decodable;
    if (!s.index_warning.empty())
        j["index_warning"] = s.index_warning;
    if (!s.decompositions.empty()) {
        nlohmann::json d = nlohmann::json::array();
        for (const auto& f : s.decompositions) {
            nlohmann::json nodes = nlohmann::json::array();
            for (const auto& n : f.nodes)
                nodes.push_back(
                    {{"part", n.part}, {"level", n.level}, {"method", n.method}, {"size", n.size}});
            d.push_back({{"path", f.path}, {"nodes", std::move(nodes)}, {"truncated", f.truncated}});
        }
        j["decompositions"] = std::move(d);
    }
    return j.dump(2);
}

std::string summary_to_text(const ArchiveSummary& s) {
    std::string t;
    t += std::format("Archive:         {}\n", s.path);
    t += std::format("Format:          {}.{}  (uuid {})\n", s.format_major, s.format_minor, s.uuid_hex);
    t += std::format("Written by:      {}\n", s.writer);
    t += std::format("Size:            {} bytes\n", s.archive_size);
    if (s.encryption_overhead_bytes)
        t += std::format(
            "Encryption:      XChaCha20-Poly1305, key from Argon2id; {} bytes of key record and tags\n",
            s.encryption_overhead_bytes);
    if (s.recovery_bytes)
        t += std::format(
            "Recovery:        repairs up to {} damaged sectors of 4096 bytes among {}; {} bytes\n",
            s.recovery_parity_sectors, s.recovery_data_sectors + s.recovery_parity_sectors, s.recovery_bytes);
    t += std::format(
        "Entries:         {} ({} files, {} directories, {} symlinks, {} hard links, {} special)\n", s.entries,
        s.files, s.directories, s.symlinks, s.hardlinks, s.specials);
    t += std::format(
        "Content:         {} bytes ({:.2f} times the archive)\n", s.content_bytes,
        s.archive_size ? static_cast<double>(s.content_bytes) / static_cast<double>(s.archive_size) : 0.0);
    t += std::format("Blocks:          {} ({} raw -> {} stored bytes)\n", s.blocks, s.raw_block_bytes,
                     s.stored_block_bytes);
    t += std::format("Chunks/streams:  {} / {} ({} derived{})\n", s.chunks, s.streams, s.derived_streams,
                     s.max_nesting > 1 ? std::format(", nested {} levels deep", s.max_nesting) : "");
    t += std::format("Decode memory:   up to {} bytes per block\n", s.max_block_decode_memory);
    if (s.duplicate_chunk_refs || s.shared_stream_refs)
        t += std::format(
            "Deduplication:   {} repeated chunk references ({} bytes), {} shared stream references "
            "({} bytes)\n",
            s.duplicate_chunk_refs, s.duplicate_chunk_bytes, s.shared_stream_refs, s.shared_stream_bytes);
    if (s.dependent_blocks)
        t += std::format(
            "Dependencies:    {} streams ({} bytes) read by {} blocks (dictionaries, delta bases)\n",
            s.dependency_streams, s.dependency_bytes, s.dependent_blocks);
    auto list = [](const std::vector<std::string>& v) {
        std::string r;
        for (const auto& x : v)
            r += (r.empty() ? "" : ", ") + x;
        return r.empty() ? std::string("none") : r;
    };
    t += std::format("Mandatory:       {}\n", list(s.mandatory_features));
    t += std::format("Optional:        {}\n", list(s.optional_features));
    t += "Methods:\n";
    for (const auto& u : s.methods) {
        t += std::format("  {:<16} id {:#06x} v{}  blocks {}  streams {}  {}\n", u.key, u.id, u.version,
                         u.blocks, u.streams, u.available ? "available" : "UNAVAILABLE: " + u.reason);
        for (const auto& [setting, blocks] : u.settings)
            t += std::format("  {:<16} {} of these blocks with {}\n", "", blocks, setting);
    }
    t += std::format("Decodable here:  {}\n", s.decodable ? "yes" : "no");
    if (!s.index_warning.empty())
        t += "Warning:         " + s.index_warning + "\n";
    if (!s.decompositions.empty()) {
        t += "Decomposition trees:\n";
        for (const auto& f : s.decompositions) {
            t += "  " + f.path + "\n";
            for (const auto& n : f.nodes)
                t += std::format("{:{}}{}{} ({} bytes)\n", "", 4 + 2 * n.level,
                                 n.part.empty() ? "" : n.part + ": ", n.method, n.size);
            if (f.truncated)
                t += std::format("    ... more than {} streams; listing stopped\n", kMaxTreeNodes);
        }
    }
    return t;
}

} // namespace packer::engine
