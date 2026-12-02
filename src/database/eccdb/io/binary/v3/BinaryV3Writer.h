// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <filesystem>
#include <span>
#include <vector>

#include "binary/v3/BinaryV3Schema.h"

namespace eccdb::binary_v3 {

struct BinaryWriteOptions
{
  BinaryCodec codec = BinaryCodec::kZstd;
  bool include_render = true;
  bool include_overview = true;
  uint32_t compression_threads = 0;  // Auto uses up to eight hardware threads.
};

struct BinaryV3Chunk
{
  BinaryV3ChunkEntry entry;
  std::vector<char> bytes;
};

class BinaryV3Writer
{
 public:
  [[nodiscard]] static BinaryCodec availableCodec(BinaryCodec requested);
  // Takes raw chunks in file order. All chunks use the chosen codec.
  static BinaryV3FileHeader write(const std::filesystem::path& path, BinaryDomainKind domain,
                                  std::span<const BinaryV3Chunk> chunks, BinaryWriteOptions options = {},
                                  uint64_t tech_hash = 0, uint64_t lib_hash = 0);
};

}  // namespace eccdb::binary_v3
