// BCJ2 branch conversion for x86 and x86-64 code (D-0056), from the LZMA
// SDK's Bcj2Enc.c and Bcj2.c. The forward direction moves the absolute
// targets of E8 calls and E9/0F8x jumps into two separate streams, so the
// opcode stream, the call targets, and the jump targets are each stored (and
// compressed) as parts of their own; a range-coded fourth stream records
// which markers were converted. The parts are the four BCJ2 streams of the 7z
// format (MAIN, CALL, JUMP, RC) for a stream starting at offset 0, with the
// encoder's default relative-offset limit and the input size as the file
// size. The inverse is the SDK's decoder, which accepts the output of any
// BCJ2 encoder, so the encoder is not pinned.
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <Bcj2.h>
#include <array>
#include <format>
#include <new>

namespace packer::transforms {
namespace {

constexpr std::uint64_t kMaxInput = 256ull << 20;

class Bcj2X86 final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::bcj2_x86;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "bcj2-x86";
            m.display_name = "BCJ2 x86 branch conversion";
            m.family = "preprocessing: x86 call and jump targets separated into their own streams";
            m.library = "LZMA SDK (Igor Pavlov)";
            m.library_version = "25.01";
            m.license = "LicenseRef-Public-Domain";
            m.tier = Tier::core;
            m.speed_note = "forward and inverse: hundreds of MB/s (one pass)";
            m.memory_note = "whole stream in memory: input and the four streams";
            m.suitable_for = "x86 and x86-64 executables (PE, ELF)";
            m.decoder_note = "BCJ2 decoder of the LZMA SDK (the 7z BCJ2 streams); docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = false;
            m.stable_public_format = true;
            m.max_input = kMaxInput;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.empty() || input.size() > kMaxInput)
            return std::optional<TransformOutput>{};
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        std::array<Bytes, BCJ2_NUM_STREAMS> s;
        try {
            const std::size_t quarter = (input.size() / 16 + 16) & ~std::size_t{3};
            s[BCJ2_STREAM_MAIN].resize(input.size() + 16);
            s[BCJ2_STREAM_CALL].resize(quarter);
            s[BCJ2_STREAM_JUMP].resize(quarter);
            s[BCJ2_STREAM_RC].resize(quarter);
            CBcj2Enc enc;
            Bcj2Enc_Init(&enc);
            enc.fileIp64 = 0;
            Bcj2Enc_SET_FileSize(&enc, input.size()) enc.relatLimit = BCJ2_ENC_RELAT_LIMIT_DEFAULT;
            enc.finishMode = BCJ2_ENC_FINISH_MODE_END_STREAM;
            enc.src = input.data();
            enc.srcLim = input.data() + input.size();
            for (unsigned k = 0; k < BCJ2_NUM_STREAMS; ++k) {
                enc.bufs[k] = s[k].data();
                enc.lims[k] = s[k].data() + s[k].size();
            }
            for (;;) {
                Bcj2Enc_Encode(&enc);
                if (enc.state == BCJ2_ENC_STATE_FINISHED)
                    break;
                if (enc.state >= BCJ2_NUM_STREAMS)
                    return make_error(ErrorCode::internal,
                                      "bcj2-x86: encoder stopped before the end of the input");
                // One stream's buffer is full: double it (CALL and JUMP stay
                // multiples of 4, as the encoder requires).
                Bytes& b = s[enc.state];
                const std::size_t used = static_cast<std::size_t>(enc.bufs[enc.state] - b.data());
                b.resize(b.size() * 2);
                enc.bufs[enc.state] = b.data() + used;
                enc.lims[enc.state] = b.data() + b.size();
            }
            for (unsigned k = 0; k < BCJ2_NUM_STREAMS; ++k)
                s[k].resize(static_cast<std::size_t>(enc.bufs[k] - s[k].data()));
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "bcj2-x86: out of memory");
        }
        const std::size_t calls = s[BCJ2_STREAM_CALL].size() / 4, jumps = s[BCJ2_STREAM_JUMP].size() / 4;
        if (calls + jumps == 0)
            return std::optional<TransformOutput>{};
        TransformOutput out;
        out.note = std::format("BCJ2: {} calls and {} jumps converted; streams {} + {} + {} + {} bytes",
                               calls, jumps, s[0].size(), s[1].size(), s[2].size(), s[3].size());
        for (auto& p : s)
            out.parts.push_back(std::move(p));
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "bcj2-x86: " + what);
        };
        if (parts.size() != BCJ2_NUM_STREAMS)
            return corrupt("expected 4 parts");
        if (!params.empty())
            return corrupt("unexpected parameters");
        if (expected_size > kMaxInput)
            return make_error(ErrorCode::limit_exceeded,
                              "bcj2-x86: recorded size exceeds the method's limit");
        const ByteSpan main = parts[BCJ2_STREAM_MAIN], call = parts[BCJ2_STREAM_CALL],
                       jump = parts[BCJ2_STREAM_JUMP], rc = parts[BCJ2_STREAM_RC];
        if (call.size() % 4 != 0 || jump.size() % 4 != 0)
            return corrupt("call or jump stream is not a multiple of 4 bytes");
        if (std::uint64_t{main.size()} + call.size() + jump.size() != expected_size)
            return corrupt("stream sizes do not add up to the recorded size");
        if (rc.size() < 5)
            return corrupt("range-coder stream too short");
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        Bytes out;
        try {
            out.resize(static_cast<std::size_t>(expected_size) + 1);
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "bcj2-x86: out of memory");
        }
        // Empty streams point at a valid address, never null (the SDK does
        // pointer arithmetic on them).
        static constexpr Byte kNone = 0;
        CBcj2Dec dec;
        Bcj2Dec_Init(&dec);
        for (unsigned k = 0; k < BCJ2_NUM_STREAMS; ++k) {
            const Byte* p = parts[k].empty() ? &kNone : parts[k].data();
            dec.bufs[k] = p;
            dec.lims[k] = p + parts[k].size();
        }
        dec.dest = out.data();
        dec.destLim = out.data() + expected_size;
        if (Bcj2Dec_Decode(&dec) != SZ_OK)
            return corrupt("invalid range-coder stream");
        if (dec.dest != dec.destLim)
            return corrupt("streams end before the recorded size");
        if (dec.state != BCJ2_STREAM_MAIN && dec.state != BCJ2_DEC_STATE_ORIG)
            return corrupt("a converted branch crosses the end of the stream");
        if (!Bcj2Dec_IsMaybeFinished_code(&dec))
            return corrupt("range-coder stream does not end cleanly");
        for (unsigned k = 0; k < BCJ2_NUM_STREAMS; ++k)
            if (dec.bufs[k] != dec.lims[k])
                return corrupt(std::format("stream {} has unused bytes", k + 1));
        out.resize(static_cast<std::size_t>(expected_size));
        return out;
    }
};

} // namespace

const StreamTransform& bcj2_x86() {
    static const Bcj2X86 t;
    return t;
}

} // namespace packer::transforms
