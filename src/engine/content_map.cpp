#include "engine/content_map.hpp"

#include "core/hash.hpp"
#include "core/unicode.hpp"
#include "engine/optimizer.hpp"
#include "engine/verify.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <format>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <unordered_set>

namespace packer::engine {

using namespace archive;

namespace {

std::string method_key(const MethodRef& m) {
    const MethodEntry* e = Registry::instance().find(m.id);
    return e ? std::string(e->info.key) : std::format("unknown-{:#06x}", m.id);
}

// The streams holding an entry's content: a file's stream and every
// alternate stream.
std::vector<std::uint64_t> content_streams(const Entry& e) {
    std::vector<std::uint64_t> v;
    if (e.type == EntryType::file)
        v.push_back(e.stream);
    for (const auto& a : e.meta.alt_streams)
        v.push_back(a.stream);
    return v;
}

// UTC through the C runtime (no time-zone database; static-link policy).
std::string utc_time(std::int64_t ns) {
    const std::int64_t s = ns >= 0 ? ns / 1'000'000'000 : -((-ns + 999'999'999) / 1'000'000'000);
    const std::time_t t = static_cast<std::time_t>(s);
    std::tm tm{};
#if defined(_WIN32)
    if (gmtime_s(&tm, &t) != 0)
        return std::to_string(ns) + " ns";
#else
    if (!gmtime_r(&t, &tm))
        return std::to_string(ns) + " ns";
#endif
    char buf[32]{};
    const std::size_t n = std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    if (!n)
        return std::to_string(ns) + " ns";
    return std::format("{}.{:09} UTC", std::string_view(buf, n), ns - s * 1'000'000'000);
}

std::string win_attributes(std::uint32_t a) {
    static constexpr std::pair<std::uint32_t, const char*> kNames[] = {
        {0x1, "read-only"},    {0x2, "hidden"},     {0x4, "system"},
        {0x10, "directory"},   {0x20, "archive"},   {0x80, "normal"},
        {0x100, "temporary"},  {0x200, "sparse"},   {0x400, "reparse point"},
        {0x800, "compressed"}, {0x1000, "offline"}, {0x2000, "not content-indexed"},
        {0x4000, "encrypted"}};
    std::string s = std::format("{:#010x}", a);
    std::string names;
    for (const auto& [bit, name] : kNames)
        if (a & bit)
            names += (names.empty() ? "" : ", ") + std::string(name);
    return names.empty() ? s : s + " (" + names + ")";
}

const char* type_name(EntryType t) {
    switch (t) {
    case EntryType::file:
        return "file";
    case EntryType::directory:
        return "directory";
    case EntryType::symlink:
        return "symbolic link";
    case EntryType::hardlink:
        return "hard link";
    case EntryType::special:
        return "special file";
    }
    return "?";
}

std::vector<std::pair<std::string, std::string>> metadata_lines(const Index& x, const Entry& e) {
    std::vector<std::pair<std::string, std::string>> v;
    const Metadata& m = e.meta;
    if (e.name_encoding != NameEncoding::utf8)
        v.emplace_back("name encoding", e.name_encoding == NameEncoding::wtf8
                                            ? "WTF-8 (unpaired UTF-16 surrogates)"
                                            : "raw bytes (not valid UTF-8)");
    if (e.type == EntryType::symlink) {
        v.emplace_back("link target", unicode::to_display_utf8(e.link_target));
        v.emplace_back("link kind", e.link_kind == LinkKind::junction      ? "junction"
                                    : e.link_kind == LinkKind::symlink_dir ? "directory symbolic link"
                                                                           : "file symbolic link");
    }
    if (e.type == EntryType::hardlink && e.hardlink_target < x.entries.size())
        v.emplace_back("hard link to", entry_display_path(x, e.hardlink_target));
    if (e.type == EntryType::special) {
        static constexpr const char* kKinds[] = {"FIFO", "character device", "block device", "socket"};
        v.emplace_back("special kind", kKinds[static_cast<int>(e.special) & 3]);
        v.emplace_back("device", std::format("{:#x}", e.device));
    }
    if (m.mtime_ns)
        v.emplace_back("modified", utc_time(*m.mtime_ns));
    if (m.btime_ns)
        v.emplace_back("created", utc_time(*m.btime_ns));
    if (m.atime_ns)
        v.emplace_back("accessed", utc_time(*m.atime_ns));
    if (m.win_attributes)
        v.emplace_back("Windows attributes", win_attributes(*m.win_attributes));
    if (m.posix_mode)
        v.emplace_back("POSIX mode", std::format("{:o}", *m.posix_mode));
    if (m.uid)
        v.emplace_back("user id", std::to_string(*m.uid));
    if (m.gid)
        v.emplace_back("group id", std::to_string(*m.gid));
    if (m.owner)
        v.emplace_back("owner", unicode::to_display_utf8(*m.owner));
    if (m.group)
        v.emplace_back("group", unicode::to_display_utf8(*m.group));
    if (m.security_descriptor)
        v.emplace_back("security descriptor", std::format("{} bytes", m.security_descriptor->size()));
    for (const auto& [name, value] : m.xattrs)
        v.emplace_back("extended attribute",
                       std::format("{} ({} bytes)", unicode::to_display_utf8(name), value.size()));
    for (const auto& a : m.alt_streams)
        v.emplace_back("alternate stream",
                       std::format("{} ({} bytes, BLAKE3-256 {})", unicode::to_display_utf8(a.name), a.size,
                                   to_hex(a.digest)));
    if (!m.sparse_data_ranges.empty()) {
        std::uint64_t data = 0;
        for (const auto& [off, len] : m.sparse_data_ranges)
            data += len;
        v.emplace_back("sparse file",
                       std::format("{} data ranges, {} bytes of data", m.sparse_data_ranges.size(), data));
    }
    if (m.content_origin) {
        const std::string what = m.content_origin->kind == 1   ? "PNG image data deflated again"
                                 : m.content_origin->kind == 2 ? "gzip stream deflated again"
                                 : m.content_origin->kind == 3 ? "Zstandard frame compressed again"
                                 : m.content_origin->kind == 4 ? "bzip2 stream compressed again"
                                 : m.content_origin->kind == 5 ? "xz stream compressed again"
                                 : m.content_origin->kind == 6 ? "ZIP DEFLATE entries deflated again"
                                 : m.content_origin->kind == 7 ? "WebP lossless image compressed again"
                                 : m.content_origin->kind == 8
                                     ? "JPEG XL lossless image compressed again"
                                     : "unknown kind " + std::to_string(m.content_origin->kind);
        v.emplace_back("re-encoded", std::format("{}; the original was {} bytes, BLAKE3 {}", what,
                                                 m.content_origin->size, to_hex(m.content_origin->digest)));
    }
    if (!m.unknown_optional.empty())
        v.emplace_back("unknown optional fields",
                       std::format("{} (preserved, ignored)", m.unknown_optional.size()));
    return v;
}

} // namespace

template <class F>
void ContentMap::for_each_stream_chunk(std::uint64_t stream, F&& f) const {
    std::vector<std::uint64_t> stack{stream};
    while (!stack.empty()) {
        const std::uint64_t id = stack.back();
        stack.pop_back();
        if (id >= x_.streams.size())
            continue;
        const StreamDesc& s = x_.streams[static_cast<std::size_t>(id)];
        if (s.kind == StreamKind::derived) {
            for (std::size_t k = s.inputs.size(); k-- > 0;)
                stack.push_back(s.inputs[k]);
            continue;
        }
        for (const auto& r : s.chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count && c < x_.chunks.size(); ++c)
                f(c);
    }
}

template <class F>
void ContentMap::for_each_chunk(std::uint64_t entry, F&& f) const {
    for (const auto s : content_streams(x_.entries[static_cast<std::size_t>(entry)]))
        for_each_stream_chunk(s, f);
}

ContentMap::ContentMap(const Index& index) : x_(index) {
    const std::size_t nc = x_.chunks.size(), nb = x_.blocks.size(), ne = x_.entries.size();
    std::vector<std::uint64_t> desc_len(nb, 0);
    for (const auto& c : x_.chunks)
        if (c.block < nb)
            desc_len[static_cast<std::size_t>(c.block)] += c.length;
    share_.assign(nc, 0.0);
    for (std::size_t c = 0; c < nc; ++c) {
        const auto b = static_cast<std::size_t>(x_.chunks[c].block);
        if (b < nb && desc_len[b])
            share_[c] = static_cast<double>(x_.blocks[b].stored_size) *
                        static_cast<double>(x_.chunks[c].length) / static_cast<double>(desc_len[b]);
    }
    refs_.assign(nc, 0);
    for (std::size_t e = 0; e < ne; ++e)
        for_each_chunk(e, [&](std::uint64_t c) { ++refs_[static_cast<std::size_t>(c)]; });
    attributed_.assign(ne, 0);
    codecs_of_.assign(ne, 0);
    codec_names_.push_back("-");
    std::map<std::string, std::uint32_t> names;
    for (std::size_t e = 0; e < ne; ++e) {
        double a = 0;
        std::set<std::string> codecs;
        for_each_chunk(e, [&](std::uint64_t c) {
            a += share_[static_cast<std::size_t>(c)] / refs_[static_cast<std::size_t>(c)];
            const auto b = static_cast<std::size_t>(x_.chunks[static_cast<std::size_t>(c)].block);
            if (b < nb && !x_.blocks[b].stages.empty())
                codecs.insert(method_key(x_.blocks[b].stages.back().method));
        });
        attributed_[e] = static_cast<std::uint64_t>(std::llround(a));
        if (codecs.empty())
            continue;
        std::string joined;
        for (const auto& k : codecs)
            joined += (joined.empty() ? "" : ", ") + k;
        const auto [it, fresh] = names.try_emplace(joined, static_cast<std::uint32_t>(codec_names_.size()));
        if (fresh)
            codec_names_.push_back(joined);
        codecs_of_[e] = it->second;
    }
    double read = 0, stored = 0;
    for (std::size_t c = 0; c < nc; ++c)
        if (refs_[c])
            read += share_[c];
    for (const auto& b : x_.blocks)
        stored += static_cast<double>(b.stored_size);
    unattributed_ = static_cast<std::uint64_t>(std::llround(std::max(0.0, stored - read)));
}

const std::string& ContentMap::codecs(std::uint64_t entry) const {
    return codec_names_[codecs_of_[static_cast<std::size_t>(entry)]];
}

EntryDetails ContentMap::details(std::uint64_t entry) const {
    EntryDetails d;
    const Entry& e = x_.entries[static_cast<std::size_t>(entry)];
    d.entry = entry;
    d.path = entry_display_path(x_, entry);
    d.type = e.type;
    d.size = e.size;
    if (e.type == EntryType::file) {
        d.digest = to_hex(e.digest);
        // The decomposition tree (as `inspect --tree` lists it).
        struct Item {
            std::uint64_t id;
            std::string part;
            std::uint32_t level;
        };
        std::vector<Item> stack{{e.stream, {}, 0}};
        while (!stack.empty()) {
            if (d.streams.size() == kMaxTreeNodes) {
                d.streams_truncated = true;
                break;
            }
            Item it = std::move(stack.back());
            stack.pop_back();
            if (it.id >= x_.streams.size())
                continue;
            const auto& st = x_.streams[static_cast<std::size_t>(it.id)];
            const bool derived = st.kind == StreamKind::derived;
            d.streams.push_back({it.part, it.level, derived ? method_key(st.method) : "stored", st.size});
            if (!derived)
                continue;
            for (std::size_t k = st.inputs.size(); k-- > 0;)
                stack.push_back(
                    {st.inputs[k],
                     it.part.empty() ? std::to_string(k + 1) : it.part + "/" + std::to_string(k + 1),
                     it.level + 1});
        }
    }
    std::set<std::string> transforms;
    for (const auto& n : d.streams)
        if (n.method != "stored")
            transforms.insert(n.method);
    std::map<std::uint64_t, std::pair<std::uint64_t, double>> per_block; // block -> bytes, attributed
    std::unordered_set<std::uint64_t> shared_chunks;
    for_each_chunk(entry, [&](std::uint64_t c) {
        const auto& ch = x_.chunks[static_cast<std::size_t>(c)];
        auto& pb = per_block[ch.block];
        pb.first += ch.length;
        pb.second += share_[static_cast<std::size_t>(c)] / refs_[static_cast<std::size_t>(c)];
        ++d.chunk_refs;
        if (refs_[static_cast<std::size_t>(c)] > 1) {
            ++d.shared_refs;
            d.shared_bytes += ch.length;
            shared_chunks.insert(c);
        }
    });
    double total = 0;
    for (const auto& [b, use] : per_block) {
        if (b >= x_.blocks.size())
            continue;
        const BlockDesc& bd = x_.blocks[static_cast<std::size_t>(b)];
        EntryBlockUse u;
        u.block = b;
        u.method = describe_stages(bd.stages);
        u.raw_size = bd.raw_size;
        u.stored_size = bd.stored_size;
        u.bytes = use.first;
        u.attributed = static_cast<std::uint64_t>(std::llround(use.second));
        u.reads = bd.dependencies;
        for (std::size_t s = 0; s + 1 < bd.stages.size(); ++s)
            transforms.insert(method_key(bd.stages[s].method));
        total += use.second;
        d.blocks.push_back(std::move(u));
    }
    d.attributed = static_cast<std::uint64_t>(std::llround(total));
    d.transforms.assign(transforms.begin(), transforms.end());

    // Other entries stored as the same stream, and entries reading its
    // shared chunks.
    const auto mine = content_streams(e);
    for (std::size_t o = 0; o < x_.entries.size(); ++o) {
        if (o == entry)
            continue;
        const auto theirs = content_streams(x_.entries[o]);
        const bool same = std::any_of(theirs.begin(), theirs.end(), [&](std::uint64_t s) {
            return std::find(mine.begin(), mine.end(), s) != mine.end();
        });
        if (same) {
            if (d.same_content.size() < kMaxListed)
                d.same_content.push_back(entry_display_path(x_, o));
            ++d.same_content_count;
            continue;
        }
        if (shared_chunks.empty())
            continue;
        bool hit = false;
        for (const auto s : theirs)
            for_each_stream_chunk(s, [&](std::uint64_t c) { hit = hit || shared_chunks.contains(c); });
        if (hit) {
            if (d.shares_chunks_with.size() < kMaxListed)
                d.shares_chunks_with.push_back(entry_display_path(x_, o));
            ++d.shares_chunks_count;
        }
    }
    d.metadata = metadata_lines(x_, e);
    return d;
}

std::vector<std::uint64_t> ContentMap::affected_entries(const std::vector<std::uint64_t>& blocks) const {
    std::vector<bool> damaged(x_.blocks.size(), false);
    for (const auto b : blocks)
        if (b < damaged.size())
            damaged[static_cast<std::size_t>(b)] = true;
    // A block reading a stream stored in a damaged block cannot be decoded
    // either (dependencies point to earlier blocks; repeat until stable).
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t b = 0; b < x_.blocks.size(); ++b) {
            if (damaged[b])
                continue;
            bool hit = false;
            for (const auto s : x_.blocks[b].dependencies)
                for_each_stream_chunk(s, [&](std::uint64_t c) {
                    const auto cb = x_.chunks[static_cast<std::size_t>(c)].block;
                    hit = hit || (cb < damaged.size() && damaged[static_cast<std::size_t>(cb)]);
                });
            if (hit)
                damaged[b] = changed = true;
        }
    }
    std::vector<std::uint64_t> out;
    for (std::size_t e = 0; e < x_.entries.size(); ++e) {
        bool hit = false;
        for_each_chunk(e, [&](std::uint64_t c) {
            const auto cb = x_.chunks[static_cast<std::size_t>(c)].block;
            hit = hit || (cb < damaged.size() && damaged[static_cast<std::size_t>(cb)]);
        });
        if (hit)
            out.push_back(e);
    }
    return out;
}

