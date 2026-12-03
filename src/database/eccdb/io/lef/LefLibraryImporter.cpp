// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "lef/LefLibraryImporter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "lef/detail/LefLibraryImportState.h"

namespace eccdb {

namespace {

using namespace LefDefParser;
using namespace lef_detail::library_import;

LibrarySiteClass siteClass(const char* value)
{
  const auto type = upper(requiredText(value, "SITE CLASS"));
  if (type == "CORE") {
    return LibrarySiteClass::kCore;
  }
  if (type == "PAD") {
    return LibrarySiteClass::kPad;
  }
  if (type == "VIRTUAL") {
    return LibrarySiteClass::kVirtual;
  }
  if (type == "CORNER") {
    return LibrarySiteClass::kCorner;
  }
  throw std::runtime_error("unsupported LEF SITE CLASS: " + type);
}

LibraryCellMasterType masterType(const char* value)
{
  static const auto types = [] {
    constexpr std::pair<std::string_view, LibraryCellMasterType> entries[]{
        {"COVER", LibraryCellMasterType::kCover},
        {"COVER BUMP", LibraryCellMasterType::kCoverBump},
        {"RING", LibraryCellMasterType::kRing},
        {"BLOCK", LibraryCellMasterType::kBlock},
        {"BLOCK BLACKBOX", LibraryCellMasterType::kBlockBlackbox},
        {"BLOCK SOFT", LibraryCellMasterType::kBlockSoft},
        {"PAD", LibraryCellMasterType::kPad},
        {"PAD INPUT", LibraryCellMasterType::kPadInput},
        {"PAD OUTPUT", LibraryCellMasterType::kPadOutput},
        {"PAD INOUT", LibraryCellMasterType::kPadInOut},
        {"PAD POWER", LibraryCellMasterType::kPadPower},
        {"PAD SPACER", LibraryCellMasterType::kPadSpacer},
        {"PAD AREAIO", LibraryCellMasterType::kPadAreaIo},
        {"CORE", LibraryCellMasterType::kCore},
        {"CORE FEEDTHRU", LibraryCellMasterType::kCoreFeedThru},
        {"CORE TIEHIGH", LibraryCellMasterType::kCoreTieHigh},
        {"CORE TIELOW", LibraryCellMasterType::kCoreTieLow},
        {"CORE SPACER", LibraryCellMasterType::kCoreSpacer},
        {"CORE ANTENNACELL", LibraryCellMasterType::kCoreAntennaCell},
        {"CORE WELLTAP", LibraryCellMasterType::kCoreWelltap},
        {"ENDCAP", LibraryCellMasterType::kEndcap},
        {"ENDCAP PRE", LibraryCellMasterType::kEndcapPre},
        {"ENDCAP POST", LibraryCellMasterType::kEndcapPost},
        {"ENDCAP TOPLEFT", LibraryCellMasterType::kEndcapTopLeft},
        {"ENDCAP TOPRIGHT", LibraryCellMasterType::kEndcapTopRight},
        {"ENDCAP BOTTOMLEFT", LibraryCellMasterType::kEndcapBottomLeft},
        {"ENDCAP BOTTOMRIGHT", LibraryCellMasterType::kEndcapBottomRight},
    };
    entt::dense_map<std::string_view, LibraryCellMasterType> result;
    result.reserve(std::size(entries));
    for (const auto& [name, type] : entries) {
      result.emplace(name, type);
    }
    return result;
  }();
  const auto type = upper(requiredText(value, "MACRO CLASS"));
  const auto found = types.find(type);
  if (found == types.end()) {
    throw std::runtime_error("unsupported LEF MACRO CLASS: " + type);
  }
  return found->second;
}

int32_t technologyUnits(const TechStore& technology)
{
  if (!technology.globalStorage().hasUnits()) {
    throw std::runtime_error("Library LEF import requires Tech DATABASE MICRONS units");
  }
  const auto& units = technology.globalStorage().getUnits();
  if ((units.flags & TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron) == 0u || units.database_units_per_micron <= 0) {
    throw std::runtime_error("Library LEF import requires Tech DATABASE MICRONS units");
  }
  return units.database_units_per_micron;
}

int32_t toDbu(double value, int32_t units, const char* field)
{
  const double scaled = value * static_cast<double>(units);
  if (!std::isfinite(value) || !std::isfinite(scaled) || scaled < static_cast<double>(std::numeric_limits<int32_t>::min())
      || scaled > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int32 DBU range");
  }
  return static_cast<int32_t>(std::llround(scaled));
}

int64_t toDbu64(double value, int32_t units, const char* field)
{
  const long double scaled = static_cast<long double>(value) * static_cast<long double>(units);
  if (!std::isfinite(value) || !std::isfinite(scaled) || scaled < static_cast<long double>(std::numeric_limits<int64_t>::min())
      || scaled > static_cast<long double>(std::numeric_limits<int64_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int64 DBU range");
  }
  return static_cast<int64_t>(std::llround(scaled));
}

uint32_t toUnsignedDbu(double value, int32_t units, const char* field)
{
  if (!std::isfinite(value) || value < 0.0) {
    throw std::runtime_error(std::string(field) + " must be non-negative");
  }
  const double scaled = value * static_cast<double>(units);
  if (!std::isfinite(scaled) || scaled > static_cast<double>(std::numeric_limits<uint32_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside uint32 DBU range");
  }
  return static_cast<uint32_t>(std::llround(scaled));
}

void ensureEmptyTarget(const LibraryStore& library)
{
  const auto* entities = library.libraryRegistry().registry().storage<LibraryEntity>();
  if (entities != nullptr && entities->free_list() != 0u) {
    throw std::logic_error("direct LEF library importer requires a new empty LibraryStore");
  }
  if (!library.geometryRegistry().registry().view<const GeometryShape>().empty()) {
    throw std::logic_error("direct LEF library importer requires an empty geometry registry");
  }
}

void rollbackImport(LibraryStore& library) noexcept
{
  auto& registry = library.libraryRegistry().registry();
  std::vector<LibraryEntity> entities;
  for (const auto [entity] : registry.storage<LibraryEntity>().each()) {
    entities.push_back(entity);
  }
  for (const auto entity : entities) {
    registry.destroy(entity);
  }
  auto& geometry_registry = library.geometryRegistry().registry();
  std::vector<GeometryShapeId> shapes;
  for (const auto entity : geometry_registry.view<const GeometryShape>()) {
    shapes.emplace_back(entity);
  }
  for (const auto shape : shapes) {
    static_cast<void>(library.geometryRegistry().destroy(shape));
  }
}

void bindTechnology(Staging& staging)
{
  staging.units = technologyUnits(staging.technology);
  const auto& registry = staging.technology.techRegistry().registry();
  const auto layers = registry.view<const TechLayerInfo>();
  staging.layers.reserve(staging.technology.layerSequence().size());
  for (const auto entity : layers) {
    staging.layers.emplace(layers.get<const TechLayerInfo>(entity).name, TechLayerId{entity});
  }
  const auto vias = registry.view<const TechViaMaster, const TechViaGeometry>();
  staging.vias.reserve(staging.technology.viaMasterStorage().viaMasters().size());
  for (const auto entity : vias) {
    if (!registry.all_of<TechNdrViaDefinition>(entity)) {
      staging.vias.emplace(vias.get<const TechViaMaster>(entity).name, TechViaMasterId{entity});
    }
  }
}

void writeSite(Staging& staging, const StagedSite& source)
{
  auto site = source.site;
  if (source.size) {
    site.width = toDbu(source.size->first, *staging.units, "SITE width");
    site.height = toDbu(source.size->second, *staging.units, "SITE height");
  }
  static_cast<void>(staging.library.siteStorage().createSiteTrusted(std::move(site)));
}

void writeMaster(Staging& staging, StagedMaster& source)
{
  // Create the master and its children in callback order.
  auto& storage = staging.library.cellMasterStorage();
  const auto id = storage.createCellMasterTrusted(LibraryCellMaster{.name = source.master.name});
  for (auto& child : source.children) {
    if (auto* term = std::get_if<StagedTerm>(&child)) {
      writeTerm(staging, id, *term);
    } else {
      writeObs(staging, id, std::get<StagedGeometry>(child));
    }
  }

  auto& master = source.master;
  const auto units = *staging.units;
  if (source.origin) {
    master.origin_x = toDbu64(source.origin->first, units, "MACRO ORIGIN x");
    master.origin_y = toDbu64(source.origin->second, units, "MACRO ORIGIN y");
  }
  if (source.size) {
    master.width = toUnsignedDbu(source.size->first, units, "MACRO width");
    master.height = toUnsignedDbu(source.size->second, units, "MACRO height");
  }
  if (source.site) {
    master.site = staging.library.siteStorage().findSite(*source.site);
  }
  storage.updateCellMasterTrusted(id, std::move(master));
}

void recordUnsupportedMacroFields(Staging& staging, const lefiMacro& source)
{
  recordDiagnostic(staging, "MACRO FOREIGN", static_cast<size_t>(source.numForeigns()));
  recordDiagnostic(staging, "MACRO PROPERTY", static_cast<size_t>(source.numProperties()));
  recordDiagnostic(staging, "MACRO SITE pattern", static_cast<size_t>(source.numSitePattern()));
  recordDiagnostic(staging, "MACRO GENERATOR/GENERATE", static_cast<size_t>(source.hasGenerator() + source.hasGenerate()));
  recordDiagnostic(staging, "MACRO POWER", static_cast<size_t>(source.hasPower()));
  recordDiagnostic(staging, "MACRO EEQ/LEQ", static_cast<size_t>(source.hasEEQ() + source.hasLEQ()));
  recordDiagnostic(staging, "MACRO SOURCE", static_cast<size_t>(source.hasSource()));
  recordDiagnostic(staging, "MACRO CLOCKTYPE", static_cast<size_t>(source.hasClockType()));
  recordDiagnostic(staging, "MACRO FUNCTION", static_cast<size_t>(source.isBuffer() + source.isInverter()));
  recordDiagnostic(staging, "MACRO FIXEDMASK", static_cast<size_t>(source.isFixedMask()));
}

bool sameSite(const StagedSite& lhs, const StagedSite& rhs)
{
  return lhs.site.site_class == rhs.site.site_class && lhs.site.symmetry_x == rhs.site.symmetry_x
         && lhs.site.symmetry_y == rhs.site.symmetry_y && lhs.site.symmetry_r90 == rhs.site.symmetry_r90 && lhs.size == rhs.size
         && !lhs.has_row_pattern && !rhs.has_row_pattern;
}

int siteCallback(lefrCallbackType_e type, lefiSite* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::site_callback_microseconds, [&](Staging& staging) {
    if (type != lefrSiteCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 SITE callback");
    }
    StagedSite target{.site = LibrarySite{.name = requiredText(source->name(), "SITE name")}};
    if (!staging.file_site_names.emplace(target.site.name).second) {
      throw std::runtime_error("duplicate LEF SITE name: " + target.site.name);
    }
    if (source->hasClass()) {
      target.site.site_class = siteClass(source->siteClass());
    }
    target.site.symmetry_x = source->hasXSymmetry();
    target.site.symmetry_y = source->hasYSymmetry();
    target.site.symmetry_r90 = source->has90Symmetry();
    if (source->hasSize()) {
      const auto width = source->sizeX();
      const auto height = source->sizeY();
      if (!std::isfinite(width) || !std::isfinite(height) || width < 0.0 || height < 0.0) {
        throw std::runtime_error("SITE SIZE must be non-negative");
      }
      target.size = std::pair{width, height};
    }
    target.has_row_pattern = source->numSites() != 0;
    recordDiagnostic(staging, "SITE ROWPATTERN", static_cast<size_t>(source->numSites()));
    const auto [found, inserted] = staging.site_indices.emplace(target.site.name, staging.sites.size());
    if (!inserted) {
      if (!sameSite(staging.sites[found->second], target)) {
        throw std::runtime_error("conflicting LEF SITE declarations: " + target.site.name);
      }
      return;
    }
    if (staging.units) {
      writeSite(staging, target);
    } else {
      staging.pending.emplace_back(staging.sites.size());
    }
    staging.sites.push_back(std::move(target));
  });
}

int macroBeginCallback(lefrCallbackType_e type, const char* name, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrMacroBeginCbkType || staging.current_master) {
      throw std::runtime_error("invalid SI2 MACRO begin callback");
    }
    const std::string master_name = requiredText(name, "MACRO name");
    if (!staging.master_names.emplace(master_name).second) {
      throw std::runtime_error("duplicate LEF MACRO name: " + master_name);
    }
    staging.current_master.emplace();
    staging.current_master->master.name = master_name;
  });
}

