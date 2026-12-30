// GIF image data reconstruction (D-0100). The LZW codes of an image are
// replaced by its pixels (palette indexes in the order of the stream), and the
// inverse writes the codes again. LZW leaves an encoder few choices: where it
// clears its table, how long its data blocks are, and what follows the end
// code. These are parameters; every code stands for the longest string in the
// table, and an image whose codes do not is left as it is.
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/batch_pool.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <exception>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::size_t kHeader = 13; // signature and logical screen descriptor
constexpr std::size_t kMaxImages = 65536;
constexpr std::size_t kMaxParams = 65536; // derived-stream parameter limit (format-v1)
constexpr unsigned kTableSize = 4096;
constexpr unsigned kMaxCodeBits = 12;
constexpr std::size_t kParallelPixels = std::size_t{1} << 20; // fewer are not worth the threads

// Flags of an image in the parameters.
constexpr std::uint8_t kInitialClear = 0x01; // a clear code before the first pixel
constexpr std::uint8_t kNoEnd = 0x02;        // no end code
constexpr std::uint8_t kClearList = 0x04;    // codes before each clear code, one by one
constexpr std::uint8_t kBlockList = 0x08;    // sizes of the data blocks, one by one
constexpr std::uint8_t kTail = 0x10;         // zero bytes after the last code
constexpr std::uint8_t kKnownFlags = 0x1F;
constexpr std::uint8_t kAsBefore = 0x80; // everything as in the image before

// How the program that wrote an image used its choices.
struct Habits {
    std::uint8_t flags = 0;
    std::uint64_t clear_after = 0;     // a clear code after this many codes (0: none)
    std::vector<std::uint64_t> clears; // kClearList
    std::uint8_t block = 255;          // size of every data block but the last
    std::vector<std::uint8_t> blocks;  // kBlockList
    std::uint64_t tail = 0;

    bool lists() const { return (flags & (kClearList | kBlockList)) != 0; }
};

// What the codes and data blocks of one image show of that.
struct Seen {
    bool initial_clear = false, end_code = false;
    std::vector<std::uint64_t> clears; // codes before each later clear code
    std::uint64_t since = 0;           // codes after the last one
    std::vector<std::uint8_t> blocks;
    std::uint64_t tail = 0;
};

// The codes given to pixel strings since the last clear code: string code and
// next pixel to code. A clear is a new generation.
class Dictionary {
public:
    void clear() {
        if (++generation_ == 1u << 12) {
            slots_.fill(0);
            generation_ = 1;
        }
    }
    // The code of the string `code` followed by `pixel`, or kTableSize.
    unsigned find(unsigned code, std::uint8_t pixel) const {
        const std::uint32_t want = tag(code, pixel);
        for (std::size_t h = hash(want);; h = (h + 1) & (kSlots - 1)) {
            if (slots_[h] == want)
                return codes_[h];
            if (slots_[h] >> 20 != generation_)
                return kTableSize;
        }
    }
    void insert(unsigned code, std::uint8_t pixel, unsigned value) {
        const std::uint32_t t = tag(code, pixel);
        std::size_t h = hash(t);
        while (slots_[h] >> 20 == generation_)
            h = (h + 1) & (kSlots - 1);
        slots_[h] = t;
        codes_[h] = static_cast<std::uint16_t>(value);
    }

private:
    static constexpr std::size_t kSlots = 16384;
    std::uint32_t tag(unsigned code, std::uint8_t pixel) const {
        return generation_ << 20 | std::uint32_t{code} << 8 | pixel;
    }
    static std::size_t hash(std::uint32_t t) { return (t & 0xFFFFFu) * 0x9E3779B1u >> 18; }

    std::array<std::uint32_t, kSlots> slots_{};
    std::array<std::uint16_t, kSlots> codes_{};
    std::uint32_t generation_ = 1;
};

