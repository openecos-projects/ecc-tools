// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#include <algorithm>
#include <array>
#include <boost/polygon/polygon.hpp>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "Config.hpp"
#include "Core.hpp"
#include "DataManager.hpp"
#include "Database.hpp"
#include "FPInterface.hpp"
#include "IOCellPlacer.hpp"
#include "IdbBlockages.h"
#include "IdbDesign.h"
#include "IdbHalo.h"
#include "IdbLayout.h"
#include "IdbObs.h"
#include "IdbPins.h"
#include "IdbTrackGrid.h"
#include "Instance.hpp"
#include "Logger.hpp"
#include "PGNetValidation.hpp"
#include "Track.hpp"
#include "Utility.hpp"
#include "idm.h"
#include "json.hpp"

namespace ifp {

namespace {

struct PGIOPinPlan
{
  std::string name;
  PGNetType type;
  std::vector<IOPort> ports;
};

inline std::set<std::string> nonPowerPadMasters(const Config& config)
{
  std::set<std::string> excluded;
  if (!hasIOCellDefinition(config)) {
    return excluded;
  }
  const nlohmann::json definition = resolveIOCellDefinitionJson(config);
  for (const auto* key : {"ring_cells", "filler_masters"}) {
    for (const auto& member : definition.value(key, nlohmann::json::array())) {
      excluded.insert(member.at("master").get<std::string>());
    }
  }
  if (definition.contains("corner")) {
    excluded.insert(definition.at("corner").at("master").get<std::string>());
  }
  if (definition.contains("bond_pads") && definition["bond_pads"].is_object() && definition["bond_pads"].contains("masters")
      && definition["bond_pads"]["masters"].is_object()) {
    for (const auto& [master_name, _] : definition["bond_pads"]["masters"].items()) {
      excluded.insert(master_name);
    }
  }
  return excluded;
}

template <typename IsPGPin>
std::vector<PGIOPinPlan> planPGIOPins(const Config& config, const Database& database, idb::IdbDesign& design, idb::IdbLayout& layout, IsPGPin&& is_pg_io_pin)
{
  if (config.io_placer_mode != IOPlacerMode::kIOCell || database.get_pg_net_list().empty()) {
    return {};
  }

  const auto excluded_masters = nonPowerPadMasters(config);
  using PadTerminals = std::map<std::pair<std::string, std::string>, const Instance*>;
  std::map<std::string, PadTerminals> pads_by_net;
  auto add_pad = [&](const std::string& net, const Instance& instance, const std::string& pin) {
    const auto master = database.get_cell_master_map().find(instance.get_master_name());
    if (!instance.get_placed() || instance.is_delete_instance() || instance.get_macro() || pin.empty() || instance.get_name().starts_with("IO_RING_")
        || instance.get_name().starts_with("IO_CORNER_") || instance.get_name().starts_with("IO_FILL_") || excluded_masters.contains(instance.get_master_name())
        || master == database.get_cell_master_map().end() || !master->second.get_pad() || master->second.get_pad_filler() || master->second.get_spacer()
        || master->second.get_corner()) {
      return;
    }
    pads_by_net[net].emplace(std::make_pair(instance.get_name(), pin), &instance);
  };

  for (const auto& instance : database.get_instance_list()) {
    if (!instance.get_io_cell_net_name().empty()) {
      add_pad(instance.get_io_cell_net_name(), instance, instance.get_io_cell_pin_name());
    }
  }
  using Terminal = std::pair<std::string, std::string>;
  std::map<std::string, std::set<Terminal>> explicit_pins;
  for (const auto& net : database.get_net_list()) {
    for (const auto& pin : net.get_net_pin_list()) {
      if (!pin.get_io() && net.get_pdn()) {
        explicit_pins[net.get_name()].emplace(pin.get_instance_name(), pin.get_pin_name());
      }
    }
  }

  std::vector<PGIOPinPlan> plans;
  std::set<std::string> names;
  for (const auto& net : database.get_pg_net_list()) {
    const auto& name = net.get_name();
    const auto& wildcards = net.get_instance_pin_name_list();
    for (const auto& [instance_name, pin] : net.get_instance_pins()) {
      const auto idx = database.get_instance_name_to_idx_map().find(instance_name);
      if (idx == database.get_instance_name_to_idx_map().end()) {
        continue;
      }
      const auto& instance = database.get_instance_list().at(idx->second);
      if ((instance.get_io_cell_net_name().empty() || instance.get_io_cell_net_name() == name)
          && (std::find(wildcards.begin(), wildcards.end(), pin) == wildcards.end() || explicit_pins[name].contains({instance_name, pin}))) {
        add_pad(name, instance, pin);
      }
    }
    auto& pads = pads_by_net[name];
    PGIOPinPlan plan{name, net.get_type(), {}};
    for (const auto& [terminal, pad] : pads) {
      const auto& master = database.get_cell_master_map().at(pad->get_master_name());
      auto port = IOCellPlacer::buildEmbeddedPadPort(*pad, master.get_pg_pin_shapes(), terminal.second, /*prefer_non_core_port=*/true);
      if (!port) {
        FPLOG.warn(Loc::current(), "No routing access rectangle for PG pin '", name, "' on PAD '", terminal.first, "/", terminal.second, "'.");
        continue;
      }
      auto* layer = layout.get_layers()->find_layer(port->get_layer_name());
      if (layer == nullptr || !layer->is_routing()) {
        FPLOG.error(Loc::current(), "Unknown routing layer '", port->get_layer_name(), "' for PG pin '", name, "'.");
      }
      plan.ports.push_back(*port);
    }
    if (plan.ports.empty()) {
      continue;
    }
    if (!names.insert(name).second) {
      FPLOG.error(Loc::current(), "Duplicate PG IO pin '", name, "'.");
    }
    if (auto* existing = design.get_io_pin_list()->find_pin(name); existing != nullptr && !is_pg_io_pin(*existing)) {
      FPLOG.error(Loc::current(), "PG IO pin '", name, "' collides with a signal IO pin.");
    }
    plans.push_back(std::move(plan));
  }
  return plans;
}

inline void writePGIOPin(idb::IdbDesign& design, idb::IdbLayout& layout, idb::IdbSpecialNet& net, const PGIOPinPlan& plan)
{
  const auto& name = plan.name;
  if (auto* existing = design.get_io_pin_list()->find_pin(name); existing != nullptr) {
    design.removeIoPinSafe(existing);
  }
  auto* pin = design.createOrFindIoPin(name, idb::IdbCreatePolicy::kErrorIfExists);
  if (pin == nullptr) {
    FPLOG.error(Loc::current(), "Cannot create PG physical IO pin '", name, "'.");
  }
  pin->set_as_io();
  pin->set_net_name(name);
  pin->set_orient(idb::IdbOrient::kN_R0);
  auto* term = pin->get_term();
  if (term == nullptr) {
    term = pin->set_term(nullptr);
  }
  term->set_name(name);
  term->set_direction(idb::IdbConnectDirection::kInOut);
  term->set_type(plan.type == PGNetType::kPower ? idb::IdbConnectType::kPower : idb::IdbConnectType::kGround);
  term->set_special(true);
  term->set_has_port(true);
  term->set_placement_status_fix();

  for (const auto& port : plan.ports) {
    auto* idb_port = term->add_port();
    idb_port->set_orient(idb::IdbOrient::kN_R0);
    idb_port->set_placement_status_fix();
    auto* shape = idb_port->add_layer_shape();
    shape->set_type_rect();
    shape->set_layer(layout.get_layers()->find_layer(port.get_layer_name()));
    shape->add_rect(port.get_ll_x() - port.get_x(), port.get_ll_y() - port.get_y(), port.get_ur_x() - port.get_x(), port.get_ur_y() - port.get_y());
    idb_port->set_coordinate(port.get_x(), port.get_y());
  }
  const auto& anchor = plan.ports.front();
  pin->set_location(anchor.get_x(), anchor.get_y());
  pin->set_average_coordinate(anchor.get_x(), anchor.get_y());
  pin->set_bounding_box();
  if (!design.connectPinToSpecialNet(pin, &net)) {
    FPLOG.error(Loc::current(), "Cannot bind PG physical IO pin '", name, "' to its special net.");
  }
  FPLOG.info(Loc::current(), "Created PG physical IO pin '", name, "' with ", plan.ports.size(), " port(s).");
}

inline void updateAuxiliarySites(idb::IdbSites& sites, const Core& core)
{
  auto select = [&](const std::string& preferred, idb::IdbSite* existing, idb::IdbSiteClass site_class) -> idb::IdbSite* {
    if (auto* site = sites.find_site(preferred); site != nullptr && site->get_site_class() == site_class) {
      return site;
    }
    if (existing != nullptr && existing->get_site_class() == site_class) {
      return existing;
    }
    for (auto* site : sites.get_site_list()) {
      if (site->get_site_class() == site_class) {
        return site;
      }
    }
    return nullptr;
  };
  if (auto* io_site = select(core.get_io_site_name(), sites.get_io_site(), idb::IdbSiteClass::kPad); io_site != nullptr) {
    sites.set_io_site(io_site);
  }
  if (auto* corner = select(core.get_corner_site_name(), sites.get_corner_site(), idb::IdbSiteClass::kCorner); corner != nullptr) {
    sites.set_corener_site(corner);
  }
}

inline idb::IdbSpecialWire* replacementPGWire(idb::IdbSpecialNetList& nets, std::map<std::string, idb::IdbSpecialWire*>& wires, const std::string& name)
{
  if (const auto found = wires.find(name); found != wires.end()) {
    return found->second;
  }
  auto* net = nets.find_net(name);
  if (net == nullptr) {
    FPLOG.error(Loc::current(), "PG geometry references undeclared net '", name, "'.");
  }
  if (wires.empty() && nets.get_segment_array_num() > 0) {
    nets.clear_edge_list();
  }
  net->get_wire_list()->reset();
  return wires.emplace(name, nets.generateWire(name)).first->second;
}

inline void replaceTrackGrids(idb::IdbLayout& layout, const std::vector<Track>& tracks)
{
  struct Grid
  {
    idb::IdbLayerRouting* layer;
    idb::IdbTrackDirection direction;
    int32_t start;
    int32_t pitch;
    uint32_t count;
  };
  std::vector<Grid> replacements;
  std::set<idb::IdbLayer*> replaced_layers;
  auto* die = layout.get_die();
  const int64_t width = static_cast<int64_t>(die->get_urx()) - die->get_llx();
  const int64_t height = static_cast<int64_t>(die->get_ury()) - die->get_lly();
  for (const auto& track : tracks) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->find_layer(track.get_layer_name()));
    if (layer == nullptr) {
      FPLOG.error(Loc::current(), "Cannot regenerate tracks for unknown routing layer '", track.get_layer_name(), "'.");
    }
    auto add_grid = [&](idb::IdbTrackDirection direction, int32_t origin, int64_t span, int32_t offset, int32_t pitch) {
      if (pitch <= 0 || offset < 0 || span < 0) {
        FPLOG.error(Loc::current(), "Invalid track pitch, offset, or die span for '", track.get_layer_name(), "'.");
      }
      const int64_t start = static_cast<int64_t>(origin) + offset;
      const int64_t count = offset < span ? (span - 1 - offset) / pitch + 1 : 0;
      const int64_t last = count > 0 ? start + (count - 1) * pitch : start;
      if (start < std::numeric_limits<int32_t>::min() || last > std::numeric_limits<int32_t>::max() || count > std::numeric_limits<int32_t>::max()) {
        FPLOG.error(Loc::current(), "Tracks on '", track.get_layer_name(), "' exceed the supported DBU range.");
      }
      replacements.push_back({layer, direction, static_cast<int32_t>(start), pitch, static_cast<uint32_t>(count)});
    };
    add_grid(idb::IdbTrackDirection::kDirectionX, die->get_llx(), width, track.get_x_offset(), track.get_x_pitch());
    add_grid(idb::IdbTrackDirection::kDirectionY, die->get_lly(), height, track.get_y_offset(), track.get_y_pitch());
    replaced_layers.insert(layer);
  }
  if (replaced_layers.empty()) {
    return;
  }