int macroCallback(lefrCallbackType_e type, lefiMacro* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrMacroCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 MACRO callback");
    }
    auto& target = currentMaster(staging);
    if (target.master.name != requiredName(source->name(), "MACRO name")) {
      throw std::runtime_error("SI2 MACRO callback name mismatch");
    }
    if (source->hasClass()) {
      target.master.type = masterType(source->macroClass());
      target.master.core_filler = target.master.type == LibraryCellMasterType::kCoreSpacer;
      target.master.pad_filler = target.master.type == LibraryCellMasterType::kPadSpacer;
    }
    target.master.symmetry_x = source->hasXSymmetry();
    target.master.symmetry_y = source->hasYSymmetry();
    target.master.symmetry_r90 = source->has90Symmetry();
    if (source->hasOrigin()) {
      target.origin = std::pair{source->originX(), source->originY()};
    }
    if (source->hasSize()) {
      target.size = std::pair{source->sizeX(), source->sizeY()};
    }
    if (source->hasSiteName()) {
      target.site = requiredText(source->siteName(), "MACRO SITE");
      if (!staging.site_indices.contains(*target.site)) {
        throw std::runtime_error("MACRO references an unknown SITE: " + *target.site);
      }
    }
    recordUnsupportedMacroFields(staging, *source);
  });
}

