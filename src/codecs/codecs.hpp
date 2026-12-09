// Accessors for every compiled block method (codecs and filters). The list in
// registry/registry.cpp is the single place where modules are registered.
#pragma once

#include "registry/method.hpp"

namespace packer::codecs {

const BlockMethod& store();
const BlockMethod& zstd();
const BlockMethod& lz4();
const BlockMethod& deflate();
// Warms libdeflate's lazy runtime CPU-dispatch globals once under thread-safe
// static initialization so concurrent worker threads never race on first use.
void init_libdeflate_dispatch() noexcept;
const BlockMethod& deflate64();
const BlockMethod& zopfli();
const BlockMethod& lzfse();
const BlockMethod& kanzi();
const BlockMethod& lzma();
const BlockMethod& snappy();
const BlockMethod& brotli();
const BlockMethod& lzma2();
const BlockMethod& bzip2();
// Whether libbzip2 reported an internal error on this thread since the last
// call (bzip2-rebuild runs the library outside the codec).
bool bzip2_take_internal_error() noexcept;
const BlockMethod& bsc();
const BlockMethod& ppmd();
const BlockMethod& zpaq();

// Block filters (filters.cpp)
const BlockMethod& delta();
const BlockMethod& delta_of_delta();
const BlockMethod& byte_shuffle();
const BlockMethod& bit_shuffle();
const BlockMethod& rle();
const BlockMethod& bcj_x86();
const BlockMethod& bcj_arm();
const BlockMethod& bcj_armthumb();
const BlockMethod& bcj_arm64();
const BlockMethod& bcj_riscv();
const BlockMethod& xor_delta();
const BlockMethod& int_delta();
const BlockMethod& bcj_ppc();
const BlockMethod& bcj_sparc();
const BlockMethod& bcj_ia64();
const BlockMethod& endian_swap();

} // namespace packer::codecs
