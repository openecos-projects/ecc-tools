// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <optional>
#include <stdexcept>
#include <unordered_set>

#include "DataManager.hpp"
#include "Lib.hh"
#include "LibParserCpp.hh"
#include "STAInterface.hpp"
#include "SpefParser.hh"
#include "TimingColumns.h"
#include "adapters/common/NativeStageMutex.h"
#include "adapters/common/ParallelLibertyLoader.h"
#include "adapters/ista/STAInterfaceEccdb.h"
#include "geometry/PhysicalDesignService.h"
#include "session/ChipSession.h"

namespace eccdb {

namespace {

bool hasPropagatedClock(const ista::Database& timing)
{
  const auto& sdc = timing.sdc();
  if (std::ranges::any_of(sdc.get_clock_map(), [](const auto& entry) { return entry.second.get_is_propagated(); }))
    return true;
  for (const auto& [pin, constraints] : sdc.clockPinConstraints()) {
    if (std::ranges::any_of(constraints, [](const auto& entry) { return entry.second.propagated.value_or(false); }))
      return true;
  }
  return false;
}

}  // namespace

struct PlaceSession::LibertyInputs
{
  explicit LibertyInputs(const std::vector<std::string>& paths) : owners(adapters::loadLibertyLibrariesParallel(paths))
  {
    libraries.reserve(owners.size());
    for (const auto& library : owners) {
      libraries.push_back(library.get());
    }
  }

  std::vector<std::unique_ptr<idb::LibLibrary>> owners;
  std::vector<idb::LibLibrary*> libraries;
  std::optional<ista::Network> network;
  std::optional<ista::LibertyLibrary> linked_liberty;
  std::optional<ista::Parasitics> parasitics;
};

std::shared_ptr<PlaceTable> PlaceSession::refreshTiming(const std::string& mode)
{
  std::lock_guard lock(_mutex);
  return refreshTimingLocked(mode);
}

std::shared_ptr<PlaceTable> PlaceSession::refreshTimingLocked(const std::string& mode)
{
  if (mode != "full_rebuild" && mode != "incremental_sizing")
    throw std::invalid_argument("unknown placement timing refresh mode");
  std::lock_guard sta_lock(adapters::nativeStageMutex());
  const auto guard = _db->context().freezeReads();
  const auto revision = _db->context().revision();
  if (mode == "incremental_sizing" && _timing && _timing_revision == revision)
    return _timing;
  const bool reuse_network = mode == "incremental_sizing" && _liberty && _liberty->network && !_topology_dirty.load()
                             && _sizing_revision == revision && _sizing_base_revision == _timing_revision;
  if (_options.liberty_paths.empty())
    throw std::invalid_argument("placement timing requires Liberty files");
  auto geometry = physicalTableLocked();
  if (STAI.isInitialized())
    throw std::runtime_error("another STA session is active");
  if (!_liberty)
    _liberty = std::make_shared<LibertyInputs>(_options.liberty_paths);
  spef::SpefReader spef;
  if (!reuse_network && !_options.spef_path.empty()) {
    if (!spef.read(_options.spef_path))
      throw std::runtime_error("cannot parse SPEF file " + _options.spef_path);
    spef.expandName();
  }
  struct ResetSta
  {
    ~ResetSta()
    {
      STAI.abortSTA();
      adapters::bindStaSource(STAI, nullptr);
    }
  } reset;
  adapters::bindStaSource(STAI, &_db->context(),
                          {.liberty_libraries = _liberty->libraries,
                           .spef_reader = reuse_network || _options.spef_path.empty() ? nullptr : &spef,
                           .sdc_path = _options.sdc_path,
                           .spef_path = _options.spef_path,
                           .hierarchy_verilog = _options.hierarchy_verilog});
  if (reuse_network) {
    STAI.setDatabaseWrapper([&](const ista::NativeTimingInputs&) {
      auto& timing = STADM.getDatabase();
      timing.network() = std::move(*_liberty->network);
      timing.liberty() = std::move(*_liberty->linked_liberty);
      timing.parasitics() = std::move(*_liberty->parasitics);
      _liberty->network.reset();
      _liberty->linked_liberty.reset();
      _liberty->parasitics.reset();

      const PhysicalDesignService physical(_db->context());
      std::unordered_set<uint64_t> changed;
      for (auto id : _sizing_instances)
        changed.insert(id.packed());
      for (auto& [name, inst] : timing.network().instances()) {
        if (!changed.contains(inst.get_instance_id()))
          continue;
        adapters::refreshSizedStaInstance(physical, timing.network(), inst);
      }
    });
  }
  std::map<std::string, std::any> config{
      {"-thread_number", _options.threads}, {"-output_timing_reports", 0}, {"-output_timing_features", 0}};
  if (!_options.work_dir.empty())
    config["-temp_directory_path"] = _options.work_dir;
  if (!STAI.initSTA(std::move(config)))
    throw std::runtime_error("placement STA initialization failed");
  if (_options.timing_model_only)
    STAI.prepareTimingModel();
  else
    STAI.runSTA();
  const auto snapshot = _options.timing_model_only ? STAI.exportTimingModel() : STAI.exportTimingData();
  auto next = std::make_shared<PlaceTable>();
  next->scalars["timing_preparation_mode"] = _options.timing_model_only ? "model_only" : "complete";
  buildBaseTiming(*next, *geometry, PhysicalDesignService(_db->context()), snapshot, _options);
  buildHoldColumns(*next, *geometry, snapshot);
  buildSparseColumns(*next, *geometry, snapshot);
  auto& timing = STADM.getDatabase();
  next->scalars["has_propagated_clock"] = static_cast<int32_t>(hasPropagatedClock(timing));
  _liberty->network.emplace(std::move(timing.network()));
  _liberty->linked_liberty.emplace(std::move(timing.liberty()));
  _liberty->parasitics.emplace(std::move(timing.parasitics()));
  _topology_dirty.store(false);
  _timing_revision = revision;
  _sizing_instances.clear();
  _sizing_base_revision = revision;
  _sizing_revision = revision;
  next->scalars["timing_refresh_mode"] = reuse_network ? "incremental_sizing" : "full_rebuild";
  _timing = std::move(next);
  return _timing;
}

}  // namespace eccdb