  // A DEF TRACKS statement can reference several layers. Keep its untouched layers and their back references.
  auto* track_list = layout.get_track_grid_list();
  auto& existing = track_list->get_track_grid_list();
  for (auto it = existing.begin(); it != existing.end();) {
    auto* grid = *it;
    const auto layers = grid->get_layer_list();
    if (std::none_of(layers.begin(), layers.end(), [&](auto* layer) { return replaced_layers.contains(layer); })) {
      ++it;
      continue;
    }
    for (auto* layer : layers) {
      auto* routing = dynamic_cast<idb::IdbLayerRouting*>(layer);
      if (routing != nullptr) {
        std::erase(routing->get_track_grid_list(), grid);
      }
    }
    auto remaining = layers;
    std::erase_if(remaining, [&](auto* layer) { return replaced_layers.contains(layer); });
    if (remaining.empty()) {
      delete grid;
      it = existing.erase(it);
      continue;
    }
    auto* replacement = new idb::IdbTrackGrid;
    *replacement->get_track() = *grid->get_track();
    replacement->set_track_number(grid->get_track_num());
    for (auto* layer : remaining) {
      replacement->add_layer_list(layer);
      if (auto* routing = dynamic_cast<idb::IdbLayerRouting*>(layer); routing != nullptr) {
        routing->add_track_grid(replacement);
      }
    }
    delete grid;
    *it++ = replacement;
  }
  for (const auto& spec : replacements) {
    auto* grid = track_list->add_track_grid();
    grid->add_layer_list(spec.layer);
    spec.layer->add_track_grid(grid);
    grid->get_track()->set_direction(spec.direction);
    grid->get_track()->set_pitch(spec.pitch);
    grid->get_track()->set_start(spec.start);
    grid->set_track_number(spec.count);
  }
}

