// Raw storage: the built-in method that is always available and cannot be
// disabled (Section 6). It is the verified fallback for incompressible input.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <cstring>

namespace packer::codecs {
namespace {

class StoreCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::store,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "store",
            .display_name = "Store (no compression)",
            .family = "identity",
            .library = "built-in",
            .library_version = "1",
            .license = "LicenseRef-Packer-First-Party",
            .tier = Tier::core,
            .params = {},
            .speed_note = "memory bandwidth",
            .memory_note = "none beyond the block",
            .suitable_for = "incompressible data (already compressed, encrypted, random)",
            .decoder_note = "built-in; always present",
            .stable_public_format = true,
        };
        return i;
    }
    Result<Bytes> encode(ByteSpan in, const ParamValues&, const BlockContext&) const override {
        return Bytes(in.begin(), in.end());
    }
    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues&, const BlockContext&) const override {
        if (in.size() != out.size())
            return make_error(ErrorCode::corrupt, "store: size mismatch");
        if (!in.empty())
            std::memcpy(out.data(), in.data(), in.size());
        return {};
    }
    std::uint64_t decode_memory(const ParamValues&, std::uint64_t raw_size) const override {
        return raw_size;
    }
};

} // namespace

const BlockMethod& store() {
    static const StoreCodec c;
    return c;
}

} // namespace packer::codecs
