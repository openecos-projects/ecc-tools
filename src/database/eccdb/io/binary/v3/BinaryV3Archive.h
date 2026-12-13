// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <memory>

#include "binary/v3/BinaryV3Reader.h"
#include "session/ChipSession.h"

namespace eccdb::binary_v3 {

struct BinaryDependencies
{
  std::filesystem::path tech;
  std::filesystem::path library;
};

[[nodiscard]] uint32_t techSnapshotVersion(uint16_t chunk_minor);
[[nodiscard]] uint32_t librarySnapshotVersion(uint16_t chunk_minor);

class BinaryV3Archive
{
 public:
  static BinaryV3FileHeader save(const std::filesystem::path& path, const ChipSession& session,
                                 BinaryDomainKind domain = BinaryDomainKind::kBundle,
                                 BinaryWriteOptions options = {});
  // A standalone Library requires Tech, and a standalone Design requires
  // both Tech and Library. Dependencies are validated before restoring Design.
  [[nodiscard]] static std::unique_ptr<ChipSession> load(const std::filesystem::path& path,
                                                          const BinaryDependencies& dependencies = {});

  [[nodiscard]] static std::unique_ptr<ChipSession> load(BinaryV3Reader& reader,
                                                          const BinaryDependencies& dependencies = {});
  [[nodiscard]] static std::unique_ptr<ChipSession> clone(const ChipSession& session);

 private:
  static std::vector<BinaryV3Chunk> encodeBundle(const ChipSession& session, BinaryDomainKind domain,
                                                  uint64_t& tech_hash, uint64_t& library_hash);
  static void restoreTech(ChipSession& session, const BinaryV3Chunk& chunk);
  static void restoreLibrary(ChipSession& session, const BinaryV3Chunk& chunk);
  static void restoreDesign(ChipSession& session, std::span<const BinaryV3Chunk> chunks,
                            const BinaryV3FileHeader& header);
};

}  // namespace eccdb::binary_v3