inline void bindIOPowerTerminal(idb::IdbDesign& design, idb::IdbInstance& idb_instance, const Instance& instance)
{
  const auto& name = instance.get_io_cell_net_name();
  const auto& term = instance.get_io_cell_pin_name();
  if (name.empty() || term.empty()) {
    return;
  }
  auto* pin = idb_instance.get_pin_by_term(term);
  auto* special = design.get_special_net_list()->find_net(name);
  if (pin == nullptr || (pin->get_net() != nullptr && pin->get_net()->get_net_name() != name)
      || (special != nullptr ? !design.connectPinToSpecialNet(pin, special) : !design.connectInstancePinToNet(instance.get_name(), term, name))) {
    FPLOG.error(Loc::current(), "Cannot bind IO power terminal '", instance.get_name(), "/", term, "' to '", name, "'.");
  }
}

inline void placeIOInstance(idb::IdbDesign& design, Instance& instance, idb::IdbOrient orient)
{
  auto* existing = design.get_instance_list()->find_instance(instance.get_name());
  if (existing == nullptr) {
    FPLOG.error(Loc::current(), "Cannot find IO instance '", instance.get_name(), "'.");
  }
  if (existing->get_cell_master() == nullptr || existing->get_cell_master()->get_name() != instance.get_master_name()) {
    if (instance.is_from_netlist() || !existing->is_physical()) {
      FPLOG.error(Loc::current(), "Cannot replace the master of netlist instance '", instance.get_name(), "'.");
    }
    if (!design.replaceInstanceMaster(instance.get_name(), instance.get_master_name(), /*preserve_connection=*/true)) {
      FPLOG.error(Loc::current(), "Cannot replace master for IO instance '", instance.get_name(), "'.");
    }
  }
  if (orient == idb::IdbOrient::kNone) {
    orient = idb::IdbOrient::kN_R0;
  }
  if (!design.placeInstance(instance.get_name(), instance.get_x(), instance.get_y(), orient,
                            instance.get_fixed() ? idb::IdbPlacementStatus::kFixed : idb::IdbPlacementStatus::kPlaced)) {
    FPLOG.error(Loc::current(), "Cannot place IO instance '", instance.get_name(), "'.");
  }
  if (!instance.is_from_netlist()) {
    bindIOPowerTerminal(design, *existing, instance);
  }
  instance.set_placement_updated(false);
}

inline std::array<int32_t, 4> haloExtensions(const Instance& instance, const PlanarRect& halo)
{
  const auto& bounds = instance.get_bounding_rect();
  const std::array<int64_t, 4> extensions
      = {static_cast<int64_t>(bounds.get_ll_x()) - halo.get_ll_x(), static_cast<int64_t>(bounds.get_ll_y()) - halo.get_ll_y(),
         static_cast<int64_t>(halo.get_ur_x()) - bounds.get_ur_x(), static_cast<int64_t>(halo.get_ur_y()) - bounds.get_ur_y()};
  std::array<int32_t, 4> result{};
  for (size_t index = 0; index < extensions.size(); ++index) {
    if (extensions[index] < 0 || extensions[index] > std::numeric_limits<int32_t>::max()) {
      FPLOG.error(Loc::current(), "Invalid halo for macro '", instance.get_name(), "'.");
    }
    result[index] = static_cast<int32_t>(extensions[index]);
  }
  return result;
}

inline idb::IdbLayer* topMacroRoutingLayer(idb::IdbInstance& instance)
{
  if (instance.get_cell_master() == nullptr) {
    return nullptr;
  }
  idb::IdbLayer* top_layer = nullptr;
  auto update_top_routing_layer = [&](idb::IdbLayer* candidate) {
    if (candidate != nullptr && candidate->is_routing() && (top_layer == nullptr || top_layer->get_order() < candidate->get_order())) {
      top_layer = candidate;
    }
  };
  for (idb::IdbTerm* term : instance.get_cell_master()->get_term_list()) {
    if (term == nullptr) {
      continue;
    }
    for (idb::IdbPort* port : term->get_port_list()) {
      if (port == nullptr) {
        continue;
      }
      for (idb::IdbLayerShape* shape : port->get_layer_shape()) {
        if (shape != nullptr) {
          update_top_routing_layer(shape->get_layer());
        }
      }
    }
  }
  for (idb::IdbObs* obs : instance.get_cell_master()->get_obs_list()) {
    if (obs == nullptr) {
      continue;
    }
    for (idb::IdbObsLayer* obs_layer : obs->get_obs_layer_list()) {
      if (obs_layer != nullptr && obs_layer->get_shape() != nullptr) {
        update_top_routing_layer(obs_layer->get_shape()->get_layer());
      }
    }
  }
  for (idb::IdbLayerShape* obs_shape : instance.get_obs_box_list()) {
    if (obs_shape != nullptr) {
      update_top_routing_layer(obs_shape->get_layer());
    }
  }
  return top_layer;
}

void validatePGOutput(idb::IdbDesign& design)
{
  using Type = idb::IdbConnectType;
  validateConfiguredSupplies(design, FPDM.getConfig());
  for (const auto& net : FPDM.getDatabase().get_pg_net_list()) {
    const auto type = net.get_type() == PGNetType::kPower ? Type::kPower : net.get_type() == PGNetType::kGround ? Type::kGround : Type::kNone;
    validateSupplyName(design, net.get_name(), type);
  }
  for (auto* net : design.get_special_net_list()->get_net_list()) {
    if (net) {
      validateSupplyName(design, net->get_net_name(), net->get_connect_type());
    }
  }
}

}  // namespace

void FPInterface::output()
{
  _run_state = RunCommitState::kFailed;
  validatePGOutput(*dmInst->get_idb_design());
  outputInstanceNameChanges();
  outputFloorplan();
  outputIOPinList();
  outputIOInstancePlacement();
  outputMacroPlacement();
  outputMacroHalo();
  outputMacroRouteHalo();
  if (!FPDM.getDatabase().get_macro_routing_blockage_list().empty()) {
    outputMacroRoutingBlockages();
  }
  outputNewInstanceList();
  outputPGNetList();
  outputPGIOPinList();
  outputPGSegmentList();
  _run_state = RunCommitState::kCommitted;
}