int macroEndCallback(lefrCallbackType_e type, const char* name, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrMacroEndCbkType) {
      throw std::runtime_error("invalid SI2 MACRO end callback");
    }
    auto& source = currentMaster(staging);
    if (source.master.name != requiredName(name, "MACRO END name")) {
      throw std::runtime_error("SI2 MACRO END name mismatch");
    }
    if (staging.units) {
      writeMaster(staging, source);
    } else {
      staging.pending.emplace_back(std::move(source));
    }
    staging.current_master.reset();
  });
}

int densityCallback(lefrCallbackType_e type, lefiDensity* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrDensityCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 MACRO DENSITY callback");
    }
    static_cast<void>(currentMaster(staging));
    recordDiagnostic(staging, "MACRO DENSITY");
  });
}

int timingCallback(lefrCallbackType_e type, lefiTiming* source, lefiUserData user_data) noexcept
{
  return timedCallback(user_data, &LefLibraryImportTiming::macro_callback_microseconds, [&](Staging& staging) {
    if (type != lefrTimingCbkType || source == nullptr) {
      throw std::runtime_error("invalid SI2 MACRO TIMING callback");
    }
    static_cast<void>(currentMaster(staging));
    recordDiagnostic(staging, "MACRO TIMING");
  });
}

std::vector<LefLibraryImportDiagnostic> buildDiagnostics(const Staging& staging)
{
  std::vector<LefLibraryImportDiagnostic> result;
  result.reserve(staging.diagnostics.size());
  for (const auto& [statement, count] : staging.diagnostics) {
    result.push_back(LefLibraryImportDiagnostic{.statement = statement, .occurrence_count = count});
  }
  std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) { return lhs.statement < rhs.statement; });
  return result;
}

}  // namespace