// The LZW codes of `pixels` appended to `out`, at most `limit` bytes of them
// and, with `expected`, only while they are the same. False when they are not,
// or when a pixel or a clear code does not fit the parameters.
bool encode(ByteSpan pixels, unsigned min_bits, const Habits& how, Dictionary& dict, std::uint64_t limit,
            const std::uint8_t* expected, Bytes& out) {
    const unsigned clear = 1u << min_bits;
    const std::size_t begin = out.size();
    std::uint64_t acc = 0;
    unsigned held = 0, bits = min_bits + 1;
    auto write = [&](std::uint8_t byte) {
        const std::size_t at = out.size() - begin;
        if (at >= limit || (expected && expected[at] != byte))
            return false;
        out.push_back(byte);
        return true;
    };
    auto put = [&](unsigned code) {
        acc |= std::uint64_t{code} << held;
        for (held += bits; held >= 8; held -= 8, acc >>= 8)
            if (!write(static_cast<std::uint8_t>(acc)))
                return false;
        return true;
    };
    // `next` is the code of the next new string here. A decoder learns a
    // string one code later, and its table decides how long a code is.
    unsigned next = clear + 2, decoded = clear + 2;
    std::uint64_t since = 0;
    auto restart = [&] {
        if (!put(clear))
            return false;
        bits = min_bits + 1;
        next = decoded = clear + 2;
        since = 0;
        dict.clear();
        return true;
    };
    dict.clear();
    if ((how.flags & kInitialClear) && !restart())
        return false;
    std::size_t listed = 0;
    for (std::size_t i = 0;;) {
        if (how.flags & kClearList) {
            while (listed < how.clears.size() && how.clears[listed] == since) {
                if (!restart())
                    return false;
                ++listed;
            }
        } else if (how.clear_after != 0 && since == how.clear_after && i < pixels.size()) {
            if (!restart())
                return false;
        }
        if (i == pixels.size())
            break;
        unsigned code = pixels[i++];
        if (code >= clear)
            return false;
        for (; i < pixels.size(); ++i) {
            const unsigned longer = dict.find(code, pixels[i]);
            if (longer == kTableSize)
                break;
            code = longer;
        }
        if (!put(code))
            return false;
        if (since != 0 && decoded < kTableSize) {
            ++decoded;
            if (decoded == 1u << bits && bits < kMaxCodeBits)
                ++bits;
        }
        ++since;
        if (i < pixels.size() && next < kTableSize)
            dict.insert(code, pixels[i], next++);
    }
    if (listed != how.clears.size())
        return false;
    if (!(how.flags & kNoEnd) && !put(clear + 1))
        return false;
    if (held > 0 && !write(static_cast<std::uint8_t>(acc)))
        return false;
    for (std::uint64_t k = 0; k < how.tail; ++k)
        if (!write(0))
            return false;
    return true;
}

// Appends the pixels of an image's codes to `pixels` and notes the encoder's
// choices. False when the codes are not valid, when they stand for more than
// `limit` pixels, or when anything but zeros follows them.
bool decode(ByteSpan data, unsigned min_bits, std::uint64_t limit, const TransformContext& ctx, Bytes& pixels,
            Seen& seen) {
    const unsigned clear = 1u << min_bits;
    std::array<std::uint16_t, kTableSize> prefix{}, length{};
    std::array<std::uint8_t, kTableSize> last{};
    for (unsigned i = 0; i < clear; ++i) {
        last[i] = static_cast<std::uint8_t>(i);
        length[i] = 1;
    }
    const std::size_t begin = pixels.size();
    unsigned size = clear + 2, bits = min_bits + 1, before = kTableSize, held = 0;
    std::uint32_t acc = 0;
    std::size_t pos = 0;
    for (std::uint32_t n = 0;; ++n) {
        if ((n & 0xFFFFu) == 0xFFFFu && ctx.expired())
            return false;
        while (held < bits && pos < data.size()) {
            acc |= std::uint32_t{data[pos++]} << held;
            held += 8;
        }
        if (held < bits)
            break;
        const unsigned code = acc & ((1u << bits) - 1);
        acc >>= bits;
        held -= bits;
        if (code == clear + 1) {
            seen.end_code = true;
            break;
        }
        if (code == clear) {
            if (n == 0)
                seen.initial_clear = true;
            else
                seen.clears.push_back(seen.since);
            seen.since = 0;
            size = clear + 2;
            bits = min_bits + 1;
            before = kTableSize;
            continue;
        }
        // The string this very code adds to the table: the one before it and
        // that one's first pixel.
        const bool own = code == size && before != kTableSize && size < kTableSize;
        if (code >= size && !own)
            return false;
        const unsigned whole = own ? length[before] + 1u : length[code];
        if (whole > limit - (pixels.size() - begin))
            return false;
        const std::size_t at = pixels.size();
        pixels.resize(at + whole);
        std::uint8_t* const p = pixels.data() + at;
        unsigned k = own ? before : code;
        for (std::size_t i = own ? whole - 1 : whole; i-- > 0; k = prefix[k])
            p[i] = last[k];
        if (own)
            p[whole - 1] = p[0];
        if (before != kTableSize && size < kTableSize) {
            prefix[size] = static_cast<std::uint16_t>(before);
            last[size] = p[0];
            length[size] = static_cast<std::uint16_t>(length[before] + 1);
            if (++size == 1u << bits && bits < kMaxCodeBits)
                ++bits;
        }
        before = code;
        ++seen.since;
    }
    seen.tail = data.size() - pos + held / 8;
    return acc == 0 && std::all_of(data.begin() + static_cast<std::ptrdiff_t>(pos), data.end(),
                                   [](std::uint8_t b) { return b == 0; });
}