void FPInterface::outputInstanceNameChanges()
{
  const auto& rename_map = FPDM.getDatabase().get_instance_rename_map();
  if (rename_map.empty()) {
    return;
  }
  idb::IdbInstanceList* instance_list = dmInst->get_idb_design()->get_instance_list();
  auto rename_everywhere = [&](const std::string& old_name, const std::string& new_name) {
    idb::IdbInstance* instance = instance_list->find_instance(old_name);
    if (instance == nullptr) {
      return false;
    }
    std::vector<idb::IdbInstanceList*> sub_lists;
    if (instance->get_pin_list() != nullptr) {
      for (idb::IdbPin* pin : instance->get_pin_list()->get_pin_list()) {
        if (pin == nullptr) {
          continue;
        }
        if (pin->get_net() != nullptr && pin->get_net()->get_instance_list() != nullptr) {
          idb::IdbInstanceList* sub = pin->get_net()->get_instance_list();
          if (std::find(sub_lists.begin(), sub_lists.end(), sub) == sub_lists.end()) {
            sub_lists.push_back(sub);
          }
        }
        if (pin->get_special_net() != nullptr && pin->get_special_net()->get_instance_list() != nullptr) {
          idb::IdbInstanceList* sub = pin->get_special_net()->get_instance_list();
          if (std::find(sub_lists.begin(), sub_lists.end(), sub) == sub_lists.end()) {
            sub_lists.push_back(sub);
          }
        }
      }
    }
    if (!instance_list->rename_instance(old_name, new_name)) {
      return false;
    }
    for (idb::IdbInstanceList* sub : sub_lists) {
      if (sub->contains(old_name)) {
        sub->rename_instance(old_name, new_name);
      }
    }
    return true;
  };

  std::vector<std::pair<std::string, std::string>> renames(rename_map.begin(), rename_map.end());
  std::vector<std::string> temporary_names;
  temporary_names.reserve(renames.size());
  for (size_t index = 0; index < renames.size(); ++index) {
    std::string temporary = "__IFP_IO_POWER_RENAME_TMP_" + std::to_string(index);
    while (instance_list->contains(temporary)) {
      temporary += "_";
    }
    if (!rename_everywhere(renames[index].first, temporary)) {
      for (size_t rev = index; rev > 0; --rev) {
        rename_everywhere(temporary_names[rev - 1], renames[rev - 1].first);
      }
      FPLOG.error(Loc::current(), "Failed to rename IDB instance '", renames[index].first, "'.");
      return;
    }
    temporary_names.push_back(temporary);
  }
  for (size_t index = 0; index < renames.size(); ++index) {
    if (!rename_everywhere(temporary_names[index], renames[index].second)) {
      for (size_t rev = index; rev > 0; --rev) {
        rename_everywhere(renames[rev - 1].second, temporary_names[rev - 1]);
      }
      for (size_t rev = temporary_names.size(); rev > 0; --rev) {
        rename_everywhere(temporary_names[rev - 1], renames[rev - 1].first);
      }
      FPLOG.error(Loc::current(), "Failed to rename IDB instance '", renames[index].first, "' to '", renames[index].second, "'.");
      return;
    }
  }
  FPDM.getDatabase().get_instance_rename_map().clear();
}

void FPInterface::outputFloorplan()
{
  Database& database = FPDM.getDatabase();
  if (database.is_die_updated()) {
    outputDie();
    database.set_die_updated(false);
  }
  if (database.is_core_updated()) {
    outputCore();
    outputRowList();
    database.set_core_updated(false);
  }
  if (database.is_track_updated()) {
    outputTrackList();
    database.set_track_updated(false);
  }
}

void FPInterface::outputDie()
{
  Die& die = FPDM.getDatabase().get_die();
  idb::IdbDie* idb_die = dmInst->get_idb_layout()->get_die();
  idb_die->reset();
  idb_die->add_point(die.get_ll_x(), die.get_ll_y());
  idb_die->add_point(die.get_ur_x(), die.get_ur_y());
}

void FPInterface::outputCore()
{
  Core& core = FPDM.getDatabase().get_core();
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  idb::IdbSites* idb_site_list = idb_layout->get_sites();
  idb::IdbSite* core_site = idb_site_list->find_site(core.get_core_site_name());
  idb_site_list->set_core_site(core_site);
  updateAuxiliarySites(*idb_site_list, core);

  idb_layout->get_core()->set_bounding_box(core.get_ll_x(), core.get_ll_y(), core.get_ur_x(), core.get_ur_y());
}

void FPInterface::outputRowList()
{
  Database& database = FPDM.getDatabase();
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  idb_layout->get_rows()->reset();
  for (Row& row : database.get_new_row_list()) {
    Site& site = database.get_site_map()[row.get_site_name()];
    int32_t site_width = site.get_width();
    int32_t row_width = std::abs(row.get_width());
    if (site_width <= 0) {
      FPLOG.error(Loc::current(), "The site '", row.get_site_name(), "' has invalid width ", site_width, "!");
    }
    if (row_width % site_width != 0) {
      int32_t aligned_row_width = FPUTIL.alignDown(row_width, site_width);
      FPLOG.warn(Loc::current(), "The row '", row.get_name(), "' width ", row_width, " is aligned down to ", aligned_row_width, " by site '",
                 row.get_site_name(), "' width ", site_width, "!");
      row.set_rect(row.get_ll_x(), row.get_ll_y(), row.get_ll_x() + aligned_row_width, row.get_ur_y());
      row_width = aligned_row_width;
    }
    int32_t site_num = row_width / site_width;
    idb::IdbOrient orient = unwrapPlacementOrientation(row.get_orient());
    idb_layout->createRow(row.get_name(), row.get_site_name(), row.get_ll_x(), row.get_y(), orient, site_num, 1, site.get_width(), 0);
  }
}

idb::IdbOrient FPInterface::unwrapPlacementOrientation(PlacementOrientation orient)
{
  switch (orient) {
    case PlacementOrientation::kN:
      return idb::IdbOrient::kN_R0;
    case PlacementOrientation::kW:
      return idb::IdbOrient::kW_R90;
    case PlacementOrientation::kS:
      return idb::IdbOrient::kS_R180;
    case PlacementOrientation::kE:
      return idb::IdbOrient::kE_R270;
    case PlacementOrientation::kFN:
      return idb::IdbOrient::kFN_MY;
    case PlacementOrientation::kFE:
      return idb::IdbOrient::kFE_MY90;
    case PlacementOrientation::kFS:
      return idb::IdbOrient::kFS_MX;
    case PlacementOrientation::kFW:
      return idb::IdbOrient::kFW_MX90;
    default:
      return idb::IdbOrient::kNone;
  }
}

