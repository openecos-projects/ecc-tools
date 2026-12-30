// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/BinaryV3Archive.h"

#include <algorithm>
#include <optional>

#include "binary/BinaryDatabaseImporter.h"
#include "binary/BinaryPayload.h"
#include "binary/BinarySchema.h"
#include "binary/v3/ArchiveSection.h"
#include "binary/v3/Projection.h"
#include "design/floorplan/model/DefFloorplanComponents.h"

namespace eccdb::binary_v3 {
namespace {

using namespace binary_detail;
using namespace detail;
using enum BinaryV3ChunkType;

using FloorplanComponents = BinaryTypeList<DesignRow, DesignTrackGrid, DesignGCellGrid, DesignRegion, DesignGroup,
                                           DesignBlockage, DesignFill, DefFloorplanExtensions, DesignObjectProperties>;
using InstanceComponents = BinaryTypeList<DesignInstance, DesignInstanceTerms>;
using NetlistComponents = BinaryTypeList<DesignInstanceTerm, DesignBlockTerm, DesignBlockTermAntenna, DesignBlockPin,
                                         DesignNet, DesignNetInstanceTerms, DesignNetBlockTerms, DesignSpecialNet,
                                         DesignNetOptions, DesignNetAliases, DesignSpecialNetWildcard>;
using OtherComponents = BinaryTypeList<DesignRoot, DesignInfo, DesignDieArea, DesignCoreArea, DesignNetGeometry, DesignVia,
                                       DesignNonDefaultRule, DesignNetRouteGuides, DesignNetTrackAssignments>;
using PinAccessComponents = BinaryTypeList<DesignPinAccessCatalog, DesignInstancePinAccessGroupIndex,
                                          DesignInstancePreferredPinAccess, DesignBlockPinAccessGroups>;

std::string components(const DesignRegistry::registry_type& registry, auto list)
{
  return encodeSection([&](BinaryOutputArchive& archive) { writeRegistrySnapshot<DesignEntity, false>(registry, archive, list); });
}

template <typename Loader, typename... Components>
void restoreComponents(Loader& loader, BinaryInputArchive& archive, BinaryTypeList<Components...>)
{
  (loader.template get<Components>(archive), ...);
}

const BinaryV3Chunk& required(std::span<const BinaryV3Chunk> chunks, BinaryV3ChunkType type)
{
  const auto it = std::find_if(chunks.begin(), chunks.end(), [=](const auto& chunk) {
    return chunk.entry.chunk_type == static_cast<uint32_t>(type);
  });
  if (it == chunks.end()) throw std::runtime_error("missing Binary v3 archive chunk " + std::to_string(static_cast<uint32_t>(type)));
  return *it;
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

uint32_t techSnapshotVersion(uint16_t chunk_minor)
{
  switch (chunk_minor) {
    case kTechRulesViaValuesMinor: return binary_detail::kTechSchemaVersion;
    default: throw std::runtime_error("unsupported Binary v3 Tech rules chunk revision");
  }
}

uint32_t librarySnapshotVersion(uint16_t chunk_minor)
{
  switch (chunk_minor) {
    case kLibMastersOwnerValuesMinor: return binary_detail::kLibrarySchemaVersion;
    default: throw std::runtime_error("unsupported Binary v3 Library masters chunk revision");
  }
}

BinaryV3FileHeader BinaryV3Archive::save(const std::filesystem::path& path, const ChipSession& session,
                                       BinaryDomainKind domain, BinaryWriteOptions options)
{
  uint64_t tech_hash = 0;
  uint64_t library_hash = 0;
  const auto chunks = encodeBundle(session, domain, tech_hash, library_hash);
  return BinaryV3Writer::write(path, domain, chunks, options, tech_hash, library_hash);
}

std::vector<BinaryV3Chunk> BinaryV3Archive::encodeBundle(const ChipSession& session, BinaryDomainKind domain,
                                                        uint64_t& tech_hash, uint64_t& library_hash)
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
    auto tech_chunk = opaque(kTechRulesOpaque, raw(tech));
    tech_chunk.entry.schema_minor = kTechRulesViaValuesMinor;
    chunks.push_back(std::move(tech_chunk));
  }
  LibraryIndices library_indices;
  if (lib_in_file || design_in_file) {
    library_indices = encodeLibrary(lib_in_file ? &chunks : nullptr, session.library(), session.technology(), symbols, raw(library));
  }

