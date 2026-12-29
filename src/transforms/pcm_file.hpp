// WAVE and AIFF/AIFC files with integer PCM samples (pcm_file.cpp): where
// the sample frames lie and how a sample is stored, for the transforms that
// keep the samples as a stream of an audio codec (wav-flac, wav-takx).
#pragma once
#include "core/bytes.hpp"
#include "core/error.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

namespace packer::transforms {

constexpr std::uint64_t kMinPcmData = 4096;   // smaller sample data does not repay a stream's headers
constexpr unsigned kMaxPcmChannels = 8;       // as many as FLAC has
constexpr std::uint32_t kDefaultRate = 44100; // for a rate the codec cannot record; not used to rebuild

struct PcmLayout {
    std::uint64_t data_offset = 0; // first byte of the sample frames
    std::uint64_t frames = 0;      // whole sample frames in the audio data chunk
    unsigned channels = 0;
    unsigned bytes = 0; // per sample
    std::uint32_t rate = 0;
    bool big_endian = false;  // 16/24/32-bit big-endian (AIFF / AIFC NONE/twos)
    bool signed_8bit = false; // signed 8-bit two's complement (AIFF / AIFC NONE/twos/sowt)
    std::uint64_t pcm_size() const { return frames * channels * bytes; }
};

// The layout of a RIFF WAVE or IFF AIFF/AIFC file whose chunks before the
// sample data chunk lie within the input, or nothing. A data chunk cut short
// (an interrupted recording) keeps the whole sample frames the input holds.
std::optional<PcmLayout> parse_pcm_file(ByteSpan in);

// The file without its sample frames: the bytes before the first, then those after the last.
Bytes without_samples(ByteSpan in, const PcmLayout& l);

// The parameters of the transforms: data_offset, frames, channels with the
// byte order and sign flags, bytes.
Bytes pcm_params(const PcmLayout& l);

// The layout in `params`, checked against the size of the first part and the
// recorded size of the file. `flags` allows the byte order and sign flags.
Result<PcmLayout> read_pcm_params(ByteSpan params, std::string_view key, bool flags, std::uint64_t rest_size,
                                  std::uint64_t file_size);

// A file of `file_size` bytes with everything in place but its sample frames.
Bytes with_gap_for_samples(ByteSpan rest, const PcmLayout& l, std::uint64_t file_size);

} // namespace packer::transforms