std::string entry_details_to_json(const EntryDetails& d) {
    using nlohmann::json;
    json j;
    j["entry"] = d.entry;
    j["path"] = d.path;
    j["type"] = type_name(d.type);
    j["size"] = d.size;
    if (!d.digest.empty())
        j["blake3"] = d.digest;
    json streams = json::array();
    for (const auto& n : d.streams)
        streams.push_back({{"part", n.part}, {"level", n.level}, {"method", n.method}, {"size", n.size}});
    j["streams"] = std::move(streams);
    j["streams_truncated"] = d.streams_truncated;
    j["transforms"] = d.transforms;
    json blocks = json::array();
    for (const auto& b : d.blocks)
        blocks.push_back({{"block", b.block},
                          {"method", b.method},
                          {"raw_size", b.raw_size},
                          {"stored_size", b.stored_size},
                          {"bytes", b.bytes},
                          {"attributed", b.attributed},
                          {"reads_streams", b.reads}});
    j["blocks"] = std::move(blocks);
    j["chunk_refs"] = d.chunk_refs;
    j["shared_refs"] = d.shared_refs;
    j["shared_bytes"] = d.shared_bytes;
    j["attributed_bytes"] = d.attributed;
    j["same_content"] = d.same_content;
    j["same_content_count"] = d.same_content_count;
    j["shares_chunks_with"] = d.shares_chunks_with;
    j["shares_chunks_count"] = d.shares_chunks_count;
    json meta = json::array();
    for (const auto& [k, v] : d.metadata)
        meta.push_back({{"field", k}, {"value", v}});
    j["metadata"] = std::move(meta);
    return j.dump(2);
}

