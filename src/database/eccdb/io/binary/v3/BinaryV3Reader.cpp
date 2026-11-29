// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/BinaryV3Reader.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>

#include "binary/v3/ContainerDetail.h"

namespace eccdb::binary_v3 {
namespace {

void readAt(std::ifstream& input, uint64_t offset, char* data, std::size_t size)
{
  if (size == 0) return;
  input.seekg(static_cast<std::streamoff>(offset));
  if (size > static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max()) || !input.read(data, size)) {
    throw std::runtime_error("truncated Binary v3 archive");
  }
}

bool selected(BinaryLoadMask mask, BinaryV3ChunkType type)
{
  using enum BinaryV3ChunkType;
  if (mask == BinaryLoadMask::kFull || type == kSymbolTable || type == kDesignGlobalPod) return true;
  switch (mask) {
    case BinaryLoadMask::kNetlistOnly:
      return type == kDesignInstancesPod || type == kDesignNetlistCsrPod;
    case BinaryLoadMask::kViewerFirstFrame:
      return type == kTechLayersPod || type == kOverviewTilesPod || type == kPackDrcPod || type == kPackClockTreePod;
    default:
      return false;
  }
}

bool supported(const BinaryV3ChunkEntry& entry)
{
  return detail::known(entry.chunk_type) && entry.schema_major == 1;
}

}  // namespace

BinaryV3Reader::BinaryV3Reader(const std::filesystem::path& path) : _input(path, std::ios::binary | std::ios::ate)
{
  const auto end = _input.tellg();
  if (end < static_cast<std::streamoff>(sizeof(_header))) throw std::runtime_error("missing or truncated Binary v3 header");
  const auto file_size = static_cast<uint64_t>(end);
  readAt(_input, 0, reinterpret_cast<char*>(&_header), sizeof(_header));
  if (std::memcmp(_header.magic, kMagic, sizeof(kMagic)) != 0 || _header.format_major != 3) {
    throw std::runtime_error("invalid Binary v3 magic or format major");
  }
  if (_header.header_crc32 != detail::crc(detail::bytes(_header).first(offsetof(BinaryV3FileHeader, header_crc32)))) {
    throw std::runtime_error("Binary v3 header CRC mismatch");
  }
  if (_header.domain_kind < 1 || _header.domain_kind > 4) throw std::runtime_error("invalid Binary v3 domain kind");
  const auto toc_bytes = uint64_t{_header.chunk_count} * sizeof(BinaryV3ChunkEntry);
  if (_header.toc_offset < sizeof(_header) || _header.toc_offset % 8 != 0
      || _header.toc_offset > file_size || toc_bytes != file_size - _header.toc_offset) {
    throw std::runtime_error("invalid Binary v3 TOC alignment or length");
  }

  _entries.resize(_header.chunk_count);
  readAt(_input, _header.toc_offset, reinterpret_cast<char*>(_entries.data()), toc_bytes);
  std::set<uint32_t> types;
  uint64_t previous_end = sizeof(_header);
  for (const auto& entry : _entries) {
    if (!types.insert(entry.chunk_type).second) throw std::runtime_error("duplicate Binary v3 chunk type");
    if (entry.file_offset % 8 != 0 || entry.file_offset < previous_end || entry.file_offset > _header.toc_offset
        || entry.stored_bytes > _header.toc_offset - entry.file_offset) {
      throw std::runtime_error("invalid Binary v3 chunk alignment, overlap or length");
    }
    previous_end = entry.file_offset + entry.stored_bytes;
    if (!supported(entry)) {
      if ((entry.flags & kOptional) == 0) throw std::runtime_error("unknown required Binary v3 chunk or schema major");
      continue;
    }
    const auto codec = static_cast<BinaryCodec>(entry.codec);
    if (codec > BinaryCodec::kZlib || ((_header.flags & kViewerMmap) && codec != BinaryCodec::kNone)
        || (codec == BinaryCodec::kNone && entry.stored_bytes != entry.raw_bytes)
        || entry.raw_bytes > std::vector<char>().max_size()) {
      throw std::runtime_error("invalid Binary v3 chunk codec or raw length");
    }
  }
}

const BinaryV3ChunkEntry* BinaryV3Reader::find(BinaryV3ChunkType type) const noexcept
{
  const auto it = std::find_if(_entries.begin(), _entries.end(),
                              [=](const auto& entry) { return entry.chunk_type == static_cast<uint32_t>(type); });
  return it != _entries.end() && supported(*it) ? &*it : nullptr;
}

std::vector<char> BinaryV3Reader::readStored(const BinaryV3ChunkEntry& entry)
{
  std::vector<char> data(entry.stored_bytes);
  readAt(_input, entry.file_offset, data.data(), data.size());
  if (detail::crc(data) != entry.crc32) {
    throw std::runtime_error("Binary v3 chunk CRC mismatch for type " + std::to_string(entry.chunk_type));
  }
  return data;
}

BinaryV3Chunk BinaryV3Reader::read(BinaryV3ChunkType type)
{
  const auto* entry = find(type);
  if (!entry) throw std::runtime_error("missing Binary v3 chunk " + std::to_string(static_cast<uint32_t>(type)));
  return {*entry, detail::decompress(*entry, readStored(*entry))};
}

std::vector<BinaryV3Chunk> BinaryV3Reader::load(BinaryLoadMask mask)
{
  std::vector<BinaryV3Chunk> chunks;
  if (mask != BinaryLoadMask::kFull) {
    for (const auto& entry : _entries) {
      if (supported(entry) && selected(mask, static_cast<BinaryV3ChunkType>(entry.chunk_type))) {
        chunks.push_back(read(static_cast<BinaryV3ChunkType>(entry.chunk_type)));
      }
    }
    return chunks;
  }

  detail::Fingerprint hash;
  for (const auto& entry : _entries) {
    auto stored = readStored(entry);
    hash.update(stored);
    if (supported(entry)) chunks.push_back({entry, detail::decompress(entry, std::move(stored))});
  }
  hash.update(detail::bytes(std::span<const BinaryV3ChunkEntry>{_entries}));
  const auto digest = hash.digest();
  if (digest.low64 != _header.self_hash_lo || digest.high64 != _header.self_hash_hi) {
    throw std::runtime_error("Binary v3 content fingerprint mismatch");
  }
  return chunks;
}

}  // namespace eccdb::binary_v3
