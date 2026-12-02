// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/BinaryV3Archive.h"

#include <algorithm>

#include "binary/BinaryPayload.h"
#include "binary/BinarySchema.h"
#include "binary/v3/ArchiveSection.h"
#include "binary/v3/Projection.h"
#include "design/floorplan/model/DefFloorplanComponents.h"

namespace eccdb {

template <typename Archive, typename Definition>
  requires std::is_same_v<std::remove_cv_t<Definition>, DesignPropertyDefinition>
void binaryArchive(Archive& archive, Definition& value)
{
  archive(value.object_type, value.name, value.type);
  bool has_range = value.range.has_value();
  archive(has_range);
  if constexpr (!std::is_const_v<Definition>) {
    if (has_range) value.range.emplace();
  }
  if (has_range) archive(value.range->first, value.range->second);
  archive(value.number, value.text, value.name_map_string);
}

}  // namespace eccdb

namespace eccdb::binary_v3 {
namespace {

using namespace binary_detail;
using namespace detail;
using enum BinaryV3ChunkType;

using FloorplanComponents = BinaryTypeList<DesignRow, DesignTrackGrid, DesignGCellGrid, DesignRegion, DesignGroup,
                                          DesignBlockage, DesignFill, DefFloorplanExtensions, DesignObjectProperties>;
using InstanceComponents = BinaryTypeList<DesignInstance, DesignInstanceTerms>;
using NetlistComponents = BinaryTypeList<DesignInstanceTerm, DesignBlockTerm, DesignBlockTermAntenna, DesignBlockPin,
                                        DesignNet, DesignNetInstancePins, DesignNetIoPins, DesignSpecialNet,
                                        DesignNetOptions, DesignNetAliases, DesignSpecialNetWildcard>;
using OtherComponents = BinaryTypeList<DesignRoot, DesignInfo, DesignDieArea, DesignCoreArea, DesignNetGeometry, DesignVia,
                                      DesignNonDefaultRule, DesignNetRouteGuides, DesignNetTrackAssignments>;
using PinAccessComponents = BinaryTypeList<DesignPinAccessCatalog, DesignInstancePinAccessGroupIndex,
                                          DesignInstancePreferredPinAccess, DesignBlockPinAccessGroups>;
using CloneComponents = DesignBinaryComponentsWith<DesignWire, DesignSpecialNetWildcard, DefFloorplanExtensions, DesignObjectProperties>;

std::string components(const DesignRegistry::registry_type& registry, auto list)
{
  return encodeSection([&](BinaryOutputArchive& archive) { writeRegistrySnapshot<DesignEntity, false>(registry, archive, list); });
}

template <typename Loader, typename... Components>
void restoreComponents(Loader& loader, BinaryInputArchive& archive, BinaryTypeList<Components...>)
{
  (loader.template get<Components>(archive), ...);
}

const BinaryV3Chunk* findChunk(std::span<const BinaryV3Chunk> chunks, BinaryV3ChunkType type)
{
  const auto it = std::find_if(chunks.begin(), chunks.end(), [=](const auto& chunk) {
    return chunk.entry.chunk_type == static_cast<uint32_t>(type);
  });
  return it == chunks.end() ? nullptr : &*it;
}

const BinaryV3Chunk& required(std::span<const BinaryV3Chunk> chunks, BinaryV3ChunkType type)
{
  if (const auto* chunk = findChunk(chunks, type)) return *chunk;
  throw std::runtime_error("missing Binary v3 archive chunk " + std::to_string(static_cast<uint32_t>(type)));
}

template <typename Header>
std::span<const char> archiveSection(const BinaryV3Chunk& chunk)
{
  ChunkView view(chunk.bytes);
  return view.slice(view.at<Header>().archive);
}

BinaryV3Chunk opaque(BinaryV3ChunkType type, std::span<const char> body)
{
  ChunkBuilder builder;
  builder.append(body);
  return builder.finish(type, 0, kOptional);
}

uint64_t dependencyHash(std::span<const char> data)
{
  Fingerprint hash;
  hash.update(data);
  return hash.digest().low64;
}

[[nodiscard]] std::span<const char> raw(const std::string& data) { return {data.data(), data.size()}; }

}  // namespace

BinaryV3FileHeader BinaryV3Archive::save(const std::filesystem::path& path, const ChipSession& session,
                                       BinaryDomainKind domain, BinaryWriteOptions options)
{
  uint64_t tech_hash = 0;
  uint64_t library_hash = 0;
  const auto chunks = encodeBundle(session, domain, options, tech_hash, library_hash);
  return BinaryV3Writer::write(path, domain, chunks, options, tech_hash, library_hash);
}

std::vector<BinaryV3Chunk> BinaryV3Archive::encodeBundle(const ChipSession& session, BinaryDomainKind domain,
                                                       BinaryWriteOptions options, uint64_t& tech_hash, uint64_t& library_hash)
{
  if (domain < BinaryDomainKind::kTech || domain > BinaryDomainKind::kBundle) {
    throw std::invalid_argument("invalid Binary v3 archive domain");
  }
  const auto& design = session.design();
  const auto freeze = design.freezeReads();
  const bool tech_in_file = domain == BinaryDomainKind::kTech || domain == BinaryDomainKind::kBundle;
  const bool lib_in_file = domain == BinaryDomainKind::kLib || domain == BinaryDomainKind::kBundle;
  const bool design_in_file = domain == BinaryDomainKind::kDesign || domain == BinaryDomainKind::kBundle;
  auto tech = encode([&](std::ostream& output) { writeTechPayload(output, session.technology()); });
  auto library = domain == BinaryDomainKind::kTech ? std::string{} :
      encode([&](std::ostream& output) { writeLibraryPayload(output, session.library()); });

  SymbolTable symbols;
  uint32_t design_symbol_count = 0;
  if (design_in_file) {
    const auto source = session.symbols().exportBulk();
    symbols.importBulk(source.bytes, source.ranges);
    design_symbol_count = count32(source.ranges.size());
  }

  std::vector<BinaryV3Chunk> chunks;
  if (tech_in_file) {
    encodeTech(chunks, session.technology(), symbols);
    chunks.push_back(opaque(kTechRulesOpaque, raw(tech)));
  }
  LibraryIndices library_indices;
  if (lib_in_file || design_in_file) {
    library_indices = encodeLibrary(lib_in_file ? &chunks : nullptr, session.library(), session.technology(), symbols, raw(library));
  }

  if (design_in_file) {
    const auto& reg = design.designRegistry().registry();
    DesignIndices indices;
    chunks.push_back(encodeInstances(design, library_indices, indices.instances, symbols,
                                     raw(components(reg, InstanceComponents{}))));
    chunks.push_back(encodeNetlist(design, session.hierarchy(), library_indices, indices, symbols,
                                   raw(components(reg, NetlistComponents{}))));
    chunks.push_back(encodeRouting(design, indices));
    chunks.push_back(encodeFloorplan(design, library_indices, indices, symbols, raw(components(reg, FloorplanComponents{}))));
    const auto geometry = encodeSection([&](BinaryOutputArchive& archive) {
      writeRegistrySnapshot<DesignEntity>(reg, archive, OtherComponents{});
      writeRegistrySnapshot<GeometryEntity>(design.geometryRegistry().registry(), archive, DesignGeometryBinaryComponents{});
      if (!options.include_overview) archive(design.geometryOverview().baseTileSize());
    });
    chunks.push_back(encodeGeometry(design, raw(geometry)));
    chunks.push_back(opaque(kDesignPinAccessOpaque, raw(components(reg, PinAccessComponents{}))));
    const auto& hierarchy = session.hierarchy();
    chunks.push_back(opaque(kDesignHierOpaque, raw(encodeSection([&](BinaryOutputArchive& archive) {
      archive(hierarchy._modules);
      const std::optional<uint64_t> top = hierarchy._top;
      archive(top);
    }))));

    DesignGlobalPod global{};
    const auto& global_storage = design.globalStorage();
    if (global_storage.hasInfo()) {
      global.design_name_sym = symbol(symbols, global_storage.info().name);
      global.version_sym = symbol(symbols, "5.8");
      global.dbu_per_micron = global_storage.info().database_units_per_micron;
    }
    if (global_storage.hasDieArea()) global.die_bbox = rect(global_storage.dieBounds());
    const auto& floorplan = design.floorplanStorage();
    if (floorplan.hasCoreArea() || floorplan.rowCount() != 0) global.core_bbox = rect(floorplan.coreBounds());
    const auto grid = session.technology().globalStorage().tryGetManufacturingGrid();
    if (grid) global.mfg_grid = grid->value;
    global.instance_count = indices.instances.size();
    global.net_count = indices.nets.size();
    global.wire_count = indices.wires.size();
    if (options.include_render) chunks.push_back(encodeRender(design, indices, global));
    if (options.include_overview) {
      chunks.push_back(encodeOverview(design, global_storage.hasDieArea() ? global_storage.dieBounds() : Rect{}));
    }

    ChunkBuilder builder(sizeof(global));
    chunks.push_back(builder.finish(kDesignGlobalPod, sizeof(global), global));
    encodePacks(chunks, session);
  }
  chunks.insert(chunks.begin(), encodeSymbols(symbols, design_symbol_count));
  tech_hash = domain == BinaryDomainKind::kTech ? 0 : dependencyHash(raw(tech));
  library_hash = design_in_file ? dependencyHash(raw(library)) : 0;
  return chunks;
}

std::unique_ptr<ChipSession> BinaryV3Archive::clone(const ChipSession& source)
{
  const auto& source_design = source.design();
  const auto freeze = source_design.freezeReads();
  auto session = std::make_unique<ChipSession>();
  restoreTech(*session, raw(encode([&](std::ostream& output) { writeTechPayload(output, source.technology()); })));
  restoreLibrary(*session, raw(encode([&](std::ostream& output) { writeLibraryPayload(output, source.library()); })));
  const auto symbols = source.symbols().exportBulk();
  session->symbols().importBulk(symbols.bytes, symbols.ranges);

  auto& design = session->design();
  design.resetForBinaryLoad();
  const auto& source_registry = source_design.designRegistry().registry();
  auto& registry = design.designRegistry().registry();
  {
    // The internal schema includes compact wires and preserves EnTT pool order.
    const auto snapshot = encodeSection([&](BinaryOutputArchive& archive) {
      writeRegistrySnapshot<DesignEntity>(source_registry, archive, CloneComponents{});
      writeRegistrySnapshot<GeometryEntity>(source_design.geometryRegistry().registry(), archive, DesignGeometryBinaryComponents{});
    });
    ArchiveInput input(raw(snapshot));
    readRegistrySnapshot<DesignEntity>(registry, input.archive, CloneComponents{});
    readRegistrySnapshot<GeometryEntity>(design.geometryRegistry().registry(), input.archive, DesignGeometryBinaryComponents{});
    input.finish();
  }
  // The shared snapshot schema leaves flags to the v3 netlist projection.
  for (const auto [entity, term] : source_registry.view<const DesignInstanceTerm>().each()) {
    registry.get<DesignInstanceTerm>(entity).flags = term.flags;
  }
  design.bindBinaryLoadedRoot();

  session->hierarchy() = source.hierarchy();
  std::vector<BinaryV3Chunk> packs;
  encodePacks(packs, source);
  for (const auto& pack : packs) restorePack(pack, *session);

  const auto& source_overview = source_design.geometryOverview();
  auto& overview = design.geometryOverview();
  overview.setBaseTileSize(source_overview.baseTileSize());
  auto tiles = source_overview.exportTiles();
  const auto epoch = design.geometryStorage().geometryEpoch();
  for (auto& tile : tiles) tile.geometry_epoch = epoch;
  if (!tiles.empty() && !overview.seed(tiles, epoch)) throw std::runtime_error("invalid source overview cache");
  return session;
}

void BinaryV3Archive::restoreTech(ChipSession& session, std::span<const char> data)
{
  auto& technology = session.technology();
  technology.resetForBinaryLoad();
  ArchiveInput input(data);
  readRegistrySnapshot<TechEntity>(technology.techRegistry().registry(), input.archive, TechBinaryComponents{});
  readRegistrySnapshot<GeometryEntity>(technology.geometryRegistry().registry(), input.archive, DomainGeometryBinaryComponents{});
  input.finish();
  technology.bindBinaryLoadedRoot();
}

void BinaryV3Archive::restoreLibrary(ChipSession& session, std::span<const char> data)
{
  auto& library = session.library();
  ArchiveInput input(data);
  readRegistrySnapshot<LibraryEntity>(library.libraryRegistry().registry(), input.archive, LibraryBinaryComponents{});
  readRegistrySnapshot<GeometryEntity>(library.geometryRegistry().registry(), input.archive, LibraryGeometryBinaryComponents{});
  input.finish();
  library.validateRestoredGeometry();
  library.masterTermStorage().rebuildNameIndexes();
}

void BinaryV3Archive::restoreDesign(ChipSession& session, std::span<const BinaryV3Chunk> chunks,
                                   const BinaryV3FileHeader& header)
{
  if (bool(header.flags & kEntity64) != (sizeof(DesignEntity) == 8)) {
    throw std::runtime_error("Binary v3 design entity mode does not match this build");
  }
  auto& design = session.design();
  design.resetForBinaryLoad();
  decodeDesignSymbols(required(chunks, kSymbolTable), session.symbols());

  auto& reg = design.designRegistry().registry();
  entt::basic_snapshot_loader loader{reg};
  ArchiveInput geometry(archiveSection<GeometryHeader>(required(chunks, kDesignGeometryPod)));
  loader.template get<DesignEntity>(geometry.archive);
  restoreComponents(loader, geometry.archive, OtherComponents{});
  readRegistrySnapshot<GeometryEntity>(design.geometryRegistry().registry(), geometry.archive, DesignGeometryBinaryComponents{});
  if (geometry.remaining() != 0) {
    int64_t base_tile_size = 0;
    geometry.archive(base_tile_size);
    if (base_tile_size <= 0) throw std::runtime_error("invalid Binary v3 overview tile size");
    design.geometryOverview().setBaseTileSize(base_tile_size);
  }
  geometry.finish();
  const auto restore = [&](std::span<const char> data, auto list) {
    ArchiveInput input(data);
    restoreComponents(loader, input.archive, list);
    input.finish();
  };
  restore(archiveSection<InstanceTableHeader>(required(chunks, kDesignInstancesPod)), InstanceComponents{});
  const auto& netlist = required(chunks, kDesignNetlistCsrPod);
  restore(archiveSection<NetlistCsrHeader>(netlist), NetlistComponents{});
  restoreInstanceTermFlags(netlist, design);
  restoreRouting(required(chunks, kDesignCompactRouting), netlist, design);
  restore(archiveSection<FloorplanHeader>(required(chunks, kDesignFloorplanPod)), FloorplanComponents{});
  restore(required(chunks, kDesignPinAccessOpaque).bytes, PinAccessComponents{});
  design.bindBinaryLoadedRoot();

  auto& hierarchy = session.hierarchy();
  ArchiveInput hier(required(chunks, kDesignHierOpaque).bytes);
  std::optional<uint64_t> top;
  hier.archive(hierarchy._modules, top);
  if (top) {
    if (*top >= hierarchy._modules.size()) throw std::runtime_error("invalid Binary v3 hierarchy root");
    hierarchy._top = static_cast<DesignModuleId>(*top);
  }
  hier.finish();
  if (const auto* overview = findChunk(chunks, kOverviewTilesPod)) restoreOverview(*overview, design);
  for (const auto& chunk : chunks) restorePack(chunk, session);
}

std::unique_ptr<ChipSession> BinaryV3Archive::load(const std::filesystem::path& path, const BinaryDependencies& dependencies)
{
  BinaryV3Reader reader(path);
  return load(reader, dependencies);
}

std::unique_ptr<ChipSession> BinaryV3Archive::load(BinaryV3Reader& reader, const BinaryDependencies& dependencies)
{
  const auto domain = static_cast<BinaryDomainKind>(reader.header().domain_kind);
  const auto require = [&reader](std::initializer_list<BinaryV3ChunkType> types) {
    for (const auto type : types) {
      if (!reader.find(type)) {
        throw std::runtime_error("missing required Binary v3 domain chunk " + std::to_string(static_cast<uint32_t>(type)));
      }
    }
  };
  require({kSymbolTable});
  if (domain == BinaryDomainKind::kTech || domain == BinaryDomainKind::kBundle) {
    require({kTechLayersPod, kTechViasPod, kTechRulesOpaque});
  }
  if (domain == BinaryDomainKind::kLib || domain == BinaryDomainKind::kBundle) require({kLibSitesPod, kLibMastersPod});
  if (domain == BinaryDomainKind::kDesign || domain == BinaryDomainKind::kBundle) {
    require({kDesignGlobalPod, kDesignFloorplanPod, kDesignInstancesPod, kDesignNetlistCsrPod, kDesignCompactRouting,
             kDesignGeometryPod, kDesignPinAccessOpaque, kDesignHierOpaque});
  }
  const auto chunks = reader.load();
  auto session = std::make_unique<ChipSession>();

  const auto dependency = [](const auto& path, BinaryDomainKind expected) {
    BinaryV3Reader reader(path);
    if (reader.header().domain_kind != static_cast<uint16_t>(expected)) {
      throw std::runtime_error("wrong Binary v3 dependency domain kind");
    }
    return std::pair{reader.header(), reader.load()};
  };

  if (domain == BinaryDomainKind::kTech) {
    restoreTech(*session, required(chunks, kTechRulesOpaque).bytes);
    return session;
  }
  const auto [tech_header, tech_chunks] = domain == BinaryDomainKind::kBundle
      ? std::pair{BinaryV3FileHeader{}, std::vector<BinaryV3Chunk>{}}
      : dependency(dependencies.tech, BinaryDomainKind::kTech);
  const auto& tech = required(domain == BinaryDomainKind::kBundle ? chunks : tech_chunks, kTechRulesOpaque).bytes;
  if (reader.header().dep_tech_hash != dependencyHash(tech)) {
    throw std::runtime_error("Binary v3 Tech dependency fingerprint mismatch");
  }
  restoreTech(*session, tech);

  const auto [library_header, library_chunks] = domain == BinaryDomainKind::kDesign
      ? dependency(dependencies.library, BinaryDomainKind::kLib)
      : std::pair{BinaryV3FileHeader{}, std::vector<BinaryV3Chunk>{}};
  const auto library = archiveSection<LibMastersHeader>(
      required(domain == BinaryDomainKind::kDesign ? library_chunks : chunks, kLibMastersPod));
  if ((domain != BinaryDomainKind::kLib && reader.header().dep_lib_hash != dependencyHash(library))
      || (domain == BinaryDomainKind::kDesign && library_header.dep_tech_hash != reader.header().dep_tech_hash)) {
    throw std::runtime_error("Binary v3 Library dependency fingerprint mismatch");
  }
  restoreLibrary(*session, library);
  if (domain != BinaryDomainKind::kLib) restoreDesign(*session, chunks, reader.header());
  return session;
}

}  // namespace eccdb::binary_v3
