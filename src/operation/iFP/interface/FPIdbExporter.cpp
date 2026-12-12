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
#include <set>

#include "DataManager.hpp"
#include "FPIdbPinWriter.hpp"
#include "FPIdbPlacementWriter.hpp"
#include "FPInterface.hpp"
#include "IdbHalo.h"
#include "Logger.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace ifp {

void FPInterface::output()
{
  _run_state = RunCommitState::kFailed;
  outputInstanceNameChanges();
  outputFloorplan();
  outputIOPinList();
  outputIOInstancePlacement();
  outputMacroPlacement();
  outputMacroHalo();
  outputMacroRouteHalo();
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
  detail::updateAuxiliarySites(*idb_site_list, core);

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
  detail::replaceTrackGrids(*dmInst->get_idb_layout(), FPDM.getDatabase().get_new_track_list());
}

void FPInterface::outputPGNetList()
{
  idb::IdbDesign* idb_design = dmInst->get_idb_design();
  for (PGNet& pg_net : FPDM.getDatabase().get_pg_net_list()) {
    idb::IdbNet* shadow_net = idb_design->get_net_list()->find_net(pg_net.get_name());
    bool remove_shadow_net = false;
    if (shadow_net != nullptr) {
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
    idb::IdbConnectType connect_type = idb::IdbConnectType::kNone;
    if (pg_net.get_type() == PGNetType::kPower) {
      connect_type = idb::IdbConnectType::kPower;
    } else if (pg_net.get_type() == PGNetType::kGround) {
      connect_type = idb::IdbConnectType::kGround;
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
    if (idb_special_net != nullptr && idb_design->get_net_list()->find_net(idb_special_net->get_net_name()) != nullptr) {
      FPLOG.error(Loc::current(), "SPECIALNETS/NETS name conflict: '", idb_special_net->get_net_name(), "'.");
    }
  }
}

void FPInterface::outputPGIOPinList()
{
  auto& design = *dmInst->get_idb_design();
  auto& layout = *dmInst->get_idb_layout();
  for (const auto& plan : detail::planPGIOPins(FPDM.getConfig(), FPDM.getDatabase(), design, layout)) {
    if (auto* net = design.get_special_net_list()->find_net(plan.name); net != nullptr) {
      detail::writePGIOPin(design, layout, *net, plan);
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
  // Validate the complete set of PG replacements before stripping any pins.
  static_cast<void>(detail::planPGIOPins(config, FPDM.getDatabase(), *idb_design, *idb_layout));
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
    if (idb_pin != nullptr && detail::isPGIOPin(*idb_pin, config)) {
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
      detail::placeIOInstance(design, instance, unwrapPlacementOrientation(instance.get_orient()));
    }
  }
}

void FPInterface::outputMacroPlacement()
{
  idb::IdbDesign* idb_design = dmInst->get_idb_design();
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (!instance.is_placement_updated()) {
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
    const auto [extend_left, extend_bottom, extend_right, extend_top] = detail::haloExtensions(instance, halo_rect);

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
    const auto [extend_left, extend_bottom, extend_right, extend_top] = detail::haloExtensions(instance, halo_rect);
    if (extend_left != extend_bottom || extend_left != extend_right || extend_left != extend_top) {
      FPLOG.error(Loc::current(), "The routing halo of macro '", instance.get_name(), "' is asymmetric!");
    }

    idb::IdbInstance* idb_instance = idb_instance_list->find_instance(instance.get_name());
    if (idb_instance == nullptr) {
      FPLOG.error(Loc::current(), "Failed to find macro '", instance.get_name(), "' in IDB when outputting its route halo!");
      continue;
    }

    auto* top_layer = detail::topMacroRoutingLayer(*idb_instance);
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
      detail::placeIOInstance(design, instance, orient);
    } else {
      auto* created = design.createInstance(instance.get_name(), instance.get_master_name(), idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed,
                                            orient, instance.get_x(), instance.get_y(), idb::IdbCreatePolicy::kErrorIfExists);
      if (created == nullptr) {
        FPLOG.error(Loc::current(), "Cannot create floorplan instance '", instance.get_name(), "'.");
      }
      detail::bindIOPowerTerminal(design, *created, instance);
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
    auto* idb_special_wire = detail::replacementPGWire(*nets, wires, pg_segment.get_net_name());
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