void FPInterface::outputTrackList()
{
  replaceTrackGrids(*dmInst->get_idb_layout(), FPDM.getDatabase().get_new_track_list());
}

void FPInterface::outputPGNetList()
{
  idb::IdbDesign* idb_design = dmInst->get_idb_design();
  validatePGOutput(*idb_design);
  for (PGNet& pg_net : FPDM.getDatabase().get_pg_net_list()) {
    idb::IdbNet* shadow_net = idb_design->get_net_list()->find_net(pg_net.get_name());
    bool remove_shadow_net = false;
    using Type = idb::IdbConnectType;
    const auto connect_type = pg_net.get_type() == PGNetType::kPower ? Type::kPower : pg_net.get_type() == PGNetType::kGround ? Type::kGround : Type::kNone;
    // A logical POWER/GROUND net is a legitimate second DEF section. Only
    // generated supply aliases without a DEF section can be removed.
    if (shadow_net != nullptr && !shadow_net->has_special_def_section()
        && !(shadow_net->is_pdn() && (shadow_net->has_regular_def_section() || shadow_net->get_segment_num() != 0))) {
      // A NETS entry can be dropped only when it carries no routing and all of
      // its terminals are already owned by the PG net.  Verilog often connects
      // PAD/PLL supply pins as ordinary wires; leaving both NETS and SPECIALNETS
      // would export the same connectivity twice.
      const std::set<std::pair<std::string, std::string>> pg_terminals(pg_net.get_instance_pins().begin(), pg_net.get_instance_pins().end());
      bool covered = shadow_net->get_segment_num() == 0;
      if (covered && shadow_net->get_instance_pin_list() != nullptr) {
        for (idb::IdbPin* pin : shadow_net->get_instance_pin_list()->get_pin_list()) {
          idb::IdbInstance* instance = pin == nullptr ? nullptr : pin->get_instance();
          if (instance == nullptr || !pg_terminals.contains({instance->get_name(), pin->get_pin_name()})) {
            covered = false;
            break;
          }
        }
      }
      if (covered && shadow_net->get_io_pins() != nullptr && !shadow_net->get_io_pins()->get_pin_list().empty()) {
        // Top-level PG PINS are removed by outputIOPinList; any that survived
        // would lose their only connectivity if the NETS entry were dropped.
        covered = false;
      }
      if (!covered) {
        FPLOG.error(Loc::current(), "NETS entry '", pg_net.get_name(), "' duplicates SPECIALNETS and is not empty; refusing to export ambiguous DEF.");
        continue;
      }
      remove_shadow_net = true;
    }
    idb::IdbSpecialNet* idb_special_net = idb_design->createOrFindSpecialNet(pg_net.get_name(), connect_type);
    if (idb_special_net == nullptr) {
      FPLOG.error(Loc::current(), "Cannot create PG net '", pg_net.get_name(), "'.");
    }
    // Only rules proven to apply to every instance may be exported as wildcards.
    idb_special_net->get_pin_string_list().clear();
    for (std::string& instance_pin_name : pg_net.get_instance_pin_name_list()) {
      if (std::find(idb_special_net->get_pin_string_list().begin(), idb_special_net->get_pin_string_list().end(), instance_pin_name)
          == idb_special_net->get_pin_string_list().end()) {
        idb_special_net->add_pin_string(instance_pin_name);
      }
    }
    std::vector<idb::IdbPin*> instance_pins;
    instance_pins.reserve(pg_net.get_instance_pins().size());
    for (const auto& [instance_name, pin_name] : pg_net.get_instance_pins()) {
      idb::IdbInstance* instance = idb_design->get_instance_list()->find_instance(instance_name);
      idb::IdbPin* pin = instance == nullptr ? nullptr : instance->get_pin_by_term(pin_name);
      if (pin == nullptr) {
        FPLOG.error(Loc::current(), "Missing PG terminal '", instance_name, "/", pin_name, "' while exporting '", pg_net.get_name(), "'.");
      }
      if (pin->get_net() != nullptr && pin->get_net()->get_net_name() != pg_net.get_name()) {
        FPLOG.error(Loc::current(), "PG terminal '", instance_name, "/", pin_name, "' already belongs to '", pin->get_net()->get_net_name(), "'.");
      }
      instance_pins.push_back(pin);
    }
    if (!idb_design->connectPinsToSpecialNet(instance_pins, idb_special_net)) {
      FPLOG.error(Loc::current(), "Cannot bind instance pins to PG net '", pg_net.get_name(), "'.");
    }
    if (remove_shadow_net) {
      // Bind SPECIALNETS first so removing the NETS entry cannot erase the only
      // remaining connectivity.  removeNetSafe() clears regular-net refs only.
      if (!idb_design->removeNetSafe(pg_net.get_name())) {
        FPLOG.error(Loc::current(), "Failed to remove shadow NETS entry '", pg_net.get_name(), "'.");
        continue;
      }
      FPLOG.info(Loc::current(), "Removed shadow NETS entry '", pg_net.get_name(), "'.");
    }
    // Top-level physical PG PINS (when in io_cell mode) are exported separately
    // by outputPGIOPinList() after all SPECIALNETS are established.
  }
  for (idb::IdbSpecialNet* idb_special_net : idb_design->get_special_net_list()->get_net_list()) {
    if (!idb_special_net)
      continue;
    auto* logical = idb_design->get_net_list()->find_net(idb_special_net->get_net_name());
    if (logical && !matchesPhysicalSupply(*logical, idb_special_net)) {
      FPLOG.error(Loc::current(), "SPECIALNETS/NETS name conflict: '", idb_special_net->get_net_name(), "'.");
    }
  }
}

void FPInterface::outputPGIOPinList()
{
  auto& design = *dmInst->get_idb_design();
  auto& layout = *dmInst->get_idb_layout();
  const auto& config = FPDM.getConfig();
  for (const auto& plan : planPGIOPins(config, FPDM.getDatabase(), design, layout, [&](idb::IdbPin& pin) { return isPGIOPin(pin, config); })) {
    if (auto* net = design.get_special_net_list()->find_net(plan.name); net != nullptr) {
      writePGIOPin(design, layout, *net, plan);
    }
  }
}

