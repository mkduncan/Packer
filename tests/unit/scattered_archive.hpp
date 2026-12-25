// An archive whose one file is put together from many small parts, each of
// which lies in a large block of its own.
#pragma once

#include "archive/pipeline.hpp"
#include "archive/writer.hpp"
#include "codecs/codecs.hpp"
#include "core/hash.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <span>
#include <utility>
#include <vector>

namespace packer::testsupport {

// Writes the archive and returns the file's content. Container-split separates
// `pieces` pieces of 1,000 bytes; with the skeleton, `pieces` + 1 blocks of
// `block_bytes` decoded bytes hold one part each.
inline Result<Bytes> write_scattered_archive(const std::filesystem::path& path, std::size_t pieces,
                                             std::size_t block_bytes) {
    constexpr std::size_t kStep = 1024, kPiece = 1000;
    Bytes file(pieces * kStep);
    for (std::size_t i = 0; i < file.size(); ++i)
        file[i] = static_cast<std::uint8_t>((i * 2654435761u) >> 13);
    std::vector<transforms::Piece> layout(pieces);
    for (std::size_t i = 0; i < pieces; ++i) {
        layout[i].offset = i * kStep;
        layout[i].length = kPiece;
    }
    PACKER_TRY_ASSIGN(const TransformOutput split, transforms::container_split_output(file, layout));
    archive::WriterOptions options;
    options.overwrite = true;
    options.uuid = std::array<std::uint8_t, 16>{1};
    PACKER_TRY_ASSIGN(auto w, archive::ArchiveWriter::create(path, options));
    archive::Index& x = w.index();
    archive::StreamDesc whole;
    for (const Bytes& part : split.parts) {
        Bytes raw(block_bytes);
        const std::size_t at = block_bytes / 2;
        std::copy(part.begin(), part.end(), raw.begin() + static_cast<std::ptrdiff_t>(at));
        const archive::StageSpec zstd{&codecs::zstd(), default_params(codecs::zstd().info())};
        PACKER_TRY_ASSIGN(const archive::EncodedBlock encoded,
                          archive::encode_block(raw, std::span(&zstd, 1), {}));
        PACKER_TRY_ASSIGN(const std::uint64_t block, w.add_block(encoded));
        archive::StreamDesc s;
        s.size = part.size();
        s.chunks.push_back({x.chunks.size(), 1});
        x.chunks.push_back({block, at, part.size(), Blake3::hash(part)});
        whole.inputs.push_back(x.streams.size());
        x.streams.push_back(std::move(s));
    }
    whole.kind = archive::StreamKind::derived;
    whole.size = file.size();
    whole.method = {method_id::container_split, transforms::container_split().info().version};
    whole.params = split.params;
    whole.digest = Blake3::hash(file);
    archive::Entry e;
    e.name = "file";
    e.size = file.size();
    e.stream = x.streams.size();
    e.digest = whole.digest;
    x.streams.push_back(std::move(whole));
    x.entries.push_back(std::move(e));
    PACKER_TRY_ASSIGN([[maybe_unused]] const auto written, w.finish());
    return file;
}

} // namespace packer::testsupport