std::string entry_details_to_text(const EntryDetails& d) {
    std::string s = std::format("entry {}: {} ({}, {} bytes)\n", d.entry, d.path, type_name(d.type), d.size);
    if (!d.digest.empty())
        s += std::format("  content BLAKE3-256: {}\n", d.digest);
    for (const auto& n : d.streams)
        s += std::format("  stream{} {}: {} bytes\n", n.part.empty() ? "" : " part " + n.part, n.method,
                         n.size);
    if (d.streams_truncated)
        s += "  (stream tree truncated)\n";
    if (!d.transforms.empty()) {
        std::string t;
        for (const auto& x : d.transforms)
            t += (t.empty() ? "" : ", ") + x;
        s += "  transforms: " + t + "\n";
    }
    for (const auto& b : d.blocks) {
        s += std::format("  block {} [{}]: {} of {} raw bytes; {} of its {} archive bytes attributed",
                         b.block, b.method, b.bytes, b.raw_size, b.attributed, b.stored_size);
        for (const auto r : b.reads)
            s += std::format("; reads stream {}", r);
        s += "\n";
    }
    s += std::format("  chunk references: {} ({} to shared chunks, {} bytes)\n", d.chunk_refs, d.shared_refs,
                     d.shared_bytes);
    s += std::format("  archive bytes attributed: {}\n", d.attributed);
    if (d.same_content_count) {
        s += std::format("  same content as {} other entr{}:\n", d.same_content_count,
                         d.same_content_count == 1 ? "y" : "ies");
        for (const auto& p : d.same_content)
            s += "    " + p + "\n";
    }
    if (d.shares_chunks_count) {
        s += std::format("  shares chunks with {} other entr{}:\n", d.shares_chunks_count,
                         d.shares_chunks_count == 1 ? "y" : "ies");
        for (const auto& p : d.shares_chunks_with)
            s += "    " + p + "\n";
    }
    for (const auto& [k, v] : d.metadata)
        s += std::format("  {}: {}\n", k, v);
    return s;
}

} // namespace packer::engine
