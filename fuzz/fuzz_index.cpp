// Fuzz target: archive structure decoders (header, trailer, block header,
// index record, index body) and index validation. Also checks that decoding
// is canonical: decode(encode(decode(x))) re-encodes identically.
#include "archive/codec.hpp"

#include <cstdlib>

using namespace packer;
using namespace packer::archive;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const ByteSpan in(data, size);
    (void)decode_header(in.first(std::min<std::size_t>(size, kHeaderSize)));
    if (size >= kTrailerSize)
        (void)decode_trailer(in.last(kTrailerSize));
    if (size >= kBlockHeaderSize)
        (void)decode_block_header(in.first(kBlockHeaderSize), 0);
    (void)decode_index_record(in, 0, 1u << 24);

    auto idx = decode_index_body(in);
    if (!idx)
        return 0;
    (void)validate_index(*idx, kHeaderSize, 1ull << 40);
    (void)derived_depths(*idx);
    const Bytes once = encode_index_body(*idx);
    auto again = decode_index_body(once);
    if (!again)
        std::abort(); // a re-encoded index must always decode
    if (encode_index_body(*again) != once)
        std::abort(); // encoding must be canonical
    return 0;
}