struct Image {
    std::size_t at = 0, end = 0; // its data blocks in the file, without the empty one
    unsigned min_bits = 0;
};

// The images of a GIF file, as far as its blocks can be followed.
std::vector<Image> find_images(ByteSpan in) {
    std::vector<Image> out;
    if (in.size() < kHeader ||
        (std::memcmp(in.data(), "GIF87a", 6) != 0 && std::memcmp(in.data(), "GIF89a", 6) != 0))
        return out;
    auto palette = [](std::uint8_t flags) {
        return (flags & 0x80) ? std::size_t{3} << ((flags & 7) + 1) : std::size_t{0};
    };
    std::size_t pos = kHeader + palette(in[10]);
    while (pos < in.size() && out.size() < kMaxImages) {
        Image image;
        const bool picture = in[pos] == 0x2C;
        if (picture) {
            if (in.size() - pos < 11)
                break;
            pos += 10 + palette(in[pos + 9]);
            if (pos >= in.size())
                break;
            image.min_bits = in[pos++];
        } else if (in[pos] == 0x21) {
            pos += 2;
        } else {
            break;
        }
        image.at = pos;
        while (pos < in.size() && in[pos] != 0)
            pos += std::size_t{1} + in[pos];
        if (pos >= in.size())
            break;
        image.end = pos++;
        if (picture && image.end > image.at && image.min_bits >= 2 && image.min_bits <= 8)
            out.push_back(image);
    }
    return out;
}

bool clears_fit(const Seen& s, std::uint64_t after) {
    if (s.clears.empty())
        return after == 0 || s.since <= after;
    return s.since > 0 && s.since <= after &&
           std::all_of(s.clears.begin(), s.clears.end(), [&](std::uint64_t c) { return c == after; });
}

bool blocks_fit(const Seen& s, std::uint8_t block) {
    return s.blocks.back() <= block &&
           std::all_of(s.blocks.begin(), s.blocks.end() - 1, [&](std::uint8_t b) { return b == block; });
}

std::uint8_t plain_flags(const Seen& s) {
    return static_cast<std::uint8_t>((s.initial_clear ? kInitialClear : 0) | (s.end_code ? 0 : kNoEnd) |
                                     (s.tail ? kTail : 0));
}

Habits habits_of(Seen s) {
    Habits h;
    h.flags = plain_flags(s);
    h.tail = s.tail;
    if (!s.clears.empty())
        h.clear_after = s.clears.front();
    if (s.blocks.size() > 1)
        h.block = s.blocks.front();
    if (!clears_fit(s, h.clear_after)) {
        h.flags |= kClearList;
        h.clears = std::move(s.clears);
    }
    if (!blocks_fit(s, h.block)) {
        h.flags |= kBlockList;
        h.blocks = std::move(s.blocks);
    }
    return h;
}

// Whether the habits of the image before explain this one too. An image too
// small for a clear code or a second data block does not contradict them.
bool as_before(const Seen& s, const Habits& h) {
    return !h.lists() && h.flags == plain_flags(s) && h.tail == s.tail && clears_fit(s, h.clear_after) &&
           blocks_fit(s, h.block);
}

void write_habits(Writer& w, const Habits& h) {
    w.u8(h.flags);
    if (h.flags & kClearList) {
        w.varint(h.clears.size());
        for (const std::uint64_t c : h.clears)
            w.varint(c);
    } else {
        w.varint(h.clear_after);
    }
    if (h.flags & kBlockList)
        w.bytes(h.blocks);
    else
        w.u8(h.block);
    if (h.flags & kTail)
        w.varint(h.tail);
}

Result<Habits> read_habits(Reader& r, std::uint8_t flags) {
    Habits h;
    h.flags = flags;
    if (flags & kClearList) {
        PACKER_TRY_ASSIGN(const std::uint64_t n, r.varint_max(kMaxParams, "clear code count"));
        for (std::uint64_t i = 0; i < n; ++i) {
            PACKER_TRY_ASSIGN(const std::uint64_t c, r.varint());
            h.clears.push_back(c);
        }
    } else {
        PACKER_TRY_ASSIGN(h.clear_after, r.varint());
    }
    if (flags & kBlockList) {
        PACKER_TRY_ASSIGN(const ByteSpan b, r.bytes(kMaxParams));
        h.blocks.assign(b.begin(), b.end());
    } else {
        PACKER_TRY_ASSIGN(h.block, r.u8());
    }
    if (flags & kTail) {
        PACKER_TRY_ASSIGN(h.tail, r.varint());
    }
    return h;
}