  if (design_in_file) {
    const auto& reg = design.designRegistry().registry();
    DesignIndices indices;
    auto instances_chunk = encodeInstances(design, library_indices, indices.instances, symbols,
                                            raw(components(reg, InstanceComponents{})));
    instances_chunk.entry.schema_minor = kInstancesOwnerValuesMinor;
    chunks.push_back(std::move(instances_chunk));
    auto netlist_chunk = encodeNetlist(design, session.hierarchy(), library_indices, indices, symbols,
                                       raw(components(reg, NetlistComponents{})));
    netlist_chunk.entry.schema_minor = kNetlistTermFlagsMinor;
    chunks.push_back(std::move(netlist_chunk));
    chunks.push_back(encodeRouting(design, indices));
    const auto floorplan_archive = encodeSection([&](BinaryOutputArchive& archive) {
      writeRegistrySnapshot<DesignEntity, false>(reg, archive, FloorplanComponents{});
    });
    auto floorplan_chunk = encodeFloorplan(design, library_indices, indices, symbols, raw(floorplan_archive));
    floorplan_chunk.entry.schema_minor = kFloorplanUnifiedFillsMinor;
    chunks.push_back(std::move(floorplan_chunk));
    const auto geometry = encodeSection([&](BinaryOutputArchive& archive) {
      writeRegistrySnapshot<DesignEntity>(reg, archive, OtherComponents{});
    });
    auto geometry_chunk = encodeGeometry(design, raw(geometry));
    geometry_chunk.entry.schema_minor = kGeometryNetValuesMinor;
    chunks.push_back(std::move(geometry_chunk));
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
      global.version_sym = symbol(symbols, global_storage.defVersion());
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
    ChunkBuilder builder(sizeof(global));
    auto global_chunk = builder.finish(kDesignGlobalPod, sizeof(global), global);
    global_chunk.entry.schema_minor = 1;
    chunks.push_back(std::move(global_chunk));
    encodePacks(chunks, session);
  }
  chunks.insert(chunks.begin(), encodeSymbols(symbols, design_symbol_count));
  tech_hash = domain == BinaryDomainKind::kTech ? 0 : dependencyHash(raw(tech));
  library_hash = design_in_file ? dependencyHash(raw(library)) : 0;
  return chunks;
}

std::unique_ptr<ChipSession> BinaryV3Archive::clone(const ChipSession& source)
{
  const auto freeze = source.design().freezeReads();
  auto session = std::make_unique<ChipSession>();
  // Clone one domain at a time. Transactions do not need any read-only tables.
  const auto copy = [&](auto writer, const auto& store, auto restore) {
    const auto data = encode([&](std::ostream& output) { writer(output, store); });
    ArchiveInput input(raw(data));
    restore(input.archive);
    input.finish();
  };
  copy(writeTechPayload, source.technology(), [&](BinaryInputArchive& archive) {
    auto& tech = session->technology();
    tech.resetForBinaryLoad();
    readTechSnapshot(archive, tech.techRegistry(), kTechSchemaVersion);
    tech.bindBinaryLoadedRoot();
  });
  copy(writeLibraryPayload, source.library(), [&](BinaryInputArchive& archive) {
    readLibrarySnapshot(archive, session->library(), kLibrarySchemaVersion);
  });
  copy(writeDesignPayload, source.design(), [&](BinaryInputArchive& archive) {
    BinaryDatabaseImporter::readDesign(archive, session->design());
  });
  session->hierarchy() = source.hierarchy();
  std::vector<BinaryV3Chunk> packs;
  encodePacks(packs, source);
  for (const auto& pack : packs) restorePack(pack, *session);
  return session;
}

void BinaryV3Archive::restoreTech(ChipSession& session, const BinaryV3Chunk& chunk)
{
  auto& technology = session.technology();
  technology.resetForBinaryLoad();
  ArchiveInput input(chunk.bytes);
  readTechSnapshot(input.archive, technology.techRegistry(), techSnapshotVersion(chunk.entry.schema_minor));
  input.finish();
  technology.bindBinaryLoadedRoot();
}

void BinaryV3Archive::restoreLibrary(ChipSession& session, const BinaryV3Chunk& chunk)
{
  ArchiveInput input(archiveSection<LibMastersHeader>(chunk));
  readLibrarySnapshot(input.archive, session.library(), librarySnapshotVersion(chunk.entry.schema_minor));
  input.finish();
}

void BinaryV3Archive::withTimingContext(BinaryV3Reader& reader, std::span<const BinaryV3Chunk> netlist,
                                         const std::function<void(DatabaseContext&)>& run)
{
  const auto& header = reader.header();
  if (header.domain_kind != static_cast<uint16_t>(BinaryDomainKind::kBundle)) {
    throw std::runtime_error("Binary v3 timing requires a self-contained bundle");
  }
  ChipSession session;
  {
    const auto tech = reader.read(kTechRulesOpaque);
    if (dependencyHash(tech.bytes) != header.dep_tech_hash) {
      throw std::runtime_error("Binary v3 timing technology fingerprint mismatch");
    }
    restoreTech(session, tech);
  }
  {
    const auto library = reader.read(kLibMastersPod);
    if (dependencyHash(archiveSection<LibMastersHeader>(library)) != header.dep_lib_hash) {
      throw std::runtime_error("Binary v3 timing library fingerprint mismatch");
    }
    restoreLibrary(session, library);
  }
  // The read-view rows are spatially ordered and pin rows are not adjacency
  // lists. Restore the original entities and ordered terminals for STA.
  restoreDesign(session, netlist, header, reader.read(kDesignGeometryPod), DesignScope::kTiming);
  run(session.context());
}

void BinaryV3Archive::restoreDesign(ChipSession& session, std::span<const BinaryV3Chunk> chunks,
                                   const BinaryV3FileHeader& header, const BinaryV3Chunk& geometry_chunk, DesignScope scope)
{
  if (bool(header.flags & kEntity64) != (sizeof(DesignEntity) == 8)) {
    throw std::runtime_error("Binary v3 design entity mode does not match this build");
  }
  auto& design = session.design();
  design.resetForBinaryLoad();
  decodeDesignSymbols(required(chunks, kSymbolTable), session.symbols());

  auto& reg = design.designRegistry().registry();
  entt::basic_snapshot_loader loader{reg};
  if (geometry_chunk.entry.schema_minor != kGeometryNetValuesMinor) {
    throw std::runtime_error("unsupported Binary v3 geometry chunk revision");
  }
  ArchiveInput geometry(archiveSection<GeometryHeader>(geometry_chunk));
  loader.template get<DesignEntity>(geometry.archive);
  restoreComponents(loader, geometry.archive, OtherComponents{});
  geometry.finish();
  const auto restore = [&](std::span<const char> data, auto list) {
    ArchiveInput input(data);
    restoreComponents(loader, input.archive, list);
    input.finish();
  };
  const auto& instances_chunk = required(chunks, kDesignInstancesPod);
  if (instances_chunk.entry.schema_minor != kInstancesOwnerValuesMinor) {
    throw std::runtime_error("unsupported Binary v3 instances chunk revision");
  }
  restore(archiveSection<InstanceTableHeader>(instances_chunk), InstanceComponents{});
  const auto& netlist = required(chunks, kDesignNetlistCsrPod);
  if (netlist.entry.schema_minor != kNetlistTermFlagsMinor) {
    throw std::runtime_error("unsupported Binary v3 netlist chunk revision");
  }
  restore(archiveSection<NetlistCsrHeader>(netlist), NetlistComponents{});
  if (scope == DesignScope::kFull) {
    restoreRouting(required(chunks, kDesignCompactRouting), netlist, design);
    const auto& floorplan = required(chunks, kDesignFloorplanPod);
    if (floorplan.entry.schema_minor != kFloorplanUnifiedFillsMinor) {
      throw std::runtime_error("unsupported Binary v3 floorplan chunk revision");
    }
    restore(archiveSection<FloorplanHeader>(floorplan), FloorplanComponents{});
    restore(required(chunks, kDesignPinAccessOpaque).bytes, PinAccessComponents{});
  }
  design.bindBinaryLoadedRoot();

  const auto& global_chunk = required(chunks, kDesignGlobalPod);
  // The 1.0 writer used a fixed version string even if the source did not provide one.
  if (global_chunk.entry.schema_minor >= 1) {
    const auto global = ChunkView(global_chunk.bytes).at<DesignGlobalPod>();
    if (global.version_sym != 0) {
      ChunkView symbols(required(chunks, kSymbolTable).bytes);
      const auto header = symbols.at<SymbolTableHeader>();
      const auto ranges = symbols.table<SymbolRange>(header.ranges);
      if (global.version_sym >= ranges.size()) throw std::runtime_error("invalid DEF version symbol");
      const auto& range = ranges[global.version_sym];
      const auto arena = symbols.slice(header.arena);
      if (range.offset > arena.size() || range.length > arena.size() - range.offset) {
        throw std::runtime_error("invalid DEF version symbol range");
      }
      design.globalStorage().setDefVersion(std::string(arena.data() + range.offset, range.length));
    }
  }

  if (scope == DesignScope::kTiming) return;
  auto& hierarchy = session.hierarchy();
  ArchiveInput hier(required(chunks, kDesignHierOpaque).bytes);
  std::optional<uint64_t> top;
  hier.archive(hierarchy._modules, top);
  if (top) {
    if (*top >= hierarchy._modules.size()) throw std::runtime_error("invalid Binary v3 hierarchy root");
    hierarchy._top = static_cast<DesignModuleId>(*top);
  }
  hier.finish();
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
  const auto chunks = reader.load(BinaryLoadMask::kNativeDesign);
  auto session = std::make_unique<ChipSession>();

  const auto dependency = [](const auto& path, BinaryDomainKind expected) {
    BinaryV3Reader reader(path);
    if (reader.header().domain_kind != static_cast<uint16_t>(expected)) {
      throw std::runtime_error("wrong Binary v3 dependency domain kind");
    }
    return std::pair{reader.header(), reader.load()};
  };

  if (domain == BinaryDomainKind::kTech) {
    restoreTech(*session, required(chunks, kTechRulesOpaque));
    return session;
  }
  // A bundle owns its Tech and Library. Only external files need pairing.
  if (domain == BinaryDomainKind::kBundle) {
    restoreTech(*session, required(chunks, kTechRulesOpaque));
    restoreLibrary(*session, required(chunks, kLibMastersPod));
    restoreDesign(*session, chunks, reader.header(), required(chunks, kDesignGeometryPod), DesignScope::kFull);
    return session;
  }

  const auto tech_file = dependency(dependencies.tech, BinaryDomainKind::kTech);
  const auto& tech = required(tech_file.second, kTechRulesOpaque);
  if (reader.header().dep_tech_hash != dependencyHash(tech.bytes)) {
    throw std::runtime_error("Binary v3 Tech dependency fingerprint mismatch");
  }
  restoreTech(*session, tech);
  if (domain == BinaryDomainKind::kLib) {
    restoreLibrary(*session, required(chunks, kLibMastersPod));
    return session;
  }

  const auto [library_header, library_chunks] = dependency(dependencies.library, BinaryDomainKind::kLib);
  const auto& library = required(library_chunks, kLibMastersPod);
  if (library_header.dep_tech_hash != reader.header().dep_tech_hash
      || reader.header().dep_lib_hash != dependencyHash(archiveSection<LibMastersHeader>(library))) {
    throw std::runtime_error("Binary v3 Library dependency fingerprint mismatch");
  }
  restoreLibrary(*session, library);
  restoreDesign(*session, chunks, reader.header(), required(chunks, kDesignGeometryPod), DesignScope::kFull);
  return session;
}

}  // namespace eccdb::binary_v3