idb::IdbConnectDirection FPInterface::unwrapIOPinDirection(IOPinDirection io_pin_direction)
{
  switch (io_pin_direction) {
    case IOPinDirection::kInput:
      return idb::IdbConnectDirection::kInput;
    case IOPinDirection::kOutput:
      return idb::IdbConnectDirection::kOutput;
    case IOPinDirection::kOutputTriState:
      return idb::IdbConnectDirection::kOutputTriState;
    case IOPinDirection::kInOut:
      return idb::IdbConnectDirection::kInOut;
    case IOPinDirection::kFeedThru:
      return idb::IdbConnectDirection::kFeedThru;
    default:
      return idb::IdbConnectDirection::kNone;
  }
}

void FPInterface::outputIOPinList()
{
  idb::IdbDesign* idb_design = dmInst->get_idb_design();
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  const Config& config = FPDM.getConfig();
  validatePGOutput(*idb_design);
  // Validate the complete set of PG replacements before stripping any pins.
  static_cast<void>(planPGIOPins(config, FPDM.getDatabase(), *idb_design, *idb_layout, [&](idb::IdbPin& pin) { return isPGIOPin(pin, config); }));
  std::set<std::string> names;
  for (const auto& pin : FPDM.getDatabase().get_io_pin_list()) {
    if (!names.insert(pin.get_name()).second) {
      FPLOG.error(Loc::current(), "Duplicate IO pin '", pin.get_name(), "' in floorplan output.");
    }
    if (!pin.is_updated()) {
      continue;
    }
    for (const auto& port : pin.get_new_port_list()) {
      if (idb_layout->get_layers()->find_layer(port.get_layer_name()) == nullptr) {
        FPLOG.error(Loc::current(), "Unknown routing layer '", port.get_layer_name(), "' for IO pin '", pin.get_name(), "'.");
      }
    }
  }
  for (IOPin& io_pin : FPDM.getDatabase().get_io_pin_list()) {
    idb::IdbPin* idb_pin = idb_design->get_io_pin_list()->find_pin(io_pin.get_name());
    if (idb_pin != nullptr && isPGIOPin(*idb_pin, config)) {
      idb_design->removeIoPinSafe(idb_pin);
      continue;
    }
    if (!io_pin.is_updated() || idb_pin == nullptr) {
      continue;
    }

    idb::IdbTerm* idb_term = idb_pin->get_term();
    idb_pin->clear_port_layer_shape();
    idb_term->clear_port_list();
    if (!io_pin.get_fixed() && !io_pin.get_placed()) {
      idb_term->set_placement_status(idb::IdbPlacementStatus::kNone);
      idb_term->set_has_port(false);
      idb_term->set_average_position(-1, -1);
      idb_term->set_bounding_box(0, 0, 0, 0);
      idb_pin->set_location(-1, -1);
      idb_pin->get_average_coordinate()->set_xy(-1, -1);
      idb_pin->get_bounding_box()->set_rect(0, 0, 0, 0);
      idb_pin->set_orient(idb::IdbOrient::kNone);
      io_pin.get_new_port_list().clear();
      io_pin.set_updated(false);
      continue;
    }
    if (io_pin.get_fixed()) {
      idb_term->set_placement_status_fix();
    } else if (io_pin.get_placed()) {
      idb_term->set_placement_status_place();
    }
    if (io_pin.is_offset_updated()) {
      idb_term->set_average_position(io_pin.get_offset_x(), io_pin.get_offset_y());
    }
    if (io_pin.is_port_exist_updated()) {
      idb_term->set_has_port(io_pin.get_port_exist());
    }
    if (io_pin.get_direct_location()) {
      idb_pin->set_location(io_pin.get_x(), io_pin.get_y());
    }
    idb_pin->set_average_coordinate(io_pin.get_x(), io_pin.get_y());
    idb_pin->set_orient(unwrapPlacementOrientation(io_pin.get_orient()));

    for (IOPort& io_port : io_pin.get_new_port_list()) {
      idb::IdbPort* idb_port = idb_term->add_port();
      idb_port->set_orient(idb::IdbOrient::kN_R0);
      if (io_port.get_placed()) {
        if (io_pin.get_fixed()) {
          idb_port->set_placement_status_fix();
        } else {
          idb_port->set_placement_status_place();
        }
      }
      idb::IdbLayerShape* idb_layer_shape = idb_port->add_layer_shape();
      idb_layer_shape->set_type_rect();
      idb_layer_shape->set_layer(idb_layout->get_layers()->find_layer(io_port.get_layer_name()));
      idb_layer_shape->add_rect(io_port.get_ll_x(), io_port.get_ll_y(), io_port.get_ur_x(), io_port.get_ur_y());
      idb_port->set_coordinate(io_port.get_x(), io_port.get_y());
    }
    idb_pin->set_bounding_box();
    io_pin.get_new_port_list().clear();
    io_pin.set_updated(false);
  }
}

void FPInterface::outputIOInstancePlacement()
{
  auto& design = *dmInst->get_idb_design();
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    auto* existing = design.get_instance_list()->find_instance(instance.get_name());
    if (instance.is_delete_instance()) {
      if (!instance.is_from_netlist() && existing != nullptr && existing->is_physical()) {
        design.removeInstanceSafe(instance.get_name());
      }
      continue;
    }
    if (instance.is_placement_updated() && !instance.get_macro() && !instance.is_new_instance()) {
      placeIOInstance(design, instance, unwrapPlacementOrientation(instance.get_orient()));
    }
  }
}

void FPInterface::outputMacroPlacement()
{
  idb::IdbDesign* idb_design = dmInst->get_idb_design();
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (!instance.is_placement_updated() || !instance.get_macro()) {
      continue;
    }
    idb::IdbOrient orient = unwrapPlacementOrientation(instance.get_orient());
    if (orient == idb::IdbOrient::kNone) {
      orient = idb::IdbOrient::kN_R0;
    }
    idb_design->placeInstance(instance.get_name(), instance.get_x(), instance.get_y(), orient, idb::IdbPlacementStatus::kFixed);
    instance.set_placement_updated(false);
  }
}

void FPInterface::outputMacroHalo()
{
  idb::IdbInstanceList* idb_instance_list = dmInst->get_idb_design()->get_instance_list();
  for (const Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (!instance.get_macro() || !instance.get_placed()) {
      continue;
    }

    const auto& halo_rect = instance.get_placement_halo_rect();
    if (halo_rect == PlanarRect{}) {
      continue;
    }
    const auto [extend_left, extend_bottom, extend_right, extend_top] = haloExtensions(instance, halo_rect);

    idb::IdbInstance* idb_instance = idb_instance_list->find_instance(instance.get_name());
    if (idb_instance == nullptr) {
      FPLOG.error(Loc::current(), "Failed to find macro '", instance.get_name(), "' in IDB when outputting its placement halo!");
      continue;
    }

    idb::IdbHalo* idb_halo = idb_instance->get_halo();
    if (idb_halo == nullptr) {
      idb_halo = idb_instance->set_halo();
    }
    idb_halo->set_soft(false);
    idb_halo->set_extend_lef(extend_left);
    idb_halo->set_extend_bottom(extend_bottom);
    idb_halo->set_extend_right(extend_right);
    idb_halo->set_extend_top(extend_top);
    idb_instance->set_halo_coodinate();
  }
}

