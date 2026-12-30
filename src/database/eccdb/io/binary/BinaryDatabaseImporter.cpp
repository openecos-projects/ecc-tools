// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "binary/BinaryDatabaseImporter.h"

#include "binary/BinaryArchive.h"
#include "binary/BinaryFormat.h"
#include "binary/BinaryPayload.h"
#include "binary/BinarySchema.h"
#include "database/DatabaseConfig.h"
#include "session/ChipSession.h"

namespace eccdb {
using namespace binary_detail;

void BinaryDatabaseImporter::restore(const BinaryFiles& files, ChipSession& session)
{
  restoreTech(files.technology, session.technology());
  restoreLibrary(files.library, session.library());
  restoreDesign(files.design, session.design());
}

std::unique_ptr<TechStore> BinaryDatabaseImporter::loadTech(const std::filesystem::path& path)
{
  auto store = std::make_unique<TechStore>();
  restoreTech(path, *store);
  return store;
}

std::unique_ptr<LibraryStore> BinaryDatabaseImporter::loadLibrary(const std::filesystem::path& path,
                                                                  const TechStore& technology)
{
  auto store = std::make_unique<LibraryStore>(technology.techRegistry());
  restoreLibrary(path, *store);
  return store;
}

std::unique_ptr<DesignStore> BinaryDatabaseImporter::loadDesign(const std::filesystem::path& path,
                                                               const TechStore& technology, const LibraryStore& library)
{
  auto store = std::make_unique<DesignStore>(technology.techRegistry(), library.libraryRegistry());
  restoreDesign(path, *store);
  return store;
}

void BinaryDatabaseImporter::restoreTech(const std::filesystem::path& path, TechStore& store)
{
  readBinaryFile(path, BinaryDatabaseKind::kTech, kTechSchemaVersion, [&](std::istream& input, const BinaryFileHeader& header) {
    BinaryInputArchive archive(input, header.payload_size);
    store.resetForBinaryLoad();
    readTechSnapshot(archive, store.techRegistry(), header.schema_version);
    store.bindBinaryLoadedRoot();
  });
}

void BinaryDatabaseImporter::restoreLibrary(const std::filesystem::path& path, LibraryStore& store)
{
  readBinaryFile(path, BinaryDatabaseKind::kLibrary, kLibrarySchemaVersion, [&](std::istream& input, const BinaryFileHeader& header) {
    BinaryInputArchive archive(input, header.payload_size);
    readLibrarySnapshot(archive, store, header.schema_version);
  });
}

void BinaryDatabaseImporter::restoreDesign(const std::filesystem::path& path, DesignStore& store)
{
  readBinaryFile(path, BinaryDatabaseKind::kDesign, kDesignSchemaVersion, [&](std::istream& input, const BinaryFileHeader& header) {
    BinaryInputArchive archive(input, header.payload_size);
    readDesign(archive, store);
  });
}

void BinaryDatabaseImporter::readDesign(BinaryInputArchive& archive, DesignStore& store)
{
  DesignEntityMode entity_mode{};
  archive(entity_mode);
  if (entity_mode != ActiveDesignEntitySchema::mode) {
    throw std::runtime_error("design binary entity mode does not match this build");
  }
  store.resetForBinaryLoad();
  SymbolTable::BulkData symbols;
  archive(symbols.bytes, symbols.ranges);
  store.designRegistry().symbols().importBulk(symbols.bytes, symbols.ranges);
  readRegistrySnapshot<DesignEntity>(store.designRegistry().registry(), archive, DesignBinaryComponents{});
  store.bindBinaryLoadedRoot();
  std::string version;
  archive(version);
  if (!version.empty()) store.globalStorage().setDefVersion(std::move(version));
}

}  // namespace eccdb
