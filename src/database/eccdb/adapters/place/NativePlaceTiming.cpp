// SPDX-License-Identifier: MulanPSL-2.0
#include <optional>
#include <stdexcept>
#include <unordered_set>

#include "DataManager.hpp"
#include "Lib.hh"
#include "LibParserCpp.hh"
#include "STAInterface.hpp"
#include "SpefParser.hh"
#include "TimingColumns.h"
#include "adapters/ista/STAInterfaceEccdb.h"
#include "geometry/PhysicalDesignService.h"
#include "session/ChipSession.h"

namespace eccdb {

struct PlaceSession::LibertyInputs
{
  explicit LibertyInputs(const std::vector<std::string>& paths)
  {
    for (const auto& path : paths) {
      idb::LibertyReader reader(path.c_str());
      if (!reader.readLib() || !reader.linkLib())
        throw std::runtime_error("cannot parse Liberty file " + path);
      auto library = reader.takeLib();
      if (!library)
        throw std::runtime_error("Liberty parser returned no library for " + path);
      libraries.push_back(library.get());
      owners.push_back(std::move(library));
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
  const auto guard = _db->context().freezeReads();
  const auto revision = _db->context().revision();
  if (mode == "incremental_sizing" && _timing && _timing_revision == revision)
    return _timing;
  const bool reuse_network = mode == "incremental_sizing" && _liberty && _liberty->network && !_topology_dirty.load()
                             && _sizing_revision == revision && _sizing_base_revision == _timing_revision;
  if (_options.liberty_paths.empty())
    throw std::invalid_argument("placement timing requires Liberty files");
  auto geometry = physicalTableLocked();
  static std::mutex sta_mutex;
  std::lock_guard sta_lock(sta_mutex);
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
      std::unordered_set<uint32_t> changed;
      for (auto id : _sizing_instances)
        changed.insert(id.packed());
      for (auto& [name, inst] : timing.network().instances()) {
        if (!changed.contains(inst.get_instance_id()))
          continue;
        const DesignInstanceId id{static_cast<DesignEntity>(inst.get_instance_id())};
        const auto& current = physical.design().netlistStorage().instance(id);
        // Drop linked clock/check metadata before LinkNetwork binds the new
        // Liberty cell. The topology and named pin/net records stay in place.
        ista::Instance replacement;
        replacement.set_instance_id(inst.get_instance_id());
        replacement.set_instance_name(name);
        replacement.set_cell_name(physical.master(current.master).name);
        replacement.set_is_io_cell(inst.get_is_io_cell());
        for (const auto& pin_name : inst.get_pin_name_list()) {
          auto& pin = timing.network().pins().at(pin_name);
          const auto terminal = physical.findInstanceTerm(id, pin.get_pin_name());
          if (!terminal)
            continue;
          Rect bounds;
          bool found = false;
          if (physical.isPlaced(id))
            physical.forEachPlacedInstancePinGeometry(terminal, {.rectangle = [&](const auto& shape) {
                                                        bounds = found ? bounds.united(shape.rectangle) : shape.rectangle;
                                                        found = true;
                                                      }});
          pin.set_x(found ? (static_cast<double>(bounds.ll_x) + bounds.ur_x) / 2 : current.origin.x);
          pin.set_y(found ? (static_cast<double>(bounds.ll_y) + bounds.ur_y) / 2 : current.origin.y);
        }
        inst = std::move(replacement);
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
  buildBaseTiming(*next, *geometry, PhysicalDesignService(_db->context()), snapshot);
  buildHoldColumns(*next, *geometry, snapshot);
  buildSparseColumns(*next, *geometry, snapshot);
  auto& timing = STADM.getDatabase();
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
