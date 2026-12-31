// The sample frames of WAVE and AIFF/AIFC files (pcm_file.hpp).
#include "transforms/pcm_file.hpp"

#include "core/serialize.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

namespace packer::transforms {
namespace {

// WAVE_FORMAT_EXTENSIBLE subformat KSDATAFORMAT_SUBTYPE_PCM after its first two bytes (1, 0).
constexpr std::uint8_t kPcmGuidTail[] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80,
                                         0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

std::uint16_t le16(ByteSpan b, std::size_t i) {
    return static_cast<std::uint16_t>(b[i] | b[i + 1] << 8);
}
std::uint16_t be16(ByteSpan b, std::size_t i) {
    return static_cast<std::uint16_t>((b[i] << 8) | b[i + 1]);
}
std::uint32_t le32(ByteSpan b, std::size_t i) {
    return static_cast<std::uint32_t>(b[i]) | static_cast<std::uint32_t>(b[i + 1]) << 8 |
           static_cast<std::uint32_t>(b[i + 2]) << 16 | static_cast<std::uint32_t>(b[i + 3]) << 24;
}
std::uint32_t be32(ByteSpan b, std::size_t i) {
    return static_cast<std::uint32_t>(b[i]) << 24 | static_cast<std::uint32_t>(b[i + 1]) << 16 |
           static_cast<std::uint32_t>(b[i + 2]) << 8 | static_cast<std::uint32_t>(b[i + 3]);
}
bool tag(ByteSpan b, std::size_t i, const char (&t)[5]) {
    return std::memcmp(b.data() + i, t, 4) == 0;
}

std::uint32_t parse_ieee80_rate(ByteSpan b, std::size_t i) {
    const unsigned exp = (static_cast<unsigned>(b[i] & 0x7Fu) << 8) | b[i + 1];
    const std::uint32_t mant = be32(b, i + 2);
    if (exp < 16383 || exp > 16383 + 20 || (mant & 0x80000000u) == 0)
        return kDefaultRate;
    return mant >> (31 - (exp - 16383));
}

std::optional<PcmLayout> parse_aiff(ByteSpan in) {
    if (in.size() < 12 || !tag(in, 0, "FORM"))
        return std::nullopt;
    const bool aiff = tag(in, 8, "AIFF");
    const bool aifc = tag(in, 8, "AIFC");
    if (!aiff && !aifc)
        return std::nullopt;
    PcmLayout l;
    bool comm = false;
    std::uint64_t comm_frames = 0;
    std::optional<std::pair<std::size_t, std::uint64_t>> ssnd;
    for (std::size_t at = 12; at + 8 <= in.size();) {
        const std::uint64_t size = be32(in, at + 4);
        const std::size_t body = at + 8;
        if (tag(in, at, "SSND")) {
            if (ssnd || in.size() - body < 8 || size < 8)
                return std::nullopt;
            ssnd = std::pair{body, size};
            if (comm)
                break;
            if (size > in.size() - body)
                return std::nullopt;
        } else {
            if (size > in.size() - body)
                return std::nullopt;
            if (tag(in, at, "COMM")) {
                if (comm || size < (aifc ? 22u : 18u))
                    return std::nullopt;
                const unsigned channels = be16(in, body);
                comm_frames = be32(in, body + 2);
                const unsigned bits = be16(in, body + 6);
                if (channels < 1 || channels > kMaxPcmChannels)
                    return std::nullopt;
                if (bits != 8 && bits != 16 && bits != 24 && bits != 32)
                    return std::nullopt;
                bool be = true;
                bool s8 = true;
                if (aifc) {
                    if (tag(in, body + 18, "NONE") || tag(in, body + 18, "twos")) {
                        be = true;
                        s8 = true;
                    } else if (tag(in, body + 18, "sowt")) {
                        be = false;
                        s8 = true;
                    } else if (tag(in, body + 18, "raw ") && bits == 8) {
                        be = false;
                        s8 = false;
                    } else {
                        return std::nullopt;
                    }
                }
                l.channels = channels;
                l.bytes = bits / 8;
                l.rate = parse_ieee80_rate(in, body + 8);
                l.big_endian = l.bytes > 1 && be;
                l.signed_8bit = l.bytes == 1 && s8;
                comm = true;
                if (ssnd)
                    break;
            }
        }
        const std::uint64_t step = size + (size & 1u);
        if (step > in.size() - body)
            break;
        at = body + static_cast<std::size_t>(step);
    }
    if (!comm || !ssnd)
        return std::nullopt;
    const std::size_t body = ssnd->first;
    const std::uint64_t size = ssnd->second;
    const std::uint64_t ssnd_off = be32(in, body);
    if (8ull + ssnd_off > size || 8ull + ssnd_off > in.size() - body)
        return std::nullopt;
    l.data_offset = body + 8 + ssnd_off;
    const std::uint64_t avail = std::min<std::uint64_t>(size - 8 - ssnd_off, in.size() - l.data_offset);
    l.frames = std::min<std::uint64_t>(comm_frames, avail / (std::uint64_t{l.channels} * l.bytes));
    return l;
}

} // namespace

std::optional<PcmLayout> parse_pcm_file(ByteSpan in) {
    if (auto aiff = parse_aiff(in))
        return aiff;
    if (in.size() < 12 || !tag(in, 0, "RIFF") || !tag(in, 8, "WAVE"))
        return std::nullopt;
    PcmLayout l;
    bool fmt = false;
    for (std::size_t at = 12; at + 8 <= in.size();) {
        const std::uint64_t size = le32(in, at + 4);
        const std::size_t body = at + 8;
        if (tag(in, at, "data")) {
            if (!fmt)
                return std::nullopt;
            l.data_offset = body;
            l.frames =
                std::min<std::uint64_t>(size, in.size() - body) / (std::uint64_t{l.channels} * l.bytes);
            return l;
        }
        if (size > in.size() - body)
            return std::nullopt;
        if (tag(in, at, "fmt ")) {
            if (size < 16 || fmt)
                return std::nullopt;
            const std::uint16_t format = le16(in, body);
            const unsigned channels = le16(in, body + 2), align = le16(in, body + 12),
                           bits = le16(in, body + 14);
            if (format == 0xFFFE) {
                if (size < 40 || le16(in, body + 24) != 1 ||
                    std::memcmp(in.data() + body + 26, kPcmGuidTail, sizeof kPcmGuidTail) != 0)
                    return std::nullopt;
            } else if (format != 1) {
                return std::nullopt;
            }
            if (channels < 1 || channels > kMaxPcmChannels)
                return std::nullopt;
            if (bits != 8 && bits != 16 && bits != 24 && bits != 32)
                return std::nullopt;
            if (align != channels * bits / 8)
                return std::nullopt;
            l.channels = channels;
            l.bytes = bits / 8;
            l.rate = le32(in, body + 4);
            fmt = true;
        }
        at = body + static_cast<std::size_t>(size) + (size & 1);
    }
    return std::nullopt;
}

Bytes without_samples(ByteSpan in, const PcmLayout& l) {
    const auto first = in.begin() + static_cast<std::ptrdiff_t>(l.data_offset);
    Bytes rest(in.begin(), first);
    rest.insert(rest.end(), first + static_cast<std::ptrdiff_t>(l.pcm_size()), in.end());
    return rest;
}

Bytes pcm_params(const PcmLayout& l) {
    Writer w;
    w.varint(l.data_offset);
    w.varint(l.frames);
    w.u8(static_cast<std::uint8_t>(l.channels | (l.big_endian ? 0x80u : 0u) | (l.signed_8bit ? 0x40u : 0u)));
    w.u8(static_cast<std::uint8_t>(l.bytes));
    return w.take();
}

Result<PcmLayout> read_pcm_params(ByteSpan params, std::string_view key, bool flags, std::uint64_t rest_size,
                                  std::uint64_t file_size) {
    const std::string name(key);
    auto corrupt = [&name](const std::string& what) {
        return make_error(ErrorCode::corrupt, name + ": " + what);
    };
    const std::string context = name + " parameters";
    Reader r(params, context);
    PcmLayout l;
    PACKER_TRY_ASSIGN(l.data_offset, r.varint());
    PACKER_TRY_ASSIGN(l.frames, r.varint());
    PACKER_TRY_ASSIGN(const std::uint8_t channels, r.u8());
    PACKER_TRY_ASSIGN(const std::uint8_t bytes, r.u8());
    PACKER_TRY_STATUS(r.expect_end());
    if ((channels & 0xC0u) != 0 && !flags)
        return corrupt("v2 AIFF sample flags in a v1 stream");
    l.big_endian = (channels & 0x80u) != 0;
    l.signed_8bit = (channels & 0x40u) != 0;
    l.channels = channels & 0x3Fu;
    l.bytes = bytes;
    if (l.channels < 1 || l.channels > kMaxPcmChannels || l.bytes < 1 || l.bytes > 4)
        return corrupt("invalid sample format");
    if ((l.big_endian && l.bytes == 1) || (l.signed_8bit && l.bytes != 1))
        return corrupt("invalid sample byte-order or sign flags");
    if (l.data_offset > rest_size)
        return corrupt("sample data offset out of range");
    if (l.frames > file_size / (std::uint64_t{l.channels} * l.bytes) || rest_size + l.pcm_size() != file_size)
        return corrupt("sizes differ from the recorded size");
    return l;
}

Bytes with_gap_for_samples(ByteSpan rest, const PcmLayout& l, std::uint64_t file_size) {
    Bytes out(static_cast<std::size_t>(file_size));
    const auto head = static_cast<std::size_t>(l.data_offset);
    std::memcpy(out.data(), rest.data(), head);
    std::memcpy(out.data() + head + l.pcm_size(), rest.data() + head, rest.size() - head);
    return out;
}

} // namespace packer::transforms