lef_detail::LibraryImport::LibraryImport(const TechStore& technology, LibraryStore& library, LefLibraryImportTiming& timing,
                                         bool technology_ready)
    : _state(new State{.technology = technology, .library = library, .timing = timing})
{
  ensureEmptyTarget(library);
  if (technology_ready) {
    bindTechnology(*_state);
  }
}

lef_detail::LibraryImport::~LibraryImport()
{
  if (_state->units && !_state->committed) {
    rollbackImport(_state->library);
  }
}

void lef_detail::LibraryImport::registerCallbacks()
{
  lefrSetSiteCbk(siteCallback);
  lefrSetMacroBeginCbk(macroBeginCallback);
  lefrSetMacroCbk(macroCallback);
  lefrSetMacroEndCbk(macroEndCallback);
  lefrSetPinCbk(pinCallback);
  lefrSetObstructionCbk(obstructionCallback);
  lefrSetDensityCbk(densityCallback);
  lefrSetTimingCbk(timingCallback);
}

void lef_detail::LibraryImport::readUnits(State& staging, double value)
{
  if (!std::isfinite(value) || value <= 0.0 || value > std::numeric_limits<int32_t>::max() || std::floor(value) != value) {
    throw std::runtime_error("LEF DATABASE MICRONS must be a positive integer");
  }
  const auto units = static_cast<int32_t>(value);
  if (staging.declared_units && *staging.declared_units != units) {
    throw std::runtime_error("conflicting LEF DATABASE MICRONS statements");
  }
  staging.declared_units = units;
}

void lef_detail::LibraryImport::finishFile()
{
  if (_state->current_master) {
    throw std::runtime_error("SI2 completed with an unterminated MACRO");
  }
  _state->file_site_names.clear();
}

std::vector<LefLibraryImportDiagnostic> lef_detail::LibraryImport::finish()
{
  auto& staging = *_state;
  const bool deferred = !staging.units;
  if (deferred) {
    bindTechnology(staging);
  }
  if (staging.declared_units && *staging.declared_units != *staging.units) {
    throw std::runtime_error("Library LEF DATABASE MICRONS conflicts with the Tech database");
  }
  if (deferred) {
    for (auto& entry : staging.pending) {
      if (const auto* site = std::get_if<size_t>(&entry)) {
        writeSite(staging, staging.sites[*site]);
      } else {
        writeMaster(staging, std::get<StagedMaster>(entry));
      }
    }
  }
  auto diagnostics = buildDiagnostics(staging);
  staging.committed = true;
  return diagnostics;
}

void LefLibraryImporter::import(const std::filesystem::path& file)
{
  const std::array files{file};
  import(std::span<const std::filesystem::path>(files));
}

void LefLibraryImporter::import(std::span<const std::filesystem::path> files)
{
  if (_used) {
    throw std::logic_error("direct LEF library importer is one-shot");
  }
  _used = true;
  if (files.empty()) {
    throw std::invalid_argument("direct LEF library importer requires at least one file");
  }
  _timing = {};
  lef_detail::LibraryImport library(_technology, _library, _timing, true);
  lef_detail::parseLefFiles(files, nullptr, &library, &_timing);
  _diagnostics = library.finish();
}

}  // namespace eccdb