// Appends `data` in the data blocks `h` says, without the empty one at the end.
bool put_blocks(ByteSpan data, const Habits& h, std::uint64_t expected_size, Bytes& out) {
    std::size_t at = 0;
    for (std::size_t k = 0; at < data.size(); ++k) {
        std::size_t n = std::min<std::size_t>(h.block, data.size() - at);
        if (h.flags & kBlockList)
            n = k < h.blocks.size() ? h.blocks[k] : 0;
        if (n == 0 || n > data.size() - at || n + 1 > expected_size - out.size())
            return false;
        out.push_back(static_cast<std::uint8_t>(n));
        out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(at),
                   data.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
        if (at == data.size() && (h.flags & kBlockList) && k + 1 != h.blocks.size())
            return false;
    }
    return !data.empty();
}

// An image to rebuild: what lies before its codes in the rest, its pixels, and
// the place of its habits.
struct Rebuild {
    ByteSpan before, pixels;
    std::size_t how = 0;
};

class GifRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::gif_rebuild;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "gif-rebuild";
            m.display_name = "GIF image data reconstruction";
            m.family = "precompression: decompress, then exact re-compress";
            m.license = "LicenseRef-Packer-First-Party";
            m.tier = Tier::core;
            m.speed_note = "LZW decoding and encoding in each direction";
            m.memory_note = "whole file in memory: input, the rest, and one byte per pixel; with several "
                            "threads the rebuilt codes once more";
            m.suitable_for = "GIF images and animations whose encoder always took the longest string";
            m.decoder_note = "writes the LZW codes again; no encoder library; parameters in "
                             "docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = false;
            m.stable_public_format = true;
            m.max_input = 256ull << 20;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.size() > info().max_input)
            return std::optional<TransformOutput>{};
        std::uint64_t budget = ~0ull;
        if (ctx.max_expansion)
            budget = ctx.max_expansion > input.size() ? ctx.max_expansion - input.size() : 0;
        const auto dict = std::make_unique<Dictionary>();
        Bytes rest, pixels, data, again;
        Writer table;
        std::optional<Habits> prev;
        std::size_t at = 0, count = 0, unmatched = 0;
        std::uint64_t packed = 0;
        for (const Image& image : find_images(input)) {
            if (ctx.expired())
                break;
            Seen seen;
            data.clear();
            for (std::size_t p = image.at; p < image.end; p += std::size_t{1} + input[p]) {
                const ByteSpan block = input.subspan(p + 1, input[p]);
                seen.blocks.push_back(input[p]);
                data.insert(data.end(), block.begin(), block.end());
            }
            std::uint64_t limit = budget;
            if (ctx.max_stream_inflation)
                limit = std::min(limit, std::uint64_t{ctx.max_stream_inflation} * data.size() - 1);
            const std::size_t old = pixels.size();
            bool same = false, ok = decode(data, image.min_bits, limit, ctx, pixels, seen);
            if (ok) {
                same = prev && as_before(seen, *prev);
                if (!same)
                    prev = habits_of(std::move(seen));
                again.clear();
                ok = encode(ByteSpan(pixels).subspan(old), image.min_bits, *prev, *dict, data.size(),
                            data.data(), again) &&
                     again.size() == data.size();
                if (!ok && !same)
                    prev.reset();
            }
            Writer entry;
            if (ok) {
                if (same)
                    entry.u8(kAsBefore);
                else
                    write_habits(entry, *prev);
                entry.varint(image.at - at);
                entry.varint(pixels.size() - old);
                if (table.size() + entry.size() > kMaxParams - 8) {
                    pixels.resize(old);
                    break;
                }
            } else {
                pixels.resize(old);
                ++unmatched;
                continue;
            }
            table.raw(entry.data());
            rest.insert(rest.end(), input.begin() + static_cast<std::ptrdiff_t>(at),
                        input.begin() + static_cast<std::ptrdiff_t>(image.at));
            at = image.end;
            budget -= pixels.size() - old;
            packed += data.size();
            ++count;
        }
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        if (count == 0)
            return std::optional<TransformOutput>{};
        rest.insert(rest.end(), input.begin() + static_cast<std::ptrdiff_t>(at), input.end());

        TransformOutput out;
        Writer w;
        w.varint(count);
        w.raw(table.data());
        out.params = w.take();
        out.note = std::format("{} GIF image{} rebuilt: {} bytes of LZW data, {} pixels", count,
                               count == 1 ? "" : "s", packed, pixels.size());
        if (unmatched)
            out.note += std::format("; {} image{} of another encoder kept as {}", unmatched,
                                    unmatched == 1 ? "" : "s", unmatched == 1 ? "it is" : "they are");
        out.parts.push_back(std::move(rest));
        out.parts.push_back(std::move(pixels));
        out.terminal_parts = true;
        out.pixels = 1;
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "gif-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        const ByteSpan rest = parts[0], pixels = parts[1];
        Reader r(params, "gif-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxImages, "image count"));
        if (count == 0)
            return corrupt("no images");
        std::vector<Habits> habits;
        std::vector<Rebuild> images;
        std::size_t rp = 0, pp = 0;
        for (std::uint64_t i = 0; i < count; ++i) {
            PACKER_TRY_ASSIGN(const std::uint8_t flags, r.u8());
            if (flags == kAsBefore) {
                if (habits.empty() || habits.back().lists())
                    return corrupt("no image before to be like");
            } else {
                if ((flags & ~kKnownFlags) != 0)
                    return corrupt("unknown flags");
                PACKER_TRY_ASSIGN(Habits h, read_habits(r, flags));
                habits.push_back(std::move(h));
            }
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t n, r.varint());
            if (gap == 0 || gap > rest.size() - rp)
                return corrupt("gap out of range");
            if (n > pixels.size() - pp)
                return corrupt("pixel count out of range");
            Rebuild image;
            image.before = rest.subspan(rp, static_cast<std::size_t>(gap));
            image.pixels = pixels.subspan(pp, static_cast<std::size_t>(n));
            image.how = habits.size() - 1;
            if (image.before.back() < 2 || image.before.back() > 8)
                return corrupt("LZW code size out of range");
            rp += image.before.size();
            pp += image.pixels.size();
            images.push_back(image);
        }
        PACKER_TRY_STATUS(r.expect_end());
        if (pp != pixels.size())
            return corrupt("unused pixels");

        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        auto encode_image = [&](const Rebuild& image, Dictionary& dict, Bytes& codes) {
            return !ctx.stop.stop_requested() && encode(image.pixels, image.before.back(), habits[image.how],
                                                        dict, expected_size, nullptr, codes);
        };
        auto append = [&](const Rebuild& image, ByteSpan codes) {
            if (image.before.size() > expected_size - out.size())
                return false;
            out.insert(out.end(), image.before.begin(), image.before.end());
            return put_blocks(codes, habits[image.how], expected_size, out);
        };
        std::vector<Bytes> encoded;
        std::atomic<bool> fits{true};
        // True unless the threads could not start.
        auto encode_on_threads = [&](unsigned threads) {
            encoded.resize(images.size());
            std::atomic<std::size_t> next{0};
            std::atomic<std::uint64_t> total{0};
            bool started = false;
            const auto work = [&](std::size_t k) {
                if (k == 0)
                    started = true;
                const auto dict = std::make_unique<Dictionary>();
                for (std::size_t i = next.fetch_add(1); fits && i < images.size(); i = next.fetch_add(1))
                    if (!encode_image(images[i], *dict, encoded[i]) ||
                        total.fetch_add(encoded[i].size()) + encoded[i].size() > expected_size)
                        fits = false;
            };
            try {
                BatchPool pool(threads);
                pool.run(threads, work);
            } catch (const std::exception&) {
                if (started)
                    throw;
                encoded.clear();
            }
            return started;
        };
        const unsigned threads =
            static_cast<unsigned>(std::min<std::size_t>({ctx.threads, images.size(), 17}));
        if (threads < 2 || pixels.size() < kParallelPixels || !encode_on_threads(threads)) {
            const auto dict = std::make_unique<Dictionary>();
            Bytes codes;
            for (std::size_t i = 0; fits && i < images.size(); ++i) {
                codes.clear();
                fits = encode_image(images[i], *dict, codes) && append(images[i], codes);
            }
        }
        for (std::size_t i = 0; fits && i < encoded.size(); ++i)
            fits = append(images[i], encoded[i]);
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        if (!fits)
            return corrupt("the pixels do not fit the parameters or the recorded size");
        if (rest.size() - rp != expected_size - out.size())
            return corrupt("output size differs from the recorded size");
        out.insert(out.end(), rest.begin() + static_cast<std::ptrdiff_t>(rp), rest.end());
        return out;
    }
};

} // namespace

const StreamTransform& gif_rebuild() {
    static const GifRebuild t;
    return t;
}

} // namespace packer::transforms
