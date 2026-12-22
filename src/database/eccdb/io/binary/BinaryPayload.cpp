// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "binary/BinaryPayload.h"

#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "binary/BinaryArchive.h"
#include "binary/BinarySchema.h"
#include "tech/TechStore.h"

namespace eccdb::binary_detail {
void readTechSnapshot(BinaryInputArchive& archive, TechRegistry& tech, uint32_t version)
{
  if (version != kTechSchemaVersion) throw std::runtime_error("unsupported technology snapshot version");
  readRegistrySnapshot<TechEntity>(tech.registry(), archive, TechBinaryComponents{});
}

void writeTechPayload(std::ostream& output, const TechStore& database)
{
  BinaryOutputArchive archive(output);
  writeRegistrySnapshot<TechEntity>(database.techRegistry().registry(), archive, TechBinaryComponents{});
  archive.flush();
}

void writeLibraryPayload(std::ostream& output, const LibraryStore& database)
{
  BinaryOutputArchive archive(output);
  writeLibrarySnapshot(archive, database);
  archive.flush();
}

void writeDesignPayload(std::ostream& output, const DesignStore& database)
{
  BinaryOutputArchive archive(output);
  auto entity_mode = ActiveDesignEntitySchema::mode;
  archive(entity_mode);
  const auto symbols = database.designRegistry().symbols().exportBulk();
  archive(symbols.bytes, symbols.ranges);
  const auto wires = database.routingStorage().wiresInNetOrder();
  std::vector<DesignEntity> wire_entities;
  wire_entities.reserve(wires.size());
  for (const auto id : wires) wire_entities.push_back(id.entity());
  writeRegistrySnapshot<DesignEntity>(database.designRegistry().registry(), archive, DesignBinaryComponents{}, wire_entities);
  archive(std::string(database.globalStorage().defVersion()));
  archive.flush();
}

}  // namespace eccdb::binary_detail