void FPInterface::outputMacroRoutingBlockages()
{
  namespace gtl = boost::polygon;
  using PolySet = gtl::polygon_90_set_data<int32_t>;
  using Rect = gtl::rectangle_data<int32_t>;
  using gtl::operators::operator+=;
  using gtl::operators::operator-=;

  auto* idb_design = dmInst->get_idb_design();
  auto* blockages = idb_design->get_blockage_list();
  auto* layers = dmInst->get_idb_layout()->get_layers();
  std::set<std::tuple<std::string, bool, int32_t, int32_t, int32_t, int32_t>> seen;
  for (auto* blockage : blockages->get_blockage_list()) {
    if (auto* route = dynamic_cast<idb::IdbRoutingBlockage*>(blockage)) {
      for (auto* rect : route->get_rect_list()) {
        seen.emplace(route->get_layer_name(), route->is_except_pgnet(), rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
      }
    }
  }

  const auto is_pg_pin = [&](idb::IdbPin* pin) {
    if (pin == nullptr || pin->is_special_net_pin()) {
      return true;
    }
    if (idb::IdbTerm* term = pin->get_term(); term != nullptr && term->is_pdn()) {
      return true;
    }
    if (idb::IdbNet* net = pin->get_net(); net != nullptr && net->is_pdn()) {
      return true;
    }
    return !pin->is_io_pin() && idb_design->findSpecialNetForInstancePin(pin) != nullptr;
  };

  std::map<idb::IdbLayer*, std::vector<Rect>> macro_io_pin_rects;
  const auto collect_pin_rects = [&](idb::IdbPin* pin) {
    if (is_pg_pin(pin)) {
      return;
    }
    for (idb::IdbLayerShape* port_box : pin->get_port_box_list()) {
      if (port_box == nullptr || port_box->get_layer() == nullptr) {
        continue;
      }
      auto& dst = macro_io_pin_rects[port_box->get_layer()];
      for (idb::IdbRect* r : port_box->get_rect_list()) {
        if (r != nullptr) {
          dst.emplace_back(r->get_low_x(), r->get_low_y(), r->get_high_x(), r->get_high_y());
        }
      }
    }
    for (idb::IdbVia* via : pin->get_via_list()) {
      if (via == nullptr) {
        continue;
      }
      for (idb::IdbLayerShape via_shape : {via->get_top_layer_shape(), via->get_bottom_layer_shape()}) {
        if (via_shape.get_layer() != nullptr) {
          idb::IdbRect via_box = via_shape.get_bounding_box();
          macro_io_pin_rects[via_shape.get_layer()].emplace_back(via_box.get_low_x(), via_box.get_low_y(), via_box.get_high_x(), via_box.get_high_y());
        }
      }
    }
  };
  if (idb_design->get_instance_list() != nullptr) {
    for (idb::IdbInstance* inst : idb_design->get_instance_list()->get_instance_list()) {
      if (inst == nullptr || inst->is_unplaced() || inst->get_status() == idb::IdbPlacementStatus::kNone) {
        continue;
      }
      idb::IdbCellMaster* master = inst->get_cell_master();
      if (master == nullptr || (!master->is_block() && !master->is_pad())) {
        continue;
      }
      for (idb::IdbPin* pin : inst->get_pin_list()->get_pin_list()) {
        collect_pin_rects(pin);
      }
    }
  }
  if (idb_design->get_io_pin_list() != nullptr) {
    for (idb::IdbPin* io_pin : idb_design->get_io_pin_list()->get_pin_list()) {
      collect_pin_rects(io_pin);
    }
  }

  for (const auto& [name, rect, except_pg] : FPDM.getDatabase().get_macro_routing_blockage_list()) {
    auto* layer = layers->find_layer(name);
    if (layer == nullptr || !layer->is_routing()) {
      FPLOG.error(Loc::current(), "Invalid macro blockage routing layer '", name, "'.");
      continue;
    }
    int32_t clearance = 0;
    if (auto* routing_layer = dynamic_cast<idb::IdbLayerRouting*>(layer); routing_layer != nullptr) {
      const int32_t min_w = std::max(0, routing_layer->get_min_width());
      clearance = min_w + std::max(0, routing_layer->get_spacing(min_w));
    }

    PolySet blk_polyset;
    blk_polyset += Rect(rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y());
    if (auto pin_it = macro_io_pin_rects.find(layer); pin_it != macro_io_pin_rects.end()) {
      PolySet pin_polyset;
      bool has_overlap = false;
      for (const Rect& pin_rect : pin_it->second) {
        const int32_t px0 = static_cast<int32_t>(std::max<int64_t>(INT32_MIN, int64_t{gtl::xl(pin_rect)} - clearance));
        const int32_t py0 = static_cast<int32_t>(std::max<int64_t>(INT32_MIN, int64_t{gtl::yl(pin_rect)} - clearance));
        const int32_t px1 = static_cast<int32_t>(std::min<int64_t>(INT32_MAX, int64_t{gtl::xh(pin_rect)} + clearance));
        const int32_t py1 = static_cast<int32_t>(std::min<int64_t>(INT32_MAX, int64_t{gtl::yh(pin_rect)} + clearance));
        if (px1 > rect.get_ll_x() && px0 < rect.get_ur_x() && py1 > rect.get_ll_y() && py0 < rect.get_ur_y()) {
          pin_polyset += Rect(px0, py0, px1, py1);
          has_overlap = true;
        }
      }
      if (has_overlap) {
        blk_polyset -= pin_polyset;
      }
    }

    std::vector<Rect> pieces;
    gtl::get_max_rectangles(pieces, blk_polyset);
    std::vector<Rect> to_emit;
    for (const Rect& piece : pieces) {
      if (seen.emplace(name, except_pg, gtl::xl(piece), gtl::yl(piece), gtl::xh(piece), gtl::yh(piece)).second) {
        to_emit.push_back(piece);
      }
    }
    if (!to_emit.empty()) {
      auto* route = blockages->add_blockage_routing(name);
      route->set_layer(layer);
      route->set_except_pgnet(except_pg);
      for (const Rect& piece : to_emit) {
        route->add_rect(gtl::xl(piece), gtl::yl(piece), gtl::xh(piece), gtl::yh(piece));
      }
    }
  }
}

void FPInterface::outputMacroRouteHalo()
{
  Config& config = FPDM.getConfig();
  if (config.macro_routing_halo < 0) {
    return;
  }
  auto* instances = dmInst->get_idb_design()->get_instance_list();
  if (config.macro_routing_halo == 0.0) {
    for (auto* instance : instances->get_instance_list()) {
      if (instance->get_cell_master()->is_block()) {
        if (auto* halo = instance->get_route_halo(); halo != nullptr) {
          // IDB allocates a halo on set_route_halo(nullptr). Disable the existing record in place.
          halo->set_route_distance(0);
          halo->set_layer_bottom(nullptr);
          halo->set_layer_top(nullptr);
        }
      }
    }
    return;
  }

  idb::IdbLayers* idb_layer_list = dmInst->get_idb_layout()->get_layers();
  idb::IdbLayer* bottom_layer = idb_layer_list->get_bottom_routing_layer();
  for (idb::IdbLayer* candidate : idb_layer_list->get_layers()) {
    if (candidate != nullptr && candidate->is_routing() && (bottom_layer == nullptr || candidate->get_order() < bottom_layer->get_order())) {
      bottom_layer = candidate;
    }
  }
  if (bottom_layer == nullptr) {
    FPLOG.error(Loc::current(), "Failed to determine the bottom routing layer for macro route halos!");
    return;
  }

  idb::IdbInstanceList* idb_instance_list = dmInst->get_idb_design()->get_instance_list();
  for (const Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (!instance.get_macro() || !instance.get_placed()) {
      continue;
    }

    const auto& halo_rect = instance.get_routing_halo_rect();
    if (halo_rect == PlanarRect{}) {
      continue;
    }
    const auto [extend_left, extend_bottom, extend_right, extend_top] = haloExtensions(instance, halo_rect);
    if (extend_left != extend_bottom || extend_left != extend_right || extend_left != extend_top) {
      FPLOG.error(Loc::current(), "The routing halo of macro '", instance.get_name(), "' is asymmetric!");
    }

    idb::IdbInstance* idb_instance = idb_instance_list->find_instance(instance.get_name());
    if (idb_instance == nullptr) {
      FPLOG.error(Loc::current(), "Failed to find macro '", instance.get_name(), "' in IDB when outputting its route halo!");
      continue;
    }

    auto* top_layer = topMacroRoutingLayer(*idb_instance);
    if (top_layer == nullptr || !top_layer->is_routing() || top_layer->get_order() < bottom_layer->get_order()) {
      FPLOG.error(Loc::current(), "Failed to determine a valid top routing layer for macro '", instance.get_name(), "'!");
      continue;
    }

    idb::IdbRouteHalo* idb_route_halo = idb_instance->get_route_halo();
    if (idb_route_halo == nullptr) {
      idb_route_halo = idb_instance->set_route_halo();
    }
    idb_route_halo->set_route_distance(extend_left);
    idb_route_halo->set_layer_bottom(bottom_layer);
    idb_route_halo->set_layer_top(top_layer);
  }
}

void FPInterface::outputNewInstanceList()
{
  auto& design = *dmInst->get_idb_design();
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (!instance.is_new_instance() || instance.is_delete_instance()) {
      continue;
    }
    auto orient = unwrapPlacementOrientation(instance.get_orient());
    if (orient == idb::IdbOrient::kNone) {
      orient = idb::IdbOrient::kN_R0;
    }
    if (auto* existing = design.get_instance_list()->find_instance(instance.get_name()); existing != nullptr) {
      if (instance.is_from_netlist() || !existing->is_physical()) {
        FPLOG.error(Loc::current(), "New floorplan instance '", instance.get_name(), "' collides with a netlist instance.");
      }
      placeIOInstance(design, instance, orient);
    } else {
      auto* created = design.createInstance(instance.get_name(), instance.get_master_name(), idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed,
                                            orient, instance.get_x(), instance.get_y(), idb::IdbCreatePolicy::kErrorIfExists);
      if (created == nullptr) {
        FPLOG.error(Loc::current(), "Cannot create floorplan instance '", instance.get_name(), "'.");
      }
      bindIOPowerTerminal(design, *created, instance);
    }
    instance.set_new_instance(false);
  }
}

