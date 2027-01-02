#include "engine/selftest.hpp"

#include "archive/pipeline.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/verify.hpp"
#include "filesystem/os.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <lzma.h>
#include <random>

namespace packer::engine {

namespace {

using Clock = std::chrono::steady_clock;
namespace stdfs = std::filesystem;

constexpr KnownAnswer kVectors[] = {
#include "engine/selftest_vectors.inc"
};

constexpr TransformAnswer kTransformVectors[] = {
#include "engine/selftest_transform_vectors.inc"
};

std::uint32_t crc32_ieee(ByteSpan b) {
    std::uint32_t c = 0xFFFFFFFFu;
    for (const std::uint8_t x : b) {
        c ^= x;
        for (int k = 0; k < 8; ++k)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

std::uint32_t lcg(std::uint32_t& s) noexcept {
    s = s * 1664525u + 1013904223u;
    return s;
}

Bytes text_bytes(std::size_t n, std::uint32_t seed) {
    static constexpr std::string_view words[] = {
        "archive",  "block", "codec",  "data",  "entropy", "format", "header", "index",
        "lossless", "model", "packer", "ratio", "stream",  "verify", "window", "the"};
    Bytes b;
    b.reserve(n + 16);
    while (b.size() < n) {
        const std::string_view w = words[(lcg(seed) >> 16) % 16];
        b.insert(b.end(), w.begin(), w.end());
        b.push_back((lcg(seed) >> 16) % 9 == 0 ? '\n' : ' ');
    }
    b.resize(n);
    return b;
}

Bytes random_bytes(std::size_t n, std::uint32_t seed) {
    Bytes b(n);
    for (auto& x : b)
        x = static_cast<std::uint8_t>(lcg(seed) >> 24);
    return b;
}

Result<Bytes> from_hex(std::string_view h) {
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        return -1;
    };
    if (h.size() % 2)
        return make_error(ErrorCode::corrupt, "odd hex length");
    Bytes b(h.size() / 2);
    for (std::size_t i = 0; i < b.size(); ++i) {
        const int hi = nibble(h[2 * i]), lo = nibble(h[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return make_error(ErrorCode::corrupt, "invalid hex digit");
        b[i] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    return b;
}

Status round_trip(ByteSpan input, std::span<const archive::StageSpec> stages, const BlockContext& ctx) {
    PACKER_TRY_ASSIGN(archive::EncodedBlock eb, archive::encode_block(input, stages, ctx));
    archive::BlockDesc d;
    d.raw_size = eb.raw_size;
    d.stages = eb.stages;
    d.decode_memory = eb.decode_memory;
    Bytes out(input.size());
    PACKER_TRY_STATUS(archive::decode_block(eb.payload, d, out, ctx));
    if (!std::equal(out.begin(), out.end(), input.begin(), input.end()))
        return make_error(ErrorCode::verification_failed, "decoded bytes differ from the input");
    return {};
}

class Runner {
public:
    Runner(SelftestReport& rep, Progress& pr, const std::stop_token& stop)
        : rep_(rep), pr_(pr), stop_(stop) {}

    void run(std::string group, std::string name, const std::function<Status(std::string&)>& fn) {
        pr_.pause_point(stop_);
        if (stop_.stop_requested()) {
            rep_.cancelled = true;
            skip(std::move(group), std::move(name), "cancelled");
            return;
        }
        pr_.set_item(name);
        SelftestCheck c{std::move(group), std::move(name)};
        const auto t0 = Clock::now();
        try {
            auto s = fn(c.detail);
            if (!s && s.error().code == ErrorCode::cancelled) {
                rep_.cancelled = true;
                c.skipped = true;
                c.detail = "cancelled";
                c.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
                ++rep_.skipped;
                rep_.checks.push_back(std::move(c));
                return;
            }
            c.passed = s.has_value();
            if (!s)
                c.detail = s.error().message;
        } catch (const std::exception& e) {
            c.detail = std::string("exception: ") + e.what();
        }
        if (stop_.stop_requested())
            rep_.cancelled = true;
        c.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
        (c.passed ? rep_.passed : rep_.failed) += 1;
        ++pr_.done_items;
        rep_.checks.push_back(std::move(c));
    }
    void skip(std::string group, std::string name, std::string why) {
        SelftestCheck c{std::move(group), std::move(name)};
        c.skipped = true;
        c.detail = std::move(why);
        ++rep_.skipped;
        rep_.checks.push_back(std::move(c));
    }

private:
    SelftestReport& rep_;
    Progress& pr_;
    std::stop_token stop_;
};

void hash_checks(Runner& r) {
    r.run("hash", "BLAKE3 known answers", [](std::string&) -> Status {
        if (to_hex(Blake3::hash({})) != "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262" ||
            to_hex(Blake3::hash(as_bytes("abc"))) !=
                "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85")
            return make_error(ErrorCode::verification_failed, "digest differs from the published value");
        // Incremental hashing across the 1 KiB chunk boundary equals one-shot hashing.
        const Bytes b = random_bytes(5000, 7);
        Blake3 h;
        h.update(ByteSpan(b).first(1023));
        h.update(ByteSpan(b).subspan(1023));
        if (h.finalize() != Blake3::hash(b))
            return make_error(ErrorCode::verification_failed, "incremental digest differs");
        return {};
    });
    r.run("hash", "XXH3-64 known answer", [](std::string&) -> Status {
        if (xxh3_64({}) != 0x2D06800538D394C2ull)
            return make_error(ErrorCode::verification_failed, "digest differs from the published value");
        return {};
    });
}

void known_answer_checks(Runner& r, const BlockContext& ctx) {
    const auto& reg = Registry::instance();
    const Bytes plain = selftest_plaintext();
    const MethodInfo& store = reg.find("store")->info;
    for (const auto& e : reg.methods()) {
        if (!e.block || (e.info.kind != MethodKind::codec && e.info.kind != MethodKind::filter) ||
            e.info.key == "store")
            continue;
        const std::string name = std::string(e.info.key) + ": decode the known-answer vector";
        if (e.availability != Availability::available) {
            r.skip("known-answer", name, "not compiled: " + std::string(e.unavailable_reason));
            continue;
        }
        bool found = false;
        for (const KnownAnswer& v : kVectors) {
            if (v.codec != e.info.key)
                continue;
            found = true;
            r.run("known-answer", name, [&](std::string& detail) -> Status {
                if (v.method_id != e.info.id)
                    return make_error(ErrorCode::internal, std::format("vector method id {} differs from {}",
                                                                       v.method_id, e.info.id));
                PACKER_TRY_ASSIGN(Bytes params, from_hex(v.params_hex));
                PACKER_TRY_ASSIGN(Bytes payload, from_hex(v.payload_hex));
                archive::BlockDesc d;
                d.raw_size = plain.size();
                d.stages.push_back(
                    {{static_cast<std::uint16_t>(v.method_id), static_cast<std::uint16_t>(v.method_version)},
                     params,
                     plain.size()});
                if (e.info.kind == MethodKind::filter) // the filter's output is stored
                    d.stages.push_back(
                        {{store.id, store.version}, serialize_params(store, {}), payload.size()});
                PACKER_TRY_ASSIGN(d.decode_memory, archive::block_decode_memory(d));
                Bytes out(plain.size());
                PACKER_TRY_STATUS(archive::decode_block(payload, d, out, ctx));
                if (out != plain)
                    return make_error(ErrorCode::verification_failed,
                                      "decoded bytes differ from the plaintext");
                detail = std::format("{} -> {} bytes (method version {})", payload.size(), plain.size(),
                                     v.method_version);
                return {};
            });
        }
        if (!found)
            r.run("known-answer", name, [](std::string&) -> Status {
                return make_error(ErrorCode::internal, "no known-answer vector for this codec");
            });
    }
}

void round_trip_checks(Runner& r, const BlockContext& ctx) {
    const auto& reg = Registry::instance();
    const BlockMethod* store = reg.block_method(0);
    struct Input {
        std::string_view name;
        Bytes data;
    };
    const std::vector<Input> inputs = {{"empty", {}},
                                       {"1 byte", {0x5a}},
                                       {"text 64 KiB", text_bytes(64u << 10, 3)},
                                       {"random 64 KiB", random_bytes(64u << 10, 4)},
                                       {"zeros 64 KiB", Bytes(64u << 10, 0)},
                                       {"mixed 4 KiB", selftest_plaintext()}};
    const Bytes small = text_bytes(16u << 10, 5);
    for (const auto& e : reg.methods()) {
        if (!e.block)
            continue;
        const std::string key(e.info.key);
        if (e.availability != Availability::available) {
            r.skip("round-trip", key, "not compiled: " + std::string(e.unavailable_reason));
            continue;
        }
        auto stages_for = [&](const ParamValues& p) {
            std::vector<archive::StageSpec> s{{e.block, p}};
            if (e.info.kind == MethodKind::filter)
                s.push_back({store, {}});
            return s;
        };
        r.run("round-trip", key + ": default parameters on 6 inputs", [&](std::string& detail) -> Status {
            const auto st = stages_for(default_params(e.info));
            for (const auto& in : inputs) {
                if (auto s = round_trip(in.data, st, ctx); !s)
                    return make_error(s.error().code, std::string(in.name) + ": " + s.error().message);
            }
            detail = "empty, 1 byte, text, random, zeros, mixed";
            return {};
        });
        if (e.info.params.empty())
            continue;
        const ParamSpec& first = e.info.params[0];
        for (const std::int64_t v : {first.min, first.max}) {
            if (v == default_params(e.info)[0])
                continue;
            ParamValues p = default_params(e.info);
            p[0] = v;
            const std::string name = std::format("{}: {}={} on text 16 KiB", key, first.key, v);
            if (auto c = e.block->check_params(p); !c) {
                r.skip("round-trip", name, "parameter combination not valid: " + c.error().message);
                continue;
            }
            r.run("round-trip", name, [&](std::string&) { return round_trip(small, stages_for(p), ctx); });
        }
    }
}

// Inflated part of the deflate-rebuild vector: both members' contents.
Bytes twice_plaintext() {
    Bytes p = selftest_plaintext();
    const Bytes q = p;
    p.insert(p.end(), q.begin(), q.end());
    return p;
}

// Parts of a transform vector after the stored one (`residual_hex`) that are
// computed instead of stored, to keep the table small.
std::vector<Bytes> computed_parts(std::string_view transform) {
    if (transform == "deflate-rebuild")
        return {twice_plaintext()};
    if (transform == "bzip2-rebuild" || transform == "zstd-rebuild" || transform == "lz4-rebuild" ||
        transform == "xz-rebuild" || transform == "brotli-rebuild" || transform == "snappy-rebuild" ||
        transform == "lzma-rebuild") {
        Bytes p = selftest_plaintext();
        p.insert(p.end(), p.begin(), p.begin() + 1000);
        return {p};
    }
    if (transform == "container-split") {
        const Bytes p = selftest_plaintext();
        return {p, Bytes(p.begin(), p.begin() + 1000)};
    }
    if (transform == "base64-split") {
        const Bytes p = selftest_plaintext();
        return {Bytes(p.begin(), p.begin() + 1600), Bytes(p.begin() + 1600, p.begin() + 3136)};
    }
    if (transform == "webp-rebuild")
        return {webp_rebuild_kat_pixels()};
    if (transform == "jxl-rebuild")
        return {jxl_rebuild_kat_pixels()};
    return {};
}

void transform_known_answer_checks(Runner& r, std::stop_token stop) {
    const auto& reg = Registry::instance();
    for (const auto& e : reg.methods()) {
        if (e.info.kind != MethodKind::transform || e.availability != Availability::available || !e.transform)
            continue;
        std::vector<const TransformAnswer*> vectors;
        for (const auto& k : kTransformVectors)
            if (k.transform == e.info.key)
                vectors.push_back(&k);
        if (vectors.empty()) {
            r.run("known-answer",
                  std::string(e.info.key) + ": decode the known-answer vector and derive it again",
                  [](std::string&) -> Status {
                      return make_error(ErrorCode::internal, "no known-answer vector for this transform");
                  });
            continue;
        }
        // A decoder of version N decodes every version 1..N of its method; only
        // the current version's vector is derived again, since a later encoder
        // may choose differently.
        for (const TransformAnswer* v : vectors) {
            const bool current = v->method_version == e.info.version;
            const std::string name =
                std::string(e.info.key) + ": decode the known-answer vector" +
                (vectors.size() > 1 ? std::format(" of method version {}", v->method_version) : "") +
                (current ? " and derive it again" : "");
            r.run("known-answer", name, [&, v, current](std::string& detail) -> Status {
                if (v->method_id != e.info.id || v->method_version == 0 || v->method_version > e.info.version)
                    return make_error(ErrorCode::internal, "vector method id or version differs");
                PACKER_TRY_ASSIGN(const Bytes params, from_hex(v->params_hex));
                PACKER_TRY_ASSIGN(const Bytes residual, from_hex(v->residual_hex));
                PACKER_TRY_ASSIGN(const Bytes original, from_hex(v->original_hex));
                std::vector<Bytes> stored{residual};
                for (std::size_t i = 0; i < v->more_parts && i < v->more_hex.size(); ++i) {
                    PACKER_TRY_ASSIGN(Bytes more, from_hex(v->more_hex[i]));
                    stored.push_back(std::move(more));
                }
                const std::vector<Bytes> computed = computed_parts(v->transform);
                std::vector<ByteSpan> parts(stored.begin(), stored.end());
                std::uint64_t stored_bytes = 0, computed_bytes = 0;
                for (const auto& s : stored)
                    stored_bytes += s.size();
                for (const auto& c : computed) {
                    parts.emplace_back(c);
                    computed_bytes += c.size();
                }
                PACKER_TRY_ASSIGN(const Bytes hint, from_hex(v->hint_hex));
                TransformContext tc;
                tc.stop = stop;
                tc.method_version = static_cast<std::uint16_t>(v->method_version);
                PACKER_TRY_ASSIGN(const Bytes back, e.transform->inverse(parts, params, original.size(), tc));
                if (back != original)
                    return make_error(ErrorCode::verification_failed,
                                      "inverse differs from the stored original");
                if (current) {
                    tc.hint = hint;
                    PACKER_TRY_ASSIGN(const auto fwd, e.transform->forward(original, tc));
                    bool same = fwd && fwd->params == params && fwd->parts.size() == parts.size();
                    for (std::size_t i = 0; same && i < stored.size(); ++i)
                        same = fwd->parts[i] == stored[i];
                    for (std::size_t i = 0; same && i < computed.size(); ++i)
                        same = fwd->parts[stored.size() + i] == computed[i];
                    if (!same)
                        return make_error(ErrorCode::verification_failed,
                                          "forward no longer derives the stored parameters and parts");
                }
                detail =
                    std::format("{} bytes rebuilt from {} stored + {} computed bytes (method version {})",
                                original.size(), stored_bytes, computed_bytes, v->method_version);
                return {};
            });
        }
    }
}

void transform_checks(Runner& r, std::stop_token stop) {
    const auto& reg = Registry::instance();
    std::vector<Bytes> samples = {selftest_plaintext()};
    if (const MethodEntry* d = reg.find("deflate");
        d && d->block && d->availability == Availability::available) {
        BlockContext ctx;
        if (auto z = d->block->encode(text_bytes(64u << 10, 6), default_params(d->info), ctx))
            samples.push_back(std::move(*z));
    }
    if (const MethodEntry* b = reg.find("bzip2");
        b && b->block && b->availability == Availability::available) {
        BlockContext ctx;
        if (auto z = b->block->encode(text_bytes(64u << 10, 8), default_params(b->info), ctx))
            samples.push_back(std::move(*z));
    }
    if (auto zs = zstd_rebuild_kat_input())
        samples.push_back(std::move(*zs));
    if (auto lz = lz4_rebuild_kat_input())
        samples.push_back(std::move(*lz));
    if (auto xz = xz_rebuild_kat_input())
        samples.push_back(std::move(*xz));
    if (auto br = brotli_rebuild_kat_input())
        samples.push_back(std::move(*br));
    if (auto sn = snappy_rebuild_kat_input())
        samples.push_back(std::move(*sn));
    if (auto lm = lzma_rebuild_kat_input())
        samples.push_back(std::move(*lm));
    if (auto jpg = transform_known_answer_input("jpeg-brunsli"))
        samples.push_back(std::move(*jpg));
    if (auto jj = transform_known_answer_input("jpeg-jxl"))
        samples.push_back(std::move(*jj));
    for (const char* key : {"gif-rebuild", "base64-split", "column-split"})
        if (auto s = transform_known_answer_input(key))
            samples.push_back(std::move(*s));
    if (auto wp = webp_rebuild_kat_input())
        samples.push_back(std::move(*wp));
    if (auto jx = jxl_rebuild_kat_input())
        samples.push_back(std::move(*jx));
    samples.push_back(image_filter_kat_input());
    samples.push_back(image_filter_v2_kat_input());
    samples.push_back(wav_flac_aiff_kat_input());
    for (const auto& e : reg.methods()) {
        if (!e.transform && e.info.kind != MethodKind::transform)
            continue;
        const std::string name = std::string(e.info.key) + ": forward and inverse";
        if (e.availability != Availability::available || !e.transform) {
            r.skip("transform", name, "not compiled: " + std::string(e.unavailable_reason));
            continue;
        }
        bool applied = false;
        r.run("transform", name, [&](std::string& detail) -> Status {
            TransformContext tc;
            tc.stop = stop;
            for (const auto& s : samples) {
                PACKER_TRY_ASSIGN(auto out, e.transform->forward(s, tc));
                if (!out)
                    continue;
                applied = true;
                std::vector<ByteSpan> parts(out->parts.begin(), out->parts.end());
                PACKER_TRY_ASSIGN(Bytes back, e.transform->inverse(parts, out->params, s.size(), tc));
                if (back != s)
                    return make_error(ErrorCode::verification_failed, "inverse differs from the input");
            }
            detail = applied ? "applied and reversed" : "did not apply to the built-in samples";
            return {};
        });
    }
}

void write_file(const stdfs::path& p, const Bytes& b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Result<Bytes> read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f)
        return make_error(ErrorCode::not_found, "missing after extraction: " + p.filename().string());
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

void archive_check(Runner& r, std::stop_token stop) {
    r.run("archive", "create, verify, and extract a small tree", [&](std::string& detail) -> Status {
        std::random_device rd;
        const stdfs::path root =
            stdfs::temp_directory_path() / std::format("packer-selftest-{:08x}{:08x}", rd(), rd());
        PACKER_TRY_STATUS(fs::os::create_private_directory(root));
        struct Cleanup {
            stdfs::path p;
            // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
            ~Cleanup() {
                std::error_code ec;
                stdfs::remove_all(p, ec);
            }
        } cleanup{root};
        const std::vector<std::pair<std::string, Bytes>> files = {{"in/text.txt", text_bytes(200000, 8)},
                                                                  {"in/random.bin", random_bytes(70000, 9)},
                                                                  {"in/empty", {}},
                                                                  {"in/sub/mixed.dat", selftest_plaintext()}};
        for (const auto& [name, data] : files)
            write_file(root / name, data);
        auto profile = config::find_builtin("Balanced");
        if (!profile)
            return make_error(ErrorCode::internal, "built-in profile Balanced is missing");
        CreateOptions co;
        co.inputs = {root / "in"};
        co.output = root / "t.pkra";
        co.profile = *profile;
        Progress p1;
        PACKER_TRY_ASSIGN(const CreateReport cr, create_archive(co, p1, stop));
        Progress p2;
        PACKER_TRY_ASSIGN(const VerifyReport vr, verify_archive(co.output, {}, p2, stop));
        if (!vr.ok())
            return make_error(ErrorCode::verification_failed, "the archive failed verification");
        ExtractOptions eo;
        eo.archive = co.output;
        eo.destination = root / "out";
        Progress p3;
        PACKER_TRY_ASSIGN(const ExtractReport er, extract_archive(eo, p3, stop));
        for (const auto& [name, data] : files) {
            PACKER_TRY_ASSIGN(const Bytes back, read_file(root / "out" / name));
            if (Blake3::hash(back) != Blake3::hash(data))
                return make_error(ErrorCode::verification_failed, name + " differs after extraction");
        }
        detail = std::format("{} files, {} -> {} bytes in {} blocks", cr.files, cr.input_bytes,
                             cr.archive_bytes, cr.blocks);
        return {};
    });
}

} // namespace

Bytes selftest_plaintext() {
    Bytes b = text_bytes(2048, 1);
    for (std::uint32_t i = 0; i < 256; ++i) // structured binary: little-endian counters
        for (int k = 0; k < 4; ++k)
            b.push_back(static_cast<std::uint8_t>((i * 2654435761u) >> (8 * k)));
    const Bytes r = random_bytes(1024, 2);
    b.insert(b.end(), r.begin(), r.end());
    return b;
}

SelftestReport run_selftest(Progress& progress, const std::stop_token& stop) {
    const auto t0 = Clock::now();
    progress.reset(JobPhase::verifying);
    SelftestReport rep;
    Runner r(rep, progress, stop);
    BlockContext ctx;
    ctx.stop = stop;
    hash_checks(r);
    known_answer_checks(r, ctx);
    round_trip_checks(r, ctx);
    transform_known_answer_checks(r, stop);
    transform_checks(r, stop);
    archive_check(r, stop);
    rep.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
    if (stop.stop_requested())
        rep.cancelled = true;
    progress.phase = rep.cancelled ? JobPhase::cancelled : JobPhase::finished;
    return rep;
}

Result<Bytes> deflate_rebuild_kat_input() {
    const Bytes plain = selftest_plaintext();
    Bytes out;
    for (const int level : {9, 1}) {
        const Bytes head{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, static_cast<std::uint8_t>(level == 9 ? 2 : 4), 255};
        out.insert(out.end(), head.begin(), head.end());
        PACKER_TRY_ASSIGN(const Bytes body, transforms::pinned_deflate(plain, level, 8, 15, 0));
        out.insert(out.end(), body.begin(), body.end());
        for (const std::uint32_t v : {crc32_ieee(plain), static_cast<std::uint32_t>(plain.size())})
            for (int i = 0; i < 4; ++i)
                out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    return out;
}

Bytes container_split_kat_input() {
    const Bytes plain = selftest_plaintext();
    Bytes out;
    auto member = [&](std::string_view name, ByteSpan data) {
        std::array<std::uint8_t, 512> h{};
        auto put = [&](std::size_t at, std::string_view s) {
            std::memcpy(h.data() + at, s.data(), s.size());
        };
        put(0, name);
        put(100, "0000644");
        put(108, "0000000");
        put(116, "0000000");
        put(124, std::format("{:011o}", data.size()));
        put(136, "00000000000");
        put(148, "        ");
        h[156] = '0';
        put(257, "ustar");
        put(263, "00");
        unsigned sum = 0;
        for (const auto c : h)
            sum += c;
        put(148, std::format("{:06o}", sum));
        h[154] = 0;
        out.insert(out.end(), h.begin(), h.end());
        out.insert(out.end(), data.begin(), data.end());
        out.resize((out.size() + 511) / 512 * 512, 0);
    };
    member("plaintext.bin", plain);
    member("prefix.bin", ByteSpan(plain).first(1000));
    out.resize(out.size() + 1024, 0); // end of archive
    return out;
}

Bytes column_split_kat_table() {
    std::string s = "id,name,note\r\n";
    for (int i = 1; i <= 24; ++i) {
        if (i == 12)
            s += "# half of them\r\n";
        s += std::format("{},item {},", i, i * 7 % 24);
        s += i % 5 == 0 ? "\"two\r\nlines, \"\"quoted\"\"\"" : i % 3 == 0 ? "" : "plain";
        if (i < 24)
            s += "\r\n";
    }
    return {s.begin(), s.end()};
}

Bytes column_split_kat_json() {
    std::string s;
    for (int i = 1; i <= 24; ++i) {
        s += std::format("{{\"id\": {}, \"user\": {{\"name\": \"user \\\"{}\\\"\"}}", i, i * 7 % 24);
        s += i % 4 == 0 ? std::format(", \"tags\": [\"a\", \"b{}\"]}}\n", i)
                        : std::string(", \"ok\": true}\n");
        if (i == 12)
            s += "{\"id\": \"broken\n";
    }
    return {s.begin(), s.end()};
}

Bytes bcj2_kat_input() {
    const Bytes plain = selftest_plaintext();
    Bytes out(plain.begin(), plain.begin() + 1024);
    for (std::size_t at = 0; at + 6 <= out.size(); at += 16) {
        const std::size_t k = at / 16;
        std::size_t len = 5;
        if (k % 3 == 0) {
            out[at] = 0xE8;
        } else if (k % 3 == 1) {
            out[at] = 0xE9;
        } else {
            out[at] = 0x0F;
            out[at + 1] = 0x84;
            len = 6;
        }
        // Every seventh target lies outside the buffer and stays relative.
        const std::size_t target = k % 7 == 6 ? out.size() + 4096 : k * 389 % out.size();
        const auto rel = static_cast<std::uint32_t>(static_cast<std::int64_t>(target) -
                                                    static_cast<std::int64_t>(at + len));
        for (std::size_t i = 0; i < 4; ++i)
            out[at + len - 4 + i] = static_cast<std::uint8_t>(rel >> (8 * i));
    }
    return out;
}

Bytes png_unfilter_kat_header() {
    // Width 32, height 16, 8-bit RGB, deflate, adaptive filtering, no interlace.
    return {0, 0, 0, 32, 0, 0, 0, 16, 8, 2, 0, 0, 0};
}

Bytes png_unfilter_median_header() {
    // Width 32, height 24, 8-bit RGB, deflate, adaptive filtering, no interlace.
    return {0, 0, 0, 32, 0, 0, 0, 24, 8, 2, 0, 0, 0};
}

Bytes png_unfilter_median_input() {
    const Bytes noise = random_bytes(std::size_t{32} * 24 * 3, 10);
    constexpr std::size_t rb = std::size_t{32} * 3;
    Bytes out, prev(rb, 0), cur(rb);
    for (std::size_t y = 0; y < 24; ++y) {
        for (std::size_t x = 0; x < rb; ++x) {
            // Rings around (20, 14): a triangle wave of the squared distance,
            // shifted per channel; integers only, so the vector is the same
            // everywhere.
            const int dx = int(x / 3) - 20, dy = int(y) - 14, c = int(x % 3);
            const int t = (dx * dx + dy * dy) / 3 + 12 * c;
            const int v = 50 + 3 * std::abs(t % 52 - 26) + int(noise[y * rb + x] % 3) - 1;
            cur[x] = static_cast<std::uint8_t>(v);
        }
        const int t = static_cast<int>(y % 5);
        out.push_back(static_cast<std::uint8_t>(t));
        for (std::size_t x = 0; x < rb; ++x) {
            const int a = x >= 3 ? cur[x - 3] : 0, b = prev[x], c = x >= 3 ? prev[x - 3] : 0;
            const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
            const int paeth = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
            const int pred = t == 1 ? a : t == 2 ? b : t == 3 ? (a + b) / 2 : t == 4 ? paeth : 0;
            out.push_back(static_cast<std::uint8_t>(cur[x] - pred));
        }
        prev = cur;
    }
    return out;
}

Bytes png_unfilter_kat_input() {
    const Bytes noise = random_bytes(std::size_t{32} * 16 * 3, 9);
    constexpr std::size_t rb = std::size_t{32} * 3;
    Bytes out, prev(rb, 0), cur(rb);
    for (std::size_t y = 0; y < 16; ++y) {
        for (std::size_t x = 0; x < rb; ++x)
            cur[x] = static_cast<std::uint8_t>(40 * (x % 3) + 5 * (x / 3) + 3 * y + (noise[y * rb + x] & 3));
        const int t = static_cast<int>(y % 5);
        out.push_back(static_cast<std::uint8_t>(t));
        for (std::size_t x = 0; x < rb; ++x) {
            const int a = x >= 3 ? cur[x - 3] : 0, b = prev[x], c = x >= 3 ? prev[x - 3] : 0;
            const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
            const int paeth = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
            const int pred = t == 1 ? a : t == 2 ? b : t == 3 ? (a + b) / 2 : t == 4 ? paeth : 0;
            out.push_back(static_cast<std::uint8_t>(cur[x] - pred));
        }
        prev = cur;
    }
    return out;
}

Bytes wav_flac_kat_input() {
    constexpr std::uint32_t frames = 2560;
    const Bytes noise = random_bytes(frames, 11);
    Bytes out;
    auto le = [&](std::uint32_t v, int n) {
        for (int i = 0; i < n; ++i)
            out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    out.insert(out.end(), {'R', 'I', 'F', 'F'});
    le(36 + frames * 2, 4);
    out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    le(16, 4);
    le(1, 2);     // PCM
    le(1, 2);     // mono
    le(8000, 4);  // sample rate
    le(16000, 4); // bytes per second
    le(2, 2);     // block align
    le(16, 2);    // bits per sample
    out.insert(out.end(), {'d', 'a', 't', 'a'});
    le(frames * 2, 4);
    for (std::uint32_t i = 0; i < frames; ++i) {
        const int v = static_cast<int>(i % 40) * 600 - 12000 + static_cast<int>(i % 23) * 300 - 3300 +
                      (noise[i] & 15) - 8;
        le(static_cast<std::uint16_t>(v), 2);
    }
    return out;
}

Result<Bytes> bzip2_rebuild_kat_input() {
    const MethodEntry* e = Registry::instance().find("bzip2");
    if (!e || !e->block || e->availability != Availability::available)
        return make_error(ErrorCode::not_found, "bzip2 is not compiled");
    const Bytes plain = selftest_plaintext();
    const std::string_view head = "bzip2-rebuild\n";
    Bytes out(head.begin(), head.end());
    for (const auto& [data, level] :
         {std::pair{ByteSpan(plain), 9}, std::pair{ByteSpan(plain).first(1000), 1}}) {
        ParamValues p = default_params(e->info);
        p[0] = level;
        PACKER_TRY_ASSIGN(const Bytes z, e->block->encode(data, p, {}));
        out.insert(out.end(), z.begin(), z.end());
    }
    out.push_back('\n');
    return out;
}

Result<Bytes> zstd_rebuild_kat_input() {
    const Bytes plain = selftest_plaintext();
    const std::string_view head = "zstd-rebuild\n";
    Bytes out(head.begin(), head.end());
    PACKER_TRY_ASSIGN(const Bytes f1, transforms::pinned_zstd_frame(plain, 9, true, true, true));
    PACKER_TRY_ASSIGN(const Bytes f2,
                      transforms::pinned_zstd_frame(ByteSpan(plain).first(1000), 1, false, false, false));
    out.insert(out.end(), f1.begin(), f1.end());
    out.insert(out.end(), f2.begin(), f2.end());
    out.push_back('\n');
    return out;
}

Result<Bytes> lz4_rebuild_kat_input() {
    const Bytes plain = selftest_plaintext();
    const std::string_view head = "lz4-rebuild\n";
    Bytes out(head.begin(), head.end());
    PACKER_TRY_ASSIGN(const Bytes f1, transforms::pinned_lz4_frame(plain, 9, 0x40, true, false, true, true));
    PACKER_TRY_ASSIGN(const Bytes f2, transforms::pinned_lz4_frame(ByteSpan(plain).first(1000), 0, 0x70,
                                                                   false, true, false, false));
    out.insert(out.end(), f1.begin(), f1.end());
    out.insert(out.end(), f2.begin(), f2.end());
    out.push_back('\n');
    return out;
}

Result<Bytes> xz_rebuild_kat_input() {
    const Bytes plain = selftest_plaintext();
    const std::string_view head = "xz-rebuild\n";
    Bytes out(head.begin(), head.end());
    PACKER_TRY_ASSIGN(const Bytes s1, transforms::pinned_xz_stream(plain, 6, false, 4));
    PACKER_TRY_ASSIGN(const Bytes s2, transforms::pinned_xz_stream(ByteSpan(plain).first(1000), 1, true, 1));
    out.insert(out.end(), s1.begin(), s1.end());
    out.insert(out.end(), s2.begin(), s2.end());
    out.push_back('\n');
    return out;
}

Result<Bytes> deflate_rebuild_v2_kat_input() {
    const auto& reg = Registry::instance();
    const MethodEntry* def = reg.find("deflate");
    const MethodEntry* zop = reg.find("zopfli");
    if (!def || !def->block || !zop || !zop->block)
        return make_error(ErrorCode::not_found, "deflate or zopfli is not compiled");
    const Bytes plain = selftest_plaintext();
    PACKER_TRY_ASSIGN(const Bytes b1, def->block->encode(plain, {6}, {}));
    PACKER_TRY_ASSIGN(const Bytes b2, zop->block->encode(plain, {5}, {}));
    Bytes out;
    for (const ByteSpan body : {ByteSpan(b1), ByteSpan(b2)}) {
        const Bytes head{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 2, 255};
        out.insert(out.end(), head.begin(), head.end());
        out.insert(out.end(), body.begin(), body.end());
        for (const std::uint32_t v : {crc32_ieee(plain), static_cast<std::uint32_t>(plain.size())})
            for (int i = 0; i < 4; ++i)
                out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    return out;
}

Result<Bytes> zstd_rebuild_v2_kat_input() {
    const MethodEntry* zs = Registry::instance().find("zstd");
    if (!zs || !zs->block)
        return make_error(ErrorCode::not_found, "zstd is not compiled");
    const Bytes plain = selftest_plaintext();
    const std::string_view head = "zstd-rebuild\n";
    Bytes out(head.begin(), head.end());
    PACKER_TRY_ASSIGN(const Bytes f1, zs->block->encode(plain, {6, 12, 0}, {}));
    PACKER_TRY_ASSIGN(const Bytes f2, zs->block->encode(ByteSpan(plain).first(1000), {3, 15, 1}, {}));
    out.insert(out.end(), f1.begin(), f1.end());
    out.insert(out.end(), f2.begin(), f2.end());
    out.push_back('\n');
    return out;
}

Result<Bytes> xz_rebuild_v2_kat_input() {
    const Bytes plain = selftest_plaintext();
    const std::string_view head = "xz-rebuild\n";
    Bytes out(head.begin(), head.end());
    lzma_options_lzma lo1;
    std::memset(&lo1, 0, sizeof(lo1));
    if (lzma_lzma_preset(&lo1, 6))
        return make_error(ErrorCode::internal, "lzma_lzma_preset failed");
    lo1.dict_size = 65536;
    lzma_filter chain1[] = {
        {LZMA_FILTER_X86, nullptr}, {LZMA_FILTER_LZMA2, &lo1}, {LZMA_VLI_UNKNOWN, nullptr}};
    Bytes s1(plain.size() + 1024);
    std::size_t pos1 = 0;
    if (lzma_stream_buffer_encode(chain1, LZMA_CHECK_CRC64, nullptr, plain.data(), plain.size(), s1.data(),
                                  &pos1, s1.size()) != LZMA_OK)
        return make_error(ErrorCode::internal, "lzma_stream_buffer_encode failed");
    s1.resize(pos1);

    lzma_options_lzma lo2;
    std::memset(&lo2, 0, sizeof(lo2));
    if (lzma_lzma_preset(&lo2, 1))
        return make_error(ErrorCode::internal, "lzma_lzma_preset failed");
    lzma_options_delta dop{};
    dop.type = LZMA_DELTA_TYPE_BYTE;
    dop.dist = 4;
    lzma_filter chain2[] = {
        {LZMA_FILTER_DELTA, &dop}, {LZMA_FILTER_LZMA2, &lo2}, {LZMA_VLI_UNKNOWN, nullptr}};
    lzma_stream strm = LZMA_STREAM_INIT;
    if (lzma_stream_encoder(&strm, chain2, LZMA_CHECK_CRC32) != LZMA_OK)
        return make_error(ErrorCode::internal, "lzma_stream_encoder failed");
    Bytes s2(2048);
    strm.next_in = plain.data();
    strm.avail_in = 1000;
    strm.next_out = s2.data();
    strm.avail_out = s2.size();
    const lzma_ret rc = lzma_code(&strm, LZMA_FINISH);
    s2.resize(s2.size() - strm.avail_out);
    lzma_end(&strm);
    if (rc != LZMA_STREAM_END)
        return make_error(ErrorCode::internal, "lzma_code failed");

    out.insert(out.end(), s1.begin(), s1.end());
    out.insert(out.end(), s2.begin(), s2.end());
    out.push_back('\n');
    return out;
}

Result<Bytes> brotli_rebuild_kat_input() {
    const Bytes plain = selftest_plaintext();
    Bytes out;
    PACKER_TRY_ASSIGN(const Bytes s1, transforms::pinned_brotli_stream(plain, 6, 20, 0, false, false));
    PACKER_TRY_ASSIGN(const Bytes s2,
                      transforms::pinned_brotli_stream(ByteSpan(plain).first(1000), 9, 18, 1, false, false));
    out.insert(out.end(), s1.begin(), s1.end());
    out.insert(out.end(), s2.begin(), s2.end());
    out.push_back('\n');
    return out;
}

Result<Bytes> snappy_rebuild_kat_input() {
    const Bytes plain = selftest_plaintext();
    const std::string_view head = "snappy-rebuild\n";
    Bytes out(head.begin(), head.end());
    PACKER_TRY_ASSIGN(const Bytes s1, transforms::pinned_snappy_framed(plain, 1, false));
    PACKER_TRY_ASSIGN(const Bytes s2, transforms::pinned_snappy_framed(ByteSpan(plain).first(1000), 2, true));
    out.insert(out.end(), s1.begin(), s1.end());
    out.insert(out.end(), s2.begin(), s2.end());
    out.push_back('\n');
    return out;
}

Result<Bytes> lzma_rebuild_kat_input() {
    const Bytes plain = selftest_plaintext();
    const std::string_view head = "lzma-rebuild\n";
    Bytes out(head.begin(), head.end());
    PACKER_TRY_ASSIGN(const Bytes s1, transforms::pinned_lzip_member(plain, 6, false));
    PACKER_TRY_ASSIGN(const Bytes s2, transforms::pinned_lzip_member(ByteSpan(plain).first(1000), 1, true));
    out.insert(out.end(), s1.begin(), s1.end());
    out.insert(out.end(), s2.begin(), s2.end());
    out.push_back('\n');
    return out;
}

Bytes image_filter_kat_input() {
    constexpr std::uint32_t w = 25, h = 16;
    constexpr std::uint32_t rb = w * 3, stride = (rb + 3) & ~3u; // 75 + 1 pad byte = 76
    const Bytes noise = random_bytes(std::size_t{w} * h * 3, 12);
    Bytes out;
    auto le = [&](std::uint32_t v, int n) {
        for (int i = 0; i < n; ++i)
            out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    out.insert(out.end(), {'B', 'M'});
    le(54 + stride * h, 4);
    le(0, 4);
    le(54, 4);
    le(40, 4);
    le(w, 4);
    le(h, 4);
    le(1, 2);
    le(24, 2);
    le(0, 4);
    le(stride * h, 4);
    le(2835, 4);
    le(2835, 4);
    le(0, 4);
    le(0, 4);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            for (std::uint32_t c = 0; c < 3; ++c) {
                const std::uint32_t idx = (y * w + x) * 3 + c;
                out.push_back(static_cast<std::uint8_t>(30 * c + 5 * x + 4 * y + (noise[idx] & 3)));
            }
        }
        out.push_back(
            static_cast<std::uint8_t>(0xA0u + y)); // non-zero row alignment padding preserved in skeleton
    }
    return out;
}

Bytes wav_flac_aiff_kat_input() {
    constexpr std::uint32_t frames = 2560;
    const Bytes noise = random_bytes(frames, 13);
    Bytes out;
    auto be = [&](std::uint32_t v, int n) {
        for (int i = n - 1; i >= 0; --i)
            out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    const std::uint32_t ssnd_size = 8 + frames * 2;
    out.insert(out.end(), {'F', 'O', 'R', 'M'});
    be(4 + (8 + 18) + (8 + ssnd_size), 4);
    out.insert(out.end(), {'A', 'I', 'F', 'F', 'C', 'O', 'M', 'M'});
    be(18, 4);
    be(1, 2);      // mono
    be(frames, 4); // sample frames
    be(16, 2);     // 16-bit signed big-endian PCM
    // IEEE 754 80-bit extended precision 8000.0 Hz: exp = 16383 + 12 = 0x400B, mant = 0xFA000000_00000000
    be(0x400B, 2);
    be(0xFA000000u, 4);
    be(0, 4);
    out.insert(out.end(), {'S', 'S', 'N', 'D'});
    be(ssnd_size, 4);
    be(0, 4); // offset
    be(0, 4); // blockSize
    for (std::uint32_t i = 0; i < frames; ++i) {
        const int v = static_cast<int>(i % 40) * 600 - 12000 + static_cast<int>(i % 23) * 300 - 3300 +
                      (noise[i] & 15) - 8;
        be(static_cast<std::uint16_t>(v), 2);
    }
    return out;
}

Bytes image_filter_v2_kat_input() {
    constexpr std::uint32_t w = 24, h = 16;
    const Bytes noise = random_bytes(std::size_t{w} * h * 4, 16);
    Bytes out(18, 0);
    out[2] = 2; // uncompressed true-color TGA
    out[12] = static_cast<std::uint8_t>(w);
    out[14] = static_cast<std::uint8_t>(h);
    out[16] = 32;   // 32-bit BGRA
    out[17] = 0x28; // top-down, 8-bit alpha
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t idx = (y * w + x) * 4;
            const auto b = static_cast<std::uint8_t>(20 + 5 * x + 4 * y + (noise[idx] & 7));
            const auto g = static_cast<std::uint8_t>(50 + 5 * x + 4 * y + (noise[idx + 1] & 7));
            const auto r = static_cast<std::uint8_t>(80 + 5 * x + 4 * y + (noise[idx + 2] & 7));
            const auto a = static_cast<std::uint8_t>(220 + (x & 7) * 3 + (noise[idx + 3] & 3));
            out.insert(out.end(), {b, g, r, a});
        }
    }
    return out;
}

Bytes webp_rebuild_kat_pixels() {
    constexpr std::uint32_t w = 24, h = 16;
    const Bytes noise = random_bytes(std::size_t{w} * h, 14);
    Bytes rgba;
    rgba.reserve(std::size_t{w} * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint8_t n = noise[y * w + x] & 3;
            if (x < 4 && y < 4) {
                rgba.insert(rgba.end(), {0x12, 0x34, 0x56, 0x00}); // non-zero RGB under zero alpha (exact=1)
            } else {
                rgba.push_back(static_cast<std::uint8_t>(20 + x * 7 + n));
                rgba.push_back(static_cast<std::uint8_t>(40 + y * 9 + n));
                rgba.push_back(static_cast<std::uint8_t>(80 + (x ^ y) * 5));
                rgba.push_back(0xFF);
            }
        }
    }
    return rgba;
}

Result<Bytes> webp_rebuild_kat_input() {
    const Bytes rgba = webp_rebuild_kat_pixels();
    PACKER_TRY_ASSIGN(const Bytes simple, transforms::pinned_webp_lossless(rgba, 24, 16, 4, 4, true));
    if (simple.size() < 20)
        return make_error(ErrorCode::internal, "short WebP output");
    const std::uint32_t vp8l_len = std::uint32_t{simple[16]} | (std::uint32_t{simple[17]} << 8) |
                                   (std::uint32_t{simple[18]} << 16) | (std::uint32_t{simple[19]} << 24);
    if (vp8l_len > simple.size() - 20)
        return make_error(ErrorCode::internal, "bad VP8L length");
    const ByteSpan vp8l(simple.data() + 20, vp8l_len);

    Bytes out{'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'};
    auto chunk = [&](const char* tag, ByteSpan payload) {
        out.insert(out.end(), tag, tag + 4);
        const auto sz = static_cast<std::uint32_t>(payload.size());
        for (int i = 0; i < 4; ++i)
            out.push_back(static_cast<std::uint8_t>(sz >> (8 * i)));
        out.insert(out.end(), payload.begin(), payload.end());
        if ((payload.size() & 1u) != 0)
            out.push_back(0);
    };
    const std::array<std::uint8_t, 10> vp8x{0x18, 0, 0, 0, 23, 0, 0, 15, 0, 0}; // alpha + Exif, 24x16
    const std::array<std::uint8_t, 14> exif{'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 42, 0, 8, 0, 0, 0};
    chunk("VP8X", vp8x);
    chunk("EXIF", exif);
    chunk("VP8L", vp8l);
    const auto riff_sz = static_cast<std::uint32_t>(out.size() - 8);
    for (int i = 0; i < 4; ++i)
        out[4 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(riff_sz >> (8 * i));
    return out;
}

Bytes jxl_rebuild_kat_pixels() {
    constexpr std::uint32_t w = 24, h = 16;
    const Bytes noise = random_bytes(std::size_t{w} * h, 15);
    Bytes rgb;
    rgb.reserve(std::size_t{w} * h * 3);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint8_t n = noise[y * w + x] & 3;
            rgb.push_back(static_cast<std::uint8_t>(30 + x * 6 + n));
            rgb.push_back(static_cast<std::uint8_t>(50 + y * 8 + n));
            rgb.push_back(static_cast<std::uint8_t>(90 + ((x + y) & 15) * 6));
        }
    }
    return rgb;
}

Result<Bytes> jxl_rebuild_kat_input() {
    const Bytes rgb = jxl_rebuild_kat_pixels();
    PACKER_TRY_ASSIGN(const Bytes cs, transforms::pinned_jxl_lossless(rgb, 24, 16, 3, 8, 3));
    Bytes out;
    auto box = [&](const char* btype, ByteSpan payload) {
        const auto sz = static_cast<std::uint32_t>(8 + payload.size());
        for (int s = 24; s >= 0; s -= 8)
            out.push_back(static_cast<std::uint8_t>(sz >> s));
        out.insert(out.end(), btype, btype + 4);
        out.insert(out.end(), payload.begin(), payload.end());
    };
    const std::array<std::uint8_t, 4> sig{0x0D, 0x0A, 0x87, 0x0A};
    const std::array<std::uint8_t, 12> ftyp{'j', 'x', 'l', ' ', 0, 0, 0, 0, 'j', 'x', 'l', ' '};
    const std::string_view xmp = "<x:xmpmeta/>";
    box("JXL ", sig);
    box("ftyp", ftyp);
    box("xml ", ByteSpan(reinterpret_cast<const std::uint8_t*>(xmp.data()), xmp.size()));
    box("jxlc", cs);
    return out;
}

Result<Bytes> transform_known_answer_input(std::string_view transform) {
    for (const auto& k : kTransformVectors)
        if (k.transform == transform)
            return from_hex(k.original_hex);
    return make_error(ErrorCode::not_found, "no known-answer vector for " + std::string(transform));
}

Result<std::string> generate_transform_known_answers(ByteSpan jpeg) {
    const auto& reg = Registry::instance();
    std::string s =
        "// Known-answer vectors of stream transforms for `packer selftest` (pinned encoders):\n"
        "// the original was produced once by the pinned encoder. Generated by\n"
        "// `packer_testtool kat-transforms <file> <jpeg>`; never regenerate an existing entry.\n";
    auto hex_lines = [&](const Bytes& b) {
        const std::string hex = to_hex(b);
        std::string t;
        for (std::size_t i = 0; i < hex.size(); i += 120)
            t += " \"" + hex.substr(i, 120) + "\"\n";
        if (hex.empty())
            t += " \"\"\n";
        return t;
    };
    PACKER_TRY_ASSIGN(const Bytes gz, deflate_rebuild_v2_kat_input());
    PACKER_TRY_ASSIGN(const Bytes bz, bzip2_rebuild_kat_input());
    PACKER_TRY_ASSIGN(const Bytes zs, zstd_rebuild_v2_kat_input());
    PACKER_TRY_ASSIGN(const Bytes lz, lz4_rebuild_kat_input());
    PACKER_TRY_ASSIGN(const Bytes xz, xz_rebuild_v2_kat_input());
    PACKER_TRY_ASSIGN(const Bytes br, brotli_rebuild_kat_input());
    PACKER_TRY_ASSIGN(const Bytes sn, snappy_rebuild_kat_input());
    PACKER_TRY_ASSIGN(const Bytes lm, lzma_rebuild_kat_input());
    PACKER_TRY_ASSIGN(const Bytes wp, webp_rebuild_kat_input());
    PACKER_TRY_ASSIGN(const Bytes jx, jxl_rebuild_kat_input());
    // Written once by the encoders of the unit tests, which are not Packer's.
    PACKER_TRY_ASSIGN(const Bytes gif, transform_known_answer_input("gif-rebuild"));
    PACKER_TRY_ASSIGN(const Bytes b64, transform_known_answer_input("base64-split"));
    struct Input {
        std::string_view key;
        Bytes original, hint;
    };
    const Input inputs[] = {{"deflate-rebuild", gz, {}},
                            {"jpeg-brunsli", Bytes(jpeg.begin(), jpeg.end()), {}},
                            {"jpeg-jxl", Bytes(jpeg.begin(), jpeg.end()), {}},
                            {"container-split", container_split_kat_input(), {}},
                            {"bcj2-x86", bcj2_kat_input(), {}},
                            {"png-unfilter", png_unfilter_kat_input(), png_unfilter_kat_header()},
                            {"bzip2-rebuild", bz, {}},
                            {"wav-flac", wav_flac_aiff_kat_input(), {}},
                            {"zstd-rebuild", zs, {}},
                            {"lz4-rebuild", lz, {}},
                            {"xz-rebuild", xz, {}},
                            {"brotli-rebuild", br, {}},
                            {"snappy-rebuild", sn, {}},
                            {"lzma-rebuild", lm, {}},
                            {"image-filter", image_filter_v2_kat_input(), {}},
                            {"webp-rebuild", wp, {}},
                            {"jxl-rebuild", jx, {}},
                            {"wav-takx", wav_flac_aiff_kat_input(), {}},
                            {"gif-rebuild", gif, {}},
                            {"base64-split", b64, {}},
                            {"column-split", column_split_kat_table(), {}},
                            {"column-split", column_split_kat_json(), {}}};
    for (const auto& [key, original, hint] : inputs) {
        const MethodEntry* e = reg.find(key);
        if (!e || !e->transform)
            return make_error(ErrorCode::internal, std::string(key) + " is not compiled");
        TransformContext tc;
        tc.hint = hint;
        PACKER_TRY_ASSIGN(const auto fwd, e->transform->forward(original, tc));
        if (!fwd)
            return make_error(ErrorCode::internal,
                              std::string(key) + " did not apply to its known-answer input");
        const std::vector<Bytes> computed = computed_parts(key);
        bool ok = fwd->parts.size() > computed.size() && fwd->parts.size() - computed.size() <= 4;
        const std::size_t stored = ok ? fwd->parts.size() - computed.size() : 0;
        for (std::size_t i = 0; ok && i < computed.size(); ++i)
            ok = fwd->parts[stored + i] == computed[i];
        if (!ok)
            return make_error(ErrorCode::internal,
                              std::string(key) + " did not apply to its known-answer input");
        s += std::format("{{\"{}\", {}, {},\n", e->info.key, e->info.id, e->info.version);
        s += hex_lines(fwd->params) + ",\n" + hex_lines(fwd->parts[0]) + ",\n" + hex_lines(original);
        if (stored > 1 || !hint.empty()) {
            s += std::format(",\n{},\n{{\n", stored - 1);
            for (std::size_t i = 1; i < stored; ++i)
                s += hex_lines(fwd->parts[i]) + (i + 1 < stored ? ",\n" : "");
            s += "}";
        }
        if (!hint.empty())
            s += ",\n" + hex_lines(hint);
        s += "},\n";
    }
    return s;
}

Result<std::string> generate_known_answers() {
    const auto& reg = Registry::instance();
    const Bytes plain = selftest_plaintext();
    BlockContext ctx;
    std::string s = "// Known-answer vectors for `packer selftest`: block payloads of selftest_plaintext()\n"
                    "// produced once by each codec, and each block filter followed by store, at\n"
                    "// default parameters. Generated by `packer_testtool kat <file>`; never\n"
                    "// regenerate an existing entry, since later builds must keep decoding it\n"
                    "// (docs/format/compatibility.md). Add entries for new methods.\n";
    for (const auto& e : reg.methods()) {
        if (!e.block || (e.info.kind != MethodKind::codec && e.info.kind != MethodKind::filter) ||
            e.info.key == "store" || e.availability != Availability::available)
            continue;
        // One for each version, with the last value of what it brought.
        for (std::uint16_t version = 1; version <= e.info.version; ++version) {
            ParamValues params = default_params(e.info);
            for (std::size_t i = 0; i < params.size(); ++i)
                if (version > 1 && e.info.params[i].since == version)
                    params[i] = e.info.params[i].max;
            std::vector<archive::StageSpec> specs{{e.block, params}};
            if (e.info.kind == MethodKind::filter)
                specs.push_back({reg.block_method(0), {}});
            PACKER_TRY_ASSIGN(const archive::EncodedBlock eb, archive::encode_block(plain, specs, ctx));
            if (eb.stages.size() != specs.size())
                return make_error(ErrorCode::internal, "unexpected stage count");
            if (eb.stages[0].method.version != version)
                continue;
            s += std::format("{{\"{}\", {}, {}, \"{}\",
                             ", e.info.key, eb.stages[0].method.id,
                             eb.stages[0]
                                 .method.version,
                             to_hex(eb.stages[0].params));
            const std::string hex = to_hex(eb.payload);
            for (std::size_t i = 0; i < hex.size(); i += 120)
                s += " \"" + hex.substr(i, 120) +
                     "\"
                     ";
                     if (hex.empty()) s += " \"\"
                                           ";
                    s += "},
                         ";
        }
    }
    return s;
}

} // namespace packer::engine
