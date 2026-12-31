// Fuzz target: stream transforms, whose inverse parses stored
// parameters and parts from archives. Inverse mode feeds arbitrary
// parameters, parts, and recorded size; the inverse must fail cleanly or
// produce exactly the recorded size, never crash or hang. A TAK-X stream is
// decoded once more with its checksums repaired. Forward mode runs
// the parsers on an arbitrary stream; when the transform applies, its parts
// must stay within the expansion limit and the inverse must rebuild the
// stream exactly; png-unfilter takes its image header from the input's first
// bytes. Input layout: transform_input.hpp.
#include "transform_input.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>

using namespace packer;

namespace {

std::uint32_t le24(const std::uint8_t* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto& list = fuzz::transform_list();
    if (size < 1 || list.empty())
        return 0;

    if (data[0] & 0x80) {
        const std::size_t slot = (data[0] & 0x7F) % (list.size() + 8);
        if (slot >= list.size()) {
            const ByteSpan in(data + 1, std::min(size - 1, fuzz::kMaxForward));
            constexpr std::uint64_t kMaxReencode = 128u << 10;
            auto reencode = [&](ByteSpan b) {
                switch (slot - list.size()) {
                case 0:
                    return transforms::png_reencode(b, kMaxReencode);
                case 1:
                    return transforms::gzip_reencode(b, kMaxReencode);
                case 2:
                    return transforms::zstd_reencode(b, kMaxReencode);
                case 3:
                    return transforms::bzip2_reencode(b, kMaxReencode);
                case 4:
                    return transforms::xz_reencode(b, kMaxReencode);
                case 5:
                    return transforms::zip_reencode(b, kMaxReencode);
                case 6:
                    return transforms::webp_reencode(b, kMaxReencode);
                default:
                    return transforms::jxl_reencode(b, kMaxReencode);
                }
            };
            const auto out = reencode(in);
            if (!out)
                return 0;
            if (out->size() == in.size() && std::equal(out->begin(), out->end(), in.begin()))
                std::abort();
            if (reencode(*out))
                std::abort();
            return 0;
        }
        const MethodEntry& e = *list[slot];
        const StreamTransform& tf = *e.transform;
        const std::size_t h = std::min(fuzz::hint_bytes(e), size - 1);
        const ByteSpan in(data + 1 + h, std::min(size - 1 - h, fuzz::kMaxForward));
        TransformContext tc;
        tc.hint = ByteSpan(data + 1, h);
        tc.max_expansion = std::min<std::uint64_t>(16 * in.size() + (32u << 10), 128u << 10);
        // Bounded 5 s deadline (D-6): leaves room for Zopfli and high-preset XZ on
        // small fuzz inputs while guaranteeing units finish well below libFuzzer's
        // -timeout=10 wall-clock ceiling.
        tc.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        auto out = tf.forward(in, tc);
        if (!out) {
            if (out.error().code == ErrorCode::out_of_memory)
                return 0;
            std::abort(); // forward fails only on resource limits or cancellation
        }
        if (!*out)
            return 0;
        std::uint64_t total = 0;
        std::vector<ByteSpan> parts;
        for (const auto& p : (*out)->parts) {
            total += p.size();
            parts.emplace_back(p);
        }
        if (total > tc.max_expansion)
            std::abort();
        auto back = tf.inverse(parts, (*out)->params, in.size(), tc);
        if (!back || !std::equal(back->begin(), back->end(), in.begin(), in.end()))
            std::abort();
        return 0;
    }

    const MethodEntry& e = *list[(data[0] & 0x7F) % list.size()];
    const StreamTransform& tf = *e.transform;

    if (size < 7)
        return 0;
    const std::uint64_t expected = le24(data + 1) % (fuzz::kMaxExpected + 1);
    const std::size_t count = data[4] % (fuzz::kMaxParts + 1);
    std::size_t params_len = data[5] | (data[6] << 8);
    std::size_t pos = 7;
    if (count > 1 && pos + 3 * (count - 1) > size)
        return 0;
    std::vector<std::size_t> lens;
    for (std::size_t p = 0; p + 1 < count; ++p, pos += 3)
        lens.push_back(le24(data + pos));
    params_len = std::min(params_len, size - pos);
    const ByteSpan params(data + pos, params_len);
    pos += params_len;
    std::vector<ByteSpan> parts;
    for (std::size_t p = 0; p < count; ++p) {
        const std::size_t n = p + 1 < count ? std::min(lens[p], size - pos) : size - pos;
        parts.emplace_back(data + pos, n);
        pos += n;
    }
    TransformContext tc;
    tc.max_expansion = fuzz::kMaxExpected;
    auto back = tf.inverse(parts, params, expected, tc);
    if (back && back->size() != expected)
        std::abort();
    if (e.info.key == "wav-takx" && parts.size() == 2) {
        const Bytes repaired = fuzz::with_right_takx_checksums(parts[1]);
        parts[1] = repaired;
        back = tf.inverse(parts, params, expected, tc);
        if (back && back->size() != expected)
            std::abort();
    }
    return 0;
}
