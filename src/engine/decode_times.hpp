// How long decoding an archive will still take, for the display.
#pragma once

#include "archive/reader.hpp"
#include "core/work_meter.hpp"

#include <cstdint>
#include <span>

namespace packer::engine {

// Makes each of `blocks` a task of `meter`, up to `threads` of them at once, and has `r` say when it decodes
// them. The meter outlives the reader.
void watch_decoding(archive::ArchiveReader& r, std::span<const std::uint64_t> blocks, unsigned threads,
                    WorkMeter& meter);

} // namespace packer::engine
