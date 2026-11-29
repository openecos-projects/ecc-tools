// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <filesystem>
#include <fstream>
#include <vector>

#include "binary/v3/BinaryV3Writer.h"

namespace eccdb::binary_v3 {

enum class BinaryLoadMask { kGlobalOnly, kNetlistOnly, kViewerFirstFrame, kFull };

class BinaryV3Reader
{
 public:
  // Opens and validates only the header and TOC. Individual payloads are
  // validated when read. A full load additionally verifies the file hash.
  explicit BinaryV3Reader(const std::filesystem::path& path);

  [[nodiscard]] const BinaryV3FileHeader& header() const noexcept { return _header; }
  [[nodiscard]] std::span<const BinaryV3ChunkEntry> entries() const noexcept { return _entries; }
  [[nodiscard]] const BinaryV3ChunkEntry* find(BinaryV3ChunkType type) const noexcept;
  [[nodiscard]] std::vector<BinaryV3Chunk> load(BinaryLoadMask mask = BinaryLoadMask::kFull);
  [[nodiscard]] BinaryV3Chunk read(BinaryV3ChunkType type);

 private:
  [[nodiscard]] std::vector<char> readStored(const BinaryV3ChunkEntry& entry);

  std::ifstream _input;
  BinaryV3FileHeader _header{};
  std::vector<BinaryV3ChunkEntry> _entries;
};

}  // namespace eccdb::binary_v3
