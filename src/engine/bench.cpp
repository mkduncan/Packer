#include "engine/bench.hpp"

#include "archive/reader.hpp"
#include "core/async.hpp"
#include "core/build_info.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/policy.hpp"
#include "engine/report_json.hpp"
#include "filesystem/os.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <map>
#include <random>
#include <thread>

namespace packer::engine {
namespace {

namespace stdfs = std::filesystem;

std::string_view feature_label(std::string_view f) {
    if (f == "deduplication")
        return "deduplication";
    if (f == "dictionaries")
        return "shared dictionaries";
    if (f == "deltas")
        return "delta coding";
    if (f == "filters")
        return "block filters";
    if (f == "transforms")
        return "stream transforms";
    return "solid blocks (1 MiB blocks)";
}

bool has_filters_on(const config::Profile& p) {
    for (const auto& m : Registry::instance().methods())
        if (m.block && m.info.kind == MethodKind::filter && m.availability == Availability::available &&
            config::method_enabled(p, m.info.key))
            return true;
    return false;
}

// Turns `feature` off; false when the base already has it off.
bool turn_off(config::Profile& p, std::string_view feature) {
    if (feature == "deduplication")
        return std::exchange(p.deduplication.enabled, false);
    if (feature == "dictionaries")
        return std::exchange(p.dictionaries.enabled, false);
    if (feature == "deltas")
        return p.deduplication.enabled && std::exchange(p.deduplication.similarity_detection, false);
    if (feature == "solid")
        return std::exchange(p.solid.enabled, false);
    if (feature == "transforms") {
        bool any = false;
        for (auto& [key, on] : p.transforms)
            any |= std::exchange(on, false);
        return std::exchange(p.resources.max_nesting_depth, 0u) > 0 && any;
    }
    // filters
    const bool any = has_filters_on(p);
    for (const auto& m : Registry::instance().methods())
        if (m.block && m.info.kind == MethodKind::filter && m.availability == Availability::available)
            p.codecs[std::string(m.info.key)].enabled = false;
    return any;
}

std::string first_error(const config::Profile& p) {
    for (const auto& i : config::validate_profile(p))
        if (i.severity == config::Severity::error)
            return i.path + ": " + i.message;
    return {};
}

BenchStat stat_of(const std::vector<double>& v) {
    BenchStat s;
    if (v.empty())
        return s;
    s.min = *std::min_element(v.begin(), v.end());
    s.max = *std::max_element(v.begin(), v.end());
    double sum = 0;
    for (double x : v)
        sum += x;
    s.mean = sum / static_cast<double>(v.size());
    if (v.size() > 1) {
        double sq = 0;
        for (double x : v)
            sq += (x - s.mean) * (x - s.mean);
        s.stddev = std::sqrt(sq / static_cast<double>(v.size() - 1));
    }
    return s;
}

// Samples the process resident set and the step's temporary storage every
// 2 ms, and mirrors the step's progress into the benchmark's.
class StepSampler {
public:
    StepSampler(const Progress& step, Progress& outer, std::uint64_t outer_done)
        : step_(step), outer_(outer), outer_done_(outer_done), base_(sysinfo::process_resident_bytes()),
          peak_(base_), thread_(start_stop_thread([this](const std::stop_token& st) {
              while (!st.stop_requested()) {
                  sample();
                  std::this_thread::sleep_for(std::chrono::milliseconds(2));
              }
          })) {}
    struct Usage {
        std::uint64_t memory = 0, temp = 0;
    };
    Usage finish() {
        thread_.request_stop();
        thread_.join();
        sample();
        return {peak_.load() - base_, temp_.load()};
    }

private:
    void sample() {
        const std::uint64_t r = sysinfo::process_resident_bytes();
        if (r > peak_.load())
            peak_.store(r);
        const std::uint64_t t = step_.temp_bytes.load();
        if (t > temp_.load())
            temp_.store(t);
        outer_.done_bytes.store(outer_done_ + std::min(step_.done_bytes.load(), step_.total_bytes.load()));
    }
    const Progress& step_;
    Progress& outer_;
    std::uint64_t outer_done_;
    std::uint64_t base_;
    std::atomic<std::uint64_t> peak_, temp_{0};
    StopThread thread_;
};

stdfs::path root_of(const stdfs::path& input) {
    std::error_code ec;
    stdfs::path abs = stdfs::absolute(input, ec);
    while (!abs.has_filename() && abs.has_relative_path())
        abs = abs.parent_path();
    if (abs.filename() == ".")
        abs = abs.parent_path();
    return abs;
}

std::uint64_t file_size_of(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f)
        return 0;
    const auto pos = f.tellg();
    return pos > 0 ? static_cast<std::uint64_t>(pos) : 0;
}

std::uint64_t input_bytes_of(const std::vector<stdfs::path>& inputs) {
    std::uint64_t total = 0;
    for (const auto& in : inputs) {
        std::error_code ec;
        const stdfs::path r = root_of(in);
        if (stdfs::is_regular_file(stdfs::symlink_status(r, ec))) {
            total += file_size_of(r);
            continue;
        }
        for (stdfs::recursive_directory_iterator it(r, stdfs::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end; it.increment(ec))
            if (it->is_regular_file(ec) && !it->is_symlink(ec))
                total += file_size_of(it->path());
    }
    return total;
}

bool same_content(const stdfs::path& a, const stdfs::path& b, std::uint64_t& bytes) {
    std::ifstream fa(a, std::ios::binary | std::ios::ate), fb(b, std::ios::binary | std::ios::ate);
    if (!fa || !fb)
        return false;
    const auto sa = fa.tellg(), sb = fb.tellg();
    if (sa < 0 || sb < 0 || sa != sb)
        return false;
    fa.seekg(0);
    fb.seekg(0);
    std::vector<char> ba(1 << 20), bb(1 << 20);
    for (;;) {
        fa.read(ba.data(), static_cast<std::streamsize>(ba.size()));
        fb.read(bb.data(), static_cast<std::streamsize>(bb.size()));
        const auto na = fa.gcount(), nb = fb.gcount();
        if (na != nb || !std::equal(ba.begin(), ba.begin() + na, bb.begin()))
            return false;
        bytes += static_cast<std::uint64_t>(na);
        if (na == 0 || !fa)
            return fb.peek() == std::char_traits<char>::eof();
    }
}

// A file restored as its content-identical re-encoding (fidelity "content",
// D-0069, D-0085): PNG, single-member gzip, or single-frame Zstandard.
bool restored_as_reencoding(const stdfs::path& original, const stdfs::path& extracted, std::uint64_t& bytes) {
    auto read = [](const stdfs::path& p) {
        std::ifstream f(p, std::ios::binary);
        return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    };
    const Bytes orig = read(original);
    const Bytes out = read(extracted);
    constexpr std::uint64_t kMax = std::uint64_t{1} << 30;
    for (auto fn : {&transforms::png_reencode, &transforms::gzip_reencode, &transforms::zstd_reencode,
                    &transforms::bzip2_reencode, &transforms::xz_reencode, &transforms::zip_reencode,
                    &transforms::webp_reencode, &transforms::jxl_reencode}) {
        if (const auto r = fn(orig, kMax); r && *r == out) {
            bytes += out.size();
            return true;
        }
    }
    return false;
}

void remove_quietly(const stdfs::path& p) {
    std::error_code ec;
    stdfs::remove_all(p, ec);
}

} // namespace

ExtractionComparison compare_extraction(std::span<const stdfs::path> inputs, const stdfs::path& dest,
                                        std::uint64_t expected_files, const std::stop_token& stop) {
    ExtractionComparison c;
    auto check = [&](const stdfs::path& original, const stdfs::path& extracted) {
        ++c.files;
        std::uint64_t same = 0;
        if (same_content(original, extracted, same)) {
            c.bytes += same;
        } else if (restored_as_reencoding(original, extracted, c.bytes)) {
            ++c.reencoded;
        } else {
            std::string name = path_text(extracted.lexically_relative(dest));
#if defined(_WIN32)
            std::replace(name.begin(), name.end(), '\\', '/'); // as in the archive
#endif
            c.problem = "'" + name + "' differs from the input";
        }
        return c.problem.empty();
    };
    for (const auto& in : inputs) {
        const stdfs::path root = root_of(in);
        const stdfs::path out = dest / root.filename();
        std::error_code ec;
        if (stdfs::is_regular_file(stdfs::symlink_status(root, ec))) {
            if (!check(root, out))
                return c;
            continue;
        }
        if (!stdfs::is_directory(out, ec))
            continue; // excluded or not a directory
        for (stdfs::recursive_directory_iterator it(out, ec), end; !ec && it != end; it.increment(ec)) {
            if (stop.stop_requested()) {
                c.problem = "stopped";
                return c;
            }
            if (!it->is_regular_file(ec) || it->is_symlink(ec))
                continue;
            if (!check(root / it->path().lexically_relative(out), it->path()))
                return c;
        }
    }
    if (c.files != expected_files)
        c.problem = std::format("{} files extracted, {} archived", c.files, expected_files);
    return c;
}

std::string_view bench_kind_name(BenchKind k) noexcept {
    switch (k) {
    case BenchKind::codec:
        return "codec";
    case BenchKind::profile:
        return "profile";
    case BenchKind::ablation:
        return "ablation";
    }
    return "?";
}

Result<BenchCandidate> codec_candidate(const config::Profile& base, std::string_view spec) {
    BenchCandidate c;
    c.kind = BenchKind::codec;
    c.profile = base;
    c.profile.builtin = false;
    const auto colon = spec.find(':');
    const std::string key(spec.substr(0, colon));
    PACKER_TRY_STATUS(config::select_single_codec(c.profile, key));
    c.label = key;
    if (colon != std::string_view::npos) {
        const auto* e = Registry::instance().find(key);
        std::string_view rest = spec.substr(colon + 1);
        while (!rest.empty()) {
            const auto next = rest.find(':');
            const std::string_view kv = rest.substr(0, next);
            rest = next == std::string_view::npos ? std::string_view{} : rest.substr(next + 1);
            const auto eq = kv.find('=');
            if (eq == std::string_view::npos || eq == 0)
                return make_error(ErrorCode::invalid_argument,
                                  std::format("'{}': parameters are written name=value", spec));
            const std::string name(kv.substr(0, eq));
            if (!e || std::none_of(e->info.params.begin(), e->info.params.end(),
                                   [&](const ParamSpec& p) { return p.key == name; }))
                return make_error(ErrorCode::invalid_argument,
                                  std::format("codec '{}' has no parameter '{}'", key, name));
            std::int64_t v = 0;
            const auto text = kv.substr(eq + 1);
            const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
            if (ec != std::errc() || p != text.data() + text.size())
                return make_error(ErrorCode::invalid_argument,
                                  std::format("'{}': '{}' needs an integer", spec, name));
            c.profile.codecs[key].params[name] = v;
            c.label += std::format(" {}={}", name, v);
        }
    }
    // Rules choosing a method would send blocks to other codecs; the others
    // (inclusion, solid groups) keep the input and the block layout.
    std::erase_if(c.profile.format_rules,
                  [](const config::FormatRule& r) { return rule_aspect(r.action) == RuleAspect::method; });
    c.profile.resources.max_nesting_depth = 0;
    for (auto& [k, on] : c.profile.transforms)
        on = false;
    c.profile.deduplication.enabled = false;
    c.profile.deduplication.similarity_detection = false;
    c.profile.dictionaries.enabled = false;
    c.profile.name = base.name + " (" + c.label + ")";
    if (auto e = first_error(c.profile); !e.empty())
        return make_error(ErrorCode::invalid_argument, std::format("{}: {}", c.label, e));
    return c;
}

std::vector<BenchCandidate> default_codec_candidates(const config::Profile& base,
                                                     std::vector<std::string>& skipped) {
    std::vector<BenchCandidate> v;
    for (const auto& m : Registry::instance().methods()) {
        if (!m.block || m.info.kind != MethodKind::codec)
            continue;
        if (m.availability != Availability::available) {
            skipped.push_back(std::format("{}: {}", m.info.key, m.unavailable_reason));
            continue;
        }
        auto c = codec_candidate(base, m.info.key);
        if (c)
            v.push_back(std::move(*c));
        else
            skipped.push_back(c.error().message);
    }
    return v;
}

BenchCandidate profile_candidate(const config::Profile& p) {
    return {"profile " + p.name, BenchKind::profile, p};
}

Result<std::vector<BenchCandidate>> ablation_candidates(const config::Profile& base,
                                                        std::span<const std::string> features,
                                                        std::vector<std::string>& skipped) {
    std::vector<BenchCandidate> v;
    v.push_back({base.name + " (reference)", BenchKind::ablation, base});
    for (const auto& f : features) {
        if (std::find(kAblationFeatures.begin(), kAblationFeatures.end(), f) == kAblationFeatures.end()) {
            std::string names;
            for (auto n : kAblationFeatures)
                names += (names.empty() ? "" : ", ") + std::string(n);
            return make_error(ErrorCode::invalid_argument,
                              std::format("unknown feature '{}' (features: {})", f, names));
        }
        BenchCandidate c{std::format("{} without {}", base.name, feature_label(f)), BenchKind::ablation,
                         base};
        if (!turn_off(c.profile, f)) {
            skipped.push_back(std::format("{}: already off in {}", feature_label(f), base.name));
            continue;
        }
        c.profile.builtin = false;
        v.push_back(std::move(c));
    }
    return v;
}

BenchEnvironment bench_environment() {
    BenchEnvironment e;
    e.system = sysinfo::system_info();
    const std::string type = *build_info::build_type ? build_info::build_type : "unspecified build type";
    e.build = std::format("{} {}, {} {}, C++{}, {}, {} distribution", build_info::product_name,
                          build_info::version, build_info::compiler_id, build_info::compiler_version,
                          build_info::cxx_standard, type, build_info::distribution);
    for (const auto& m : Registry::instance().methods())
        if (m.availability == Availability::available && !m.info.library.empty())
            e.libraries.push_back(
                std::format("{}: {} {}", m.info.key, m.info.library, m.info.library_version));
    return e;
}

Result<BenchReport> run_benchmark(const BenchOptions& o, Progress& progress, std::stop_token stop) {
    if (o.inputs.empty())
        return make_error(ErrorCode::invalid_argument, "no inputs to benchmark");
    if (o.candidates.empty())
        return make_error(ErrorCode::invalid_argument, "no candidates to compare");
    if (o.repetitions < 1 || o.repetitions > kMaxBenchRepetitions)
        return make_error(ErrorCode::invalid_argument,
                          std::format("repetitions must be between 1 and {}", kMaxBenchRepetitions));
    for (std::size_t i = 0; i < o.candidates.size(); ++i)
        for (std::size_t k = 0; k < i; ++k)
            if (o.candidates[i].label == o.candidates[k].label)
                return make_error(ErrorCode::invalid_argument,
                                  "the candidate '" + o.candidates[i].label + "' is listed twice");

    const auto started = std::chrono::steady_clock::now();
    BenchReport rep;
    rep.environment = bench_environment();
    rep.repetitions = o.repetitions;
    const std::uint64_t input = input_bytes_of(o.inputs);
    progress.reset(JobPhase::scanning);
    progress.total_bytes = input * 2 * o.repetitions * o.candidates.size();
    progress.total_items = o.candidates.size();

    std::error_code ec;
    std::mt19937_64 rng(std::random_device{}());
    const std::string dir_name = std::format("packer-bench-{:016x}", rng());
    stdfs::path dir;
    if (!o.work_dir.empty()) {
        stdfs::create_directories(o.work_dir, ec);
        dir = o.work_dir / dir_name;
        if (auto s = fs::os::create_private_directory(dir); !s)
            return make_error(ErrorCode::io, std::format("cannot create the work directory '{}': {}",
                                                         path_text(dir), s.error().message));
    } else {
        // Prefer an owner-only work directory beside the first input; fall back
        // to the system temporary folder if that location is not writable.
        bool created = false;
        stdfs::path first = stdfs::absolute(o.inputs[0], ec).lexically_normal();
        if (!ec) {
            if (!first.has_filename() && first.has_parent_path())
                first = first.parent_path();
            const stdfs::path beside = first.parent_path();
            if (!beside.empty()) {
                const stdfs::path cand = beside / dir_name;
                if (fs::os::create_private_directory(cand)) {
                    dir = cand;
                    created = true;
                }
            }
        }
        if (!created) {
            const stdfs::path tmp = stdfs::temp_directory_path(ec);
            if (ec)
                return make_error(ErrorCode::io, "no temporary directory: " + ec.message());
            dir = tmp / dir_name;
            if (auto s = fs::os::create_private_directory(dir); !s)
                return make_error(ErrorCode::io, std::format("cannot create the work directory '{}': {}",
                                                             path_text(dir), s.error().message));
        }
    }
    struct Cleanup {
        stdfs::path p;
        ~Cleanup() noexcept {
            try {
                remove_quietly(p);
            } catch (...) { // NOLINT(bugprone-empty-catch): best-effort temp dir removal in destructor
            }
        }
    } cleanup{dir};
    const stdfs::path archive = dir / "bench.pkra";
    const stdfs::path out = dir / "out";
    const double cpus = static_cast<double>(std::max(1u, rep.environment.system.logical_processors));
    std::uint64_t done = 0;

    for (const auto& cand : o.candidates) {
        BenchResult r;
        r.label = cand.label;
        r.kind = cand.kind;
        r.profile = cand.profile.name;
        r.settings_json = config::profile_to_json(cand.profile);
        r.round_trip_ok = true;
        std::vector<double> sizes, ctimes, xtimes, cmem, xmem, cpu;
        for (unsigned run = 0; run < o.repetitions; ++run) {
            progress.pause_point(stop);
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            BenchRun br;
            CreateOptions co;
            co.inputs = o.inputs;
            co.output = archive;
            co.profile = cand.profile;
            co.profile.verification.post_write_archive_verification =
                false; // the extraction checks the archive
            co.overwrite = true;
            co.threads = o.threads;
            co.deterministic = o.deterministic;
            progress.phase = JobPhase::compressing;
            progress.set_item(
                std::format("{}: run {} of {}, compressing", cand.label, run + 1, o.repetitions));
            Progress cp;
            cp.pause_from = &progress;
            Result<CreateReport> cr = [&] {
                StepSampler s(cp, progress, done);
                const double cpu0 = sysinfo::process_cpu_seconds();
                const auto t0 = std::chrono::steady_clock::now();
                auto res = create_archive(co, cp, stop);
                br.compress_seconds =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                const double used = sysinfo::process_cpu_seconds() - cpu0;
                if (br.compress_seconds > 0)
                    br.compress_cpu_percent = 100.0 * used / br.compress_seconds / cpus;
                const auto u = s.finish();
                br.compress_memory = u.memory;
                br.temp_bytes = u.temp;
                return res;
            }();
            if (!cr) {
                if (cr.error().code == ErrorCode::cancelled || stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
                r.error = cr.error().message;
                break;
            }
            done += input;
            br.archive_bytes = cr->archive_bytes;
            if (run == 0) {
                r.input_bytes = cr->input_bytes;
                r.files = cr->files;
                r.blocks = cr->blocks;
                r.methods = cr->methods;
                auto reader = archive::ArchiveReader::open(archive);
                if (!reader) {
                    r.error = "the archive cannot be opened: " + reader.error().message;
                    break;
                }
                for (const auto& b : reader->index().blocks)
                    r.payload_bytes += b.stored_size;
                r.overhead_bytes = cr->archive_bytes - std::min(cr->archive_bytes, r.payload_bytes);
            }

            remove_quietly(out);
            ExtractOptions eo;
            eo.archive = archive;
            eo.destination = out;
            eo.continue_on_error = true;
            eo.threads = effective_threads(cand.profile, o.threads);
            progress.phase = JobPhase::extracting;
            progress.set_item(
                std::format("{}: run {} of {}, extracting", cand.label, run + 1, o.repetitions));
            Progress xp;
            xp.pause_from = &progress;
            Result<ExtractReport> xr = [&] {
                StepSampler s(xp, progress, done);
                const auto t0 = std::chrono::steady_clock::now();
                auto res = extract_archive(eo, xp, stop);
                br.extract_seconds =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                br.extract_memory = s.finish().memory;
                return res;
            }();
            if (!xr && (xr.error().code == ErrorCode::cancelled || stop.stop_requested()))
                return make_error(ErrorCode::cancelled, "cancelled");
            done += input;
            progress.done_bytes = done;
            if (!xr) {
                r.round_trip_note = "extraction failed: " + xr.error().message;
            } else if (!xr->ok()) {
                r.round_trip_note = std::format("extraction failed for '{}': {}", xr->failures.front().path,
                                                xr->failures.front().message);
            } else if (run == 0) {
                const auto cmp = compare_extraction(o.inputs, out, cr->files + cr->hardlinks, stop);
                r.compared_files = cmp.files;
                r.compared_bytes = cmp.bytes;
                r.compared_reencoded = cmp.reencoded;
                r.round_trip_note = cmp.problem;
                if (stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
            }
            br.round_trip_ok = r.round_trip_note.empty();
            r.round_trip_ok = r.round_trip_ok && br.round_trip_ok;
            remove_quietly(out);
            remove_quietly(archive);
            sizes.push_back(static_cast<double>(br.archive_bytes));
            ctimes.push_back(br.compress_seconds);
            xtimes.push_back(br.extract_seconds);
            cmem.push_back(static_cast<double>(br.compress_memory));
            xmem.push_back(static_cast<double>(br.extract_memory));
            cpu.push_back(br.compress_cpu_percent);
            r.temp_bytes = std::max(r.temp_bytes, br.temp_bytes);
            r.runs.push_back(br);
        }
        if (!r.error.empty()) {
            r.round_trip_ok = false;
            done = progress.done_bytes = input * 2 * o.repetitions * (rep.results.size() + 1);
        } else {
            r.archive_bytes = stat_of(sizes);
            r.compress_seconds = stat_of(ctimes);
            r.extract_seconds = stat_of(xtimes);
            r.compress_memory = stat_of(cmem);
            r.extract_memory = stat_of(xmem);
            r.cpu_percent = stat_of(cpu);
            if (r.input_bytes)
                r.ratio = r.archive_bytes.mean / static_cast<double>(r.input_bytes);
            const double mib = static_cast<double>(r.input_bytes) / (1024.0 * 1024.0);
            if (r.compress_seconds.mean > 0)
                r.compress_mib_s = mib / r.compress_seconds.mean;
            if (r.extract_seconds.mean > 0)
                r.extract_mib_s = mib / r.extract_seconds.mean;
            rep.input_bytes = r.input_bytes;
            rep.files = r.files;
        }
        rep.results.push_back(std::move(r));
        progress.done_items = rep.results.size();
    }
    progress.phase = JobPhase::finished;
    rep.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    return rep;
}

std::string bench_report_csv(const BenchReport& r) {
    auto q = [](const std::string& s) {
        std::string o = "\"";
        for (char c : s)
            o += c == '"' ? std::string("\"\"") : std::string(1, c);
        return o + "\"";
    };
    std::string s =
        "candidate,kind,input_bytes,archive_bytes,ratio,payload_bytes,overhead_bytes,compress_s_mean,"
        "compress_s_min,compress_s_max,compress_s_stddev,extract_s_mean,extract_s_min,extract_s_max,"
        "extract_s_stddev,compress_mib_s,extract_mib_s,compress_memory_bytes,extract_memory_bytes,"
        "temp_bytes,cpu_percent,runs,round_trip,error\n";
    for (const auto& x : r.results)
        s += std::format(
            "{},{},{},{:.0f},{:.6f},{},{},{:.6f},{:.6f},{:.6f},{:.6f},{:.6f},{:.6f},{:.6f},{:.6f},{:.3f},"
            "{:.3f},{:.0f},{:.0f},{},{:.1f},{},{},{}\n",
            q(x.label), bench_kind_name(x.kind), x.input_bytes, x.archive_bytes.mean, x.ratio,
            x.payload_bytes, x.overhead_bytes, x.compress_seconds.mean, x.compress_seconds.min,
            x.compress_seconds.max, x.compress_seconds.stddev, x.extract_seconds.mean, x.extract_seconds.min,
            x.extract_seconds.max, x.extract_seconds.stddev, x.compress_mib_s, x.extract_mib_s,
            x.compress_memory.max, x.extract_memory.max, x.temp_bytes, x.cpu_percent.mean, x.runs.size(),
            x.ok()            ? "verified"
            : x.error.empty() ? "failed"
                              : "not run",
            q(x.error.empty() ? x.round_trip_note : x.error));
    return s;
}

} // namespace packer::engine
