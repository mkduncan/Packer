// Deterministic replay-and-mutate driver for fuzz targets in ordinary
// (non-libFuzzer) builds. Runs every file in the given directories, then a
// fixed number of seeded mutations of each, so fuzz entry points are
// exercised by the regular test tiers and under the sanitizer presets.
//   <target>_replay [--mutations N] [--seed S] <dir>...
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace {

struct Rng {
    std::uint64_t s;
    std::uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
};

std::vector<std::uint8_t> mutate(const std::vector<std::uint8_t>& in,
                                 const std::vector<std::vector<std::uint8_t>>& all, Rng& rng) {
    std::vector<std::uint8_t> v = in;
    const int ops = 1 + static_cast<int>(rng.below(4));
    static constexpr std::uint8_t interesting[] = {0x00, 0x01, 0x7F, 0x80, 0xFF, 0xFE, 0x40, 0x10};
    for (int k = 0; k < ops; ++k) {
        switch (rng.below(8)) {
        case 0: // flip a bit
            if (!v.empty())
                v[rng.below(v.size())] ^= static_cast<std::uint8_t>(1u << rng.below(8));
            break;
        case 1: // random byte
            if (!v.empty())
                v[rng.below(v.size())] = static_cast<std::uint8_t>(rng.next());
            break;
        case 2: // interesting byte
            if (!v.empty())
                v[rng.below(v.size())] = interesting[rng.below(std::size(interesting))];
            break;
        case 3: // truncate
            v.resize(rng.below(v.size() + 1));
            break;
        case 4: { // insert random bytes
            const std::size_t at = rng.below(v.size() + 1);
            const std::size_t n = 1 + rng.below(16);
            for (std::size_t i = 0; i < n; ++i)
                v.insert(v.begin() + static_cast<std::ptrdiff_t>(at), static_cast<std::uint8_t>(rng.next()));
            break;
        }
        case 5: { // erase a range
            if (v.empty())
                break;
            const std::size_t at = rng.below(v.size());
            const std::size_t n = 1 + rng.below(std::min<std::size_t>(32, v.size() - at));
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(at),
                    v.begin() + static_cast<std::ptrdiff_t>(at + n));
            break;
        }
        case 6: { // duplicate a slice
            if (v.empty() || v.size() > (1u << 20))
                break;
            const std::size_t at = rng.below(v.size());
            const std::size_t n = 1 + rng.below(std::min<std::size_t>(64, v.size() - at));
            std::vector<std::uint8_t> slice(v.begin() + static_cast<std::ptrdiff_t>(at),
                                            v.begin() + static_cast<std::ptrdiff_t>(at + n));
            v.insert(v.begin() + static_cast<std::ptrdiff_t>(rng.below(v.size() + 1)), slice.begin(),
                     slice.end());
            break;
        }
        case 7: { // splice with another input
            const auto& o = all[rng.below(all.size())];
            if (o.empty())
                break;
            const std::size_t cut = rng.below(v.size() + 1);
            const std::size_t from = rng.below(o.size());
            v.resize(cut);
            v.insert(v.end(), o.begin() + static_cast<std::ptrdiff_t>(from), o.end());
            break;
        }
        }
    }
    return v;
}

} // namespace

int main(int argc, char** argv) {
    std::size_t mutations = 1000;
    std::uint64_t seed = 0x9E3779B97F4A7C15ull;
    std::vector<std::filesystem::path> dirs;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--mutations") == 0 && i + 1 < argc)
            mutations = std::strtoull(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--seed") == 0 && i + 1 < argc)
            seed = std::strtoull(argv[++i], nullptr, 0);
        else
            dirs.emplace_back(argv[i]);
    }
    std::vector<std::vector<std::uint8_t>> inputs;
    for (const auto& d : dirs) {
        std::error_code ec;
        if (!std::filesystem::is_directory(d, ec))
            continue;
        for (const auto& e : std::filesystem::recursive_directory_iterator(d, ec)) {
            if (!e.is_regular_file())
                continue;
            std::ifstream f(e.path(), std::ios::binary | std::ios::ate);
            if (!f)
                continue;
            const auto end_pos = f.tellg();
            std::vector<std::uint8_t> buf;
            if (end_pos > 0) {
                buf.resize(static_cast<std::size_t>(end_pos));
                f.seekg(0, std::ios::beg);
                f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
                buf.resize(static_cast<std::size_t>(f.gcount()));
            }
            inputs.push_back(std::move(buf));
        }
    }
    if (inputs.empty()) {
        std::fprintf(stderr, "no inputs found\n");
        return 1;
    }
    const auto start = std::chrono::steady_clock::now();
    std::size_t runs = 0;
    for (const auto& in : inputs) {
        LLVMFuzzerTestOneInput(in.data(), in.size());
        ++runs;
    }
    Rng rng{seed};
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        for (std::size_t m = 0; m < mutations; ++m) {
            const auto v = mutate(inputs[i], inputs, rng);
            LLVMFuzzerTestOneInput(v.data(), v.size());
            ++runs;
        }
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("%zu inputs, %zu executions, %.1f s, no crash\n", inputs.size(), runs, secs);
    return 0;
}
