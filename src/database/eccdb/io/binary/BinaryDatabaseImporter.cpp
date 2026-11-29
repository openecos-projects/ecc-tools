// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "binary/BinaryDatabaseImporter.h"

#include <array>

#include <stdexcept>
#include <utility>

#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "binary/BinaryArchive.h"
#include "binary/BinaryFormat.h"
#include "binary/BinarySchema.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

void migrateLegacyWires(DesignStore& design)
{
  auto& registry = design.designRegistry().registry();
  auto& geometry = design.geometryRegistry();
  auto& routing = design.routingStorage();
  const auto legacy = registry.view<const binary_detail::LegacyDesignWire>();
  for (const auto entity : legacy) {
    const auto& old = legacy.get<const binary_detail::LegacyDesignWire>(entity);
    DesignWire wire{.net = old.net,
                    .status = old.status,
                    .shield_net = design.designRegistry().symbols().intern(old.shield_net)};
    wire.order.reserve(old.shapes.size());
    for (const auto id : old.shapes) {
      const auto* shape = geometry.tryGet<const DesignRouteShape>(id);
      if (!geometry.contains(id) || shape == nullptr || shape->wire != DesignWireId{entity}) {
        throw std::runtime_error("invalid legacy Wire Shape relation");
      }
      const auto* attributes = geometry.tryGet<const DesignRouteShapeAttributes>(id);
      routing.appendShape(wire, *shape, attributes ? std::optional{*attributes} : std::nullopt);
      static_cast<void>(geometry.destroy(id));
    }
    if (old.next_source_path < wire.next_source_path) {
      throw std::runtime_error("invalid legacy Wire source-path counter");
    }
    wire.next_source_path = old.next_source_path;
    registry.emplace<DesignWire>(entity, std::move(wire));
  }
  registry.clear<binary_detail::LegacyDesignWire>();
  if (!geometry.registry().view<const DesignRouteShape>().empty()) {
    throw std::runtime_error("unowned legacy Wire Shape");
  }
}

}  // namespace

std::unique_ptr<TechStore> BinaryDatabaseImporter::loadTech(const std::filesystem::path& path)
{
  std::unique_ptr<TechStore> result;
  binary_detail::readBinaryFile(
      path, binary_detail::BinaryDatabaseKind::kTech, binary_detail::kTechSchemaVersion,
      [&result](std::istream& input, const binary_detail::BinaryFileHeader&) {
        binary_detail::BinaryInputArchive archive(input);
        result = std::make_unique<TechStore>();
        result->resetForBinaryLoad();
        binary_detail::readRegistrySnapshot<TechEntity>(result->techRegistry().registry(), archive, binary_detail::TechBinaryComponents{});
        binary_detail::readRegistrySnapshot<GeometryEntity>(result->geometryRegistry().registry(), archive,
                                                             binary_detail::DomainGeometryBinaryComponents{});
        result->bindBinaryLoadedRoot();
      });
  return result;
}

std::unique_ptr<LibraryStore> BinaryDatabaseImporter::loadLibrary(const std::filesystem::path& path,
                                                                     const TechStore& technology)
{
  std::unique_ptr<LibraryStore> result;
  binary_detail::readBinaryFile(
      path, binary_detail::BinaryDatabaseKind::kLibrary, binary_detail::kLibrarySchemaVersion,
      [&result, &technology](std::istream& input, const binary_detail::BinaryFileHeader&) {
        binary_detail::BinaryInputArchive archive(input);
        result = std::make_unique<LibraryStore>(technology.techRegistry());
        binary_detail::readRegistrySnapshot<LibraryEntity>(result->libraryRegistry().registry(), archive,
                                                           binary_detail::LibraryBinaryComponents{});
        binary_detail::readRegistrySnapshot<GeometryEntity>(result->geometryRegistry().registry(), archive,
                                                             binary_detail::LibraryGeometryBinaryComponents{});
        result->validateRestoredGeometry();
        result->masterTermStorage().rebuildNameIndexes();
      });
  return result;
}

std::unique_ptr<DesignStore> BinaryDatabaseImporter::loadDesign(const std::filesystem::path& path, const TechStore& technology,
                                                                   const LibraryStore& library)
{
  std::unique_ptr<DesignStore> result;
  constexpr std::array compatible_versions{binary_detail::kDesignSchemaVersionBeforeWildcards,
                                             binary_detail::kDesignSchemaVersionBeforeCompactWires};
  binary_detail::readBinaryFile(
      path, binary_detail::BinaryDatabaseKind::kDesign, binary_detail::kDesignSchemaVersion,
      [&result, &technology, &library](std::istream& input, const binary_detail::BinaryFileHeader& header) {
        binary_detail::BinaryInputArchive archive(input);
        DesignEntityMode entity_mode{};
        archive(entity_mode);
        if (entity_mode != ActiveDesignEntitySchema::mode) {
          throw std::runtime_error("design binary entity mode does not match this build");
        }
        result = std::make_unique<DesignStore>(technology.techRegistry(), library.libraryRegistry(),
                                               &technology.geometryRegistry());
        result->resetForBinaryLoad();
        auto& registry = result->designRegistry().registry();
        auto& geometry = result->geometryRegistry().registry();
        if (header.schema_version == binary_detail::kDesignSchemaVersion) {
          SymbolTable::BulkData symbols;
          archive(symbols.bytes, symbols.ranges);
          result->designRegistry().symbols().importBulk(symbols.bytes, symbols.ranges);
          binary_detail::readRegistrySnapshot<DesignEntity>(registry, archive, binary_detail::DesignBinaryComponents{});
          binary_detail::readRegistrySnapshot<GeometryEntity>(geometry, archive, binary_detail::DesignGeometryBinaryComponents{});
        } else {
          if (header.schema_version == binary_detail::kDesignSchemaVersionBeforeCompactWires) {
            binary_detail::readRegistrySnapshot<DesignEntity>(registry, archive, binary_detail::DesignBinaryComponentsV16{});
          } else {
            binary_detail::readRegistrySnapshot<DesignEntity>(registry, archive, binary_detail::DesignBinaryComponentsV15{});
          }
          binary_detail::readRegistrySnapshot<GeometryEntity>(geometry, archive, binary_detail::LegacyDesignGeometryBinaryComponents{});
          migrateLegacyWires(*result);
        }
        result->bindBinaryLoadedRoot();
      }, compatible_versions);
  return result;
}

}  // namespace eccdb
