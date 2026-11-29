// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/BinaryV3Writer.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <set>
#include <stdexcept>

#include "binary/v3/ContainerDetail.h"
#include "design/schema/DesignEntitySchema.h"

namespace eccdb::binary_v3 {
namespace {

void writeBytes(std::ostream& output, std::span<const char> bytes)
{
  if (!bytes.empty()) output.write(bytes.data(), bytes.size());
  if (!output) throw std::runtime_error("failed to write Binary v3 archive");
}

class PendingFile
{
 public:
  explicit PendingFile(const std::filesystem::path& destination)
  {
    static std::atomic<uint64_t> serial{};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    do {
      _directory = destination;
      _directory += ".partial-" + std::to_string(now) + '-' + std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
    } while (!std::filesystem::create_directory(_directory));
  }

  ~PendingFile()
  {
    std::error_code ignored;
    std::filesystem::remove_all(_directory, ignored);
  }

  [[nodiscard]] std::filesystem::path path() const { return _directory / "archive"; }

 private:
  std::filesystem::path _directory;
};

}  // namespace

BinaryV3FileHeader BinaryV3Writer::write(const std::filesystem::path& path, BinaryDomainKind domain,
                                       std::span<const BinaryV3Chunk> chunks, BinaryWriteOptions options,
                                       uint64_t tech_hash, uint64_t lib_hash)
{
  if (chunks.size() > UINT32_MAX) throw std::length_error("too many Binary v3 chunks");
  const auto codec = availableCodec(options.codec);
  if (codec > BinaryCodec::kZlib || domain < BinaryDomainKind::kTech || domain > BinaryDomainKind::kBundle) {
    throw std::invalid_argument("invalid Binary v3 domain or codec");
  }
  std::set<uint32_t> seen;
  for (const auto& chunk : chunks) {
    if (!seen.insert(chunk.entry.chunk_type).second) throw std::invalid_argument("duplicate Binary v3 chunk");
  }

  BinaryV3FileHeader header{};
  std::memcpy(header.magic, kMagic, sizeof(kMagic));
  header.format_major = 3;
  header.domain_kind = static_cast<uint16_t>(domain);
  if constexpr (sizeof(DesignEntity) == 8) header.flags |= kEntity64;
  if (codec == BinaryCodec::kNone) header.flags |= kViewerMmap;
  header.dep_tech_hash = tech_hash;
  header.dep_lib_hash = lib_hash;
  header.chunk_count = static_cast<uint32_t>(chunks.size());

  PendingFile pending(path);
  std::ofstream output(pending.path(), std::ios::binary | std::ios::trunc);
  writeBytes(output, detail::bytes(header));
  detail::Fingerprint hash;
  std::vector<BinaryV3ChunkEntry> entries;
  entries.reserve(chunks.size());
  uint64_t offset = sizeof(header);
  const char padding[8]{};
  for (const auto& chunk : chunks) {
    auto entry = chunk.entry;
    const std::span<const char> raw{chunk.bytes};
    const auto compressed = codec == BinaryCodec::kNone ? std::vector<char>{} : detail::compress(codec, raw);
    const auto stored = codec == BinaryCodec::kNone ? raw : std::span<const char>{compressed};
    entry.codec = static_cast<uint8_t>(codec);
    entry.crc32 = detail::crc(stored);
    entry.file_offset = offset;
    entry.stored_bytes = stored.size();
    entry.raw_bytes = raw.size();
    writeBytes(output, stored);
    hash.update(stored);
    offset += stored.size();
    writeBytes(output, std::span{padding, detail::align8(offset) - offset});
    offset = detail::align8(offset);
    entries.push_back(entry);
  }
  header.toc_offset = offset;
  const auto toc = detail::bytes(std::span<const BinaryV3ChunkEntry>{entries});
  writeBytes(output, toc);
  hash.update(toc);
  const auto digest = hash.digest();
  header.self_hash_lo = digest.low64;
  header.self_hash_hi = digest.high64;
  header.header_crc32 = detail::crc(detail::bytes(header).first(offsetof(BinaryV3FileHeader, header_crc32)));
  output.seekp(0);
  writeBytes(output, detail::bytes(header));
  output.close();
  if (!output) throw std::runtime_error("failed to close Binary v3 archive");
  std::filesystem::rename(pending.path(), path);
  return header;
}

}  // namespace eccdb::binary_v3
