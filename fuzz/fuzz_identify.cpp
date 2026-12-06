// Fuzz target: format identification (Section 8). The first byte selects the
// file name (extension hints); the rest is the file head. Classification must
// never crash, must stay within its read bound, and must produce a coherent
// record whose text is valid UTF-8 (reports are JSON).
#include "analysis/identify.hpp"
#include "core/unicode.hpp"

#include <cmath>
#include <cstdlib>
#include <string_view>

using namespace packer;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static constexpr std::string_view kNames[] = {"file",     "a.txt",  "a.jpg",  "a.mp3",  "a.zip", "a.exe",
                                                  "a.cpp",    "a.json", "a.gz",   "a.bin",  "a.pdf", "x.tar",
                                                  "data.csv", "a.yml",  "noext.", ".hidden"};
    if (size == 0)
        return 0;
    const std::string_view name = kNames[data[0] % std::size(kNames)];
    const ByteSpan head(data + 1, size - 1);
    // Claimed file sizes below, equal to, and above the head exercise the
    // truncation-dependent checks.
    for (std::uint64_t file_size :
         {static_cast<std::uint64_t>(head.size()), static_cast<std::uint64_t>(head.size()) * 4 + 1,
          static_cast<std::uint64_t>(head.size() / 2)}) {
        const auto c = analysis::classify(head, file_size, name);
        if (c.format.empty() || c.description.empty() || c.mime.empty())
            std::abort();
        if (c.inspected_bytes > analysis::kHeadBytes || c.inspected_bytes > head.size())
            std::abort();
        if (!(c.entropy >= 0.0 && c.entropy <= 8.0 + 1e-9))
            std::abort();
        if (!(c.estimated_ratio > 0.0 && c.estimated_ratio <= 1.0))
            std::abort();
        if (c.candidate_codecs.empty())
            std::abort();
        for (const auto& t : {c.description, c.evidence, c.structure, c.existing_compression, c.risk_reason})
            if (!unicode::is_valid_utf8(t))
                std::abort();
        if (analysis::content_group(c).empty())
            std::abort();
        for (const auto& t : c.recommended_transforms)
            if (analysis::transform_status(t).empty())
                std::abort();
    }
    return 0;
}
