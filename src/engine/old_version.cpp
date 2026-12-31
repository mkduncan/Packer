#include "engine/old_version.hpp"

#include "filesystem/file.hpp"

#include <algorithm>
#include <utility>

namespace packer::engine {
namespace {

using namespace archive;

// Where the bytes of a stored stream are, going forward.
class ChunkCursor {
public:
    ChunkCursor(const Index& x, const StreamDesc& s) : x_(x), s_(s) {}

    // The chunk that holds the stream's byte `at`, which must not go back.
    struct Place {
        std::uint64_t chunk, offset, left;
    };
    Place find(std::uint64_t at) {
        for (;;) {
            const std::uint64_t id = s_.chunks[range_].first + k_;
            const std::uint64_t length = x_.chunks[static_cast<std::size_t>(id)].length;
            if (at < start_ + length)
                return {id, at - start_, start_ + length - at};
            start_ += length;
            if (++k_ == s_.chunks[range_].count) {
                k_ = 0;
                ++range_;
            }
        }
    }

private:
    const Index& x_;
    const StreamDesc& s_;
    std::size_t range_ = 0;
    std::uint64_t k_ = 0, start_ = 0;
};

} // namespace

std::vector<std::uint64_t> stored_streams(const Index& x, std::uint64_t stream) {
    if (x.streams[static_cast<std::size_t>(stream)].kind == StreamKind::stored)
        return {stream};
    std::vector<std::uint64_t> out, stack{stream};
    std::vector<bool> seen(static_cast<std::size_t>(stream) + 1);
    while (!stack.empty()) {
        const auto s = static_cast<std::size_t>(stack.back());
        stack.pop_back();
        if (seen[s]) // inputs have smaller identifiers
            continue;
        seen[s] = true;
        if (x.streams[s].kind == StreamKind::stored)
            out.push_back(s);
        else
            stack.insert(stack.end(), x.streams[s].inputs.begin(), x.streams[s].inputs.end());
    }
    std::sort(out.begin(), out.end());
    return out;
}

Result<DigestSet> pieces_of_file(const std::filesystem::path& path, const DedupSettings& dedup,
                                 std::size_t max_pieces, const std::function<Status()>& step) {
    PACKER_TRY_ASSIGN(fs::InputFile f, fs::InputFile::open_source(path));
    DigestSet out;
    Chunker chunker(dedup.chunking, dedup.sizes);
    Bytes buf(1u << 20);
    Blake3 h;
    bool open = false;
    for (std::uint64_t at = 0;;) {
        PACKER_TRY_STATUS(step());
        PACKER_TRY_ASSIGN(const std::size_t got, f.read_at(at, buf));
        if (got == 0)
            break;
        at += got;
        for (ByteSpan data = ByteSpan(buf).first(got); !data.empty();) {
            const auto s = chunker.scan(data);
            h.update(data.first(s.consumed));
            data = data.subspan(s.consumed);
            open = !s.cut;
            if (s.cut) {
                out.insert(h.finalize());
                h.reset();
                if (out.size() > max_pieces)
                    return make_error(ErrorCode::limit_exceeded, "too many pieces");
            }
        }
    }
    if (open)
        out.insert(h.finalize());
    return out;
}

Result<OldVersion> read_old_version(ArchiveReader& reader, std::uint64_t stream, const DedupSettings& dedup,
                                    const DigestSet* now, std::uint64_t max_bytes, std::size_t max_pieces,
                                    std::uint64_t max_content, const std::stop_token& stop) {
    const Index& x = reader.index();
    OldVersion v;
    const auto streams = stored_streams(x, stream);
    for (const auto s : streams) {
        const std::uint64_t size = x.streams[static_cast<std::size_t>(s)].size;
        if (size > max_bytes - v.size)
            return make_error(ErrorCode::limit_exceeded, "the old version is too large");
        v.size += size;
    }
    v.referred = v.size >= kMinReferred;
    const bool small = v.size <= kMaxVersionInDictionary;
    const std::uint64_t most = std::min(max_content, kMaxVersionInDictionary);
    std::uint64_t taken = 0;
    for (const auto s : streams) {
        const StreamDesc& d = x.streams[static_cast<std::size_t>(s)];
        ChunkCursor cursor(x, d);
        Chunker chunker(dedup.chunking, dedup.sizes);
        Bytes piece;
        std::uint64_t start = 0; // of the piece
        const auto close = [&]() -> Status {
            const Digest256 digest = Blake3::hash(piece);
            const bool kept = !now || now->contains(digest);
            // A piece that lies in two blocks goes into a dictionary, but nothing refers to it.
            for (std::size_t at = 0; at < piece.size();) {
                const auto place = cursor.find(start + at);
                const auto n =
                    static_cast<std::size_t>(std::min<std::uint64_t>(place.left, piece.size() - at));
                const ByteSpan part = ByteSpan(piece).subspan(at, n);
                const bool whole = n == piece.size();
                OldPiece p;
                p.digest = whole ? digest : Blake3::hash(part);
                p.chunk = place.chunk;
                p.offset = place.offset;
                p.length = n;
                p.kept = kept && whole;
                if ((small || !p.kept) && taken + n <= most) {
                    p.content.assign(part.begin(), part.end());
                    taken += n;
                }
                v.pieces.push_back(std::move(p));
                if (v.pieces.size() > max_pieces)
                    return make_error(ErrorCode::limit_exceeded, "too many pieces");
                at += n;
            }
            start += piece.size();
            piece.clear();
            return {};
        };
        const Status read = reader.read_stream(
            s,
            [&](ByteSpan data) -> Status {
                while (!data.empty()) {
                    const auto cut = chunker.scan(data);
                    piece.insert(piece.end(), data.begin(),
                                 data.begin() + static_cast<std::ptrdiff_t>(cut.consumed));
                    data = data.subspan(cut.consumed);
                    if (cut.cut)
                        PACKER_TRY_STATUS(close());
                }
                return {};
            },
            stop);
        PACKER_TRY_STATUS(read);
        if (!piece.empty())
            PACKER_TRY_STATUS(close());
    }
    return v;
}

Result<OldVersion> read_old_dictionary(ArchiveReader& reader, std::uint64_t stream,
                                       const std::stop_token& stop) {
    const Index& x = reader.index();
    const StreamDesc& d = x.streams[static_cast<std::size_t>(stream)];
    OldVersion v;
    if (d.kind != StreamKind::stored || d.size > kMaxVersionDictionary)
        return v;
    PACKER_TRY_ASSIGN(const Bytes all, reader.stream_bytes(stream, stop));
    std::uint64_t at = 0;
    for (const auto& r : d.chunks)
        for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
            const ChunkDesc& ch = x.chunks[static_cast<std::size_t>(c)];
            if (ch.length == 0)
                continue;
            const auto part =
                ByteSpan(all).subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(ch.length));
            v.pieces.push_back({ch.digest, c, 0, ch.length, false, Bytes(part.begin(), part.end())});
            at += ch.length;
        }
    v.size = d.size;
    return v;
}

} // namespace packer::engine