void FPInterface::outputPGSegmentList()
{
  adjustPGLineSegmentListByViaEnclosure();

  auto* nets = dmInst->get_idb_design()->get_special_net_list();
  auto* layers = dmInst->get_idb_layout()->get_layers();
  const bool rebuild_index = nets->get_segment_array_num() > 0;
  std::map<std::string, idb::IdbSpecialWire*> wires;
  for (auto& pg_segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (!pg_segment.get_generated()) {
      continue;
    }
    auto* idb_special_wire = replacementPGWire(*nets, wires, pg_segment.get_net_name());
    if (pg_segment.get_type() == PGSegmentType::kVia) {
      if (!outputPGVia(idb_special_wire, pg_segment)) {
        FPLOG.error(Loc::current(), "Incomplete PG via stack on '", pg_segment.get_net_name(), "' from '", pg_segment.get_bottom_layer_name(), "' to '",
                    pg_segment.get_top_layer_name(), "' at (", pg_segment.get_start_x(), ",", pg_segment.get_start_y(), ").");
      }
      pg_segment.set_generated(false);
      continue;
    }
    idb::IdbLayer* idb_layer = layers->find_layer(pg_segment.get_layer_name());
    if (idb_layer == nullptr) {
      FPLOG.error(Loc::current(), "Unknown PG routing layer '", pg_segment.get_layer_name(), "'.");
    }
    idb::IdbSpecialWireSegment* idb_segment = idb_special_wire->add_segment();
    idb_segment->set_layer_as_new();
    idb_segment->set_layer(idb_layer);
    idb_segment->set_route_width(pg_segment.get_width());
    idb::IdbWireShapeType shape = idb::IdbWireShapeType::kStripe;
    switch (pg_segment.get_type()) {
      case PGSegmentType::kFollowPin:
        shape = idb::IdbWireShapeType::kFollowPin;
        break;
      case PGSegmentType::kRing:
        shape = idb::IdbWireShapeType::kRing;
        break;
      case PGSegmentType::kBlockWire:
        shape = idb::IdbWireShapeType::kBlockWire;
        break;
      case PGSegmentType::kIoWire:
        shape = idb::IdbWireShapeType::kIoWire;
        break;
      default:
        break;
    }
    idb_segment->set_shape_type(shape);
    idb_segment->add_point(pg_segment.get_start_x(), pg_segment.get_start_y());
    idb_segment->add_point(pg_segment.get_end_x(), pg_segment.get_end_y());
    idb_segment->set_bounding_box();
    pg_segment.set_generated(false);
  }
  if (rebuild_index && !wires.empty()) {
    nets->initEdge(layers);
  }
}

}  // namespace ifp
