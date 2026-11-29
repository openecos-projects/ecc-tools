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
/**
 * @file WrapperClockWriter.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief Clock-tree materialization helpers for the iCTS iDB wrapper.
 */
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbSpecialNet.h"
#include "IdbTerm.h"
#include "Logger.hh"
#include "Wrapper.hh"
#include "CtsDesignSource.hh"
#include "design/Clock.hh"
#include "design/ClockDAG.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/InstEditAuthority.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "geometry/Point.hh"

namespace icts {
namespace {

// FastSTA's layered tree has one rectilinear leg or adjacent-layer via per edge.
// Stage complete ordinary wires separately so failed edits never own the trunk.
auto stageClockWire(idb::IdbLayout& layout, const ClockWireTechnology& technology, const FastStaParasiticNetFact& route, idb::IdbRegularWireList& output)
    -> bool
{
  auto* wire = output.add_wire();
  wire->set_wire_state(idb::IdbWiringStatement::kRouted);
  for (const auto& edge : route.edges) {
    if (edge.source_node_index >= route.nodes.size() || edge.target_node_index >= route.nodes.size())
      return false;
    const auto& a = route.nodes[edge.source_node_index];
    const auto& b = route.nodes[edge.target_node_index];
    const auto [low, high] = std::minmax(a.routing_layer, b.routing_layer);
    if (low < 0 || static_cast<size_t>(high) >= technology.layers.size())
      return false;
    auto* layer = layout.get_layers()->find_layer(technology.layers[high].name);
    if (!layer || !layer->is_routing())
      return false;
    auto* segment = wire->add_segment();
    segment->set_layer(layer);
    segment->set_layer_as_new();
    segment->add_point(a.location.x_dbu, a.location.y_dbu);
    if (low == high) {
      if ((a.location.x_dbu == b.location.x_dbu) == (a.location.y_dbu == b.location.y_dbu))
        return false;
      segment->add_point(b.location.x_dbu, b.location.y_dbu);
    } else {
      if (high != low + 1 || a.location != b.location || static_cast<size_t>(low) >= technology.vias.size() || !technology.vias[low])
        return false;
      auto* via = layout.get_via_list()->find_via(technology.vias[low]->name);
      if (!via)
        return false;
      segment->set_is_via(true);
      segment->copy_via(via)->set_coordinate(a.location.x_dbu, a.location.y_dbu);
    }
  }
  return wire->get_num() != 0;
}

// The provisional timing search can omit movable cells and separately routed
// trees. Check the final pin ownership and all published branches together.
auto conflictingClockNet(idb::IdbDesign& design, const std::map<idb::IdbNet*, idb::IdbRegularWireList>& replacements, const ClockWireTechnology& technology)
    -> idb::IdbNet*
{
  namespace bg = boost::geometry;
  namespace bgi = bg::index;
  using Point = bg::model::point<int64_t, 2, bg::cs::cartesian>;
  using Box = bg::model::box<Point>;
  using Index = bgi::rtree<std::pair<Box, idb::IdbNet*>, bgi::quadratic<16>>;
  std::unordered_map<idb::IdbLayer*, Index> staged;
  for (const auto& entry : replacements) {
    auto* net = entry.first;
    net->for_each_segment([&](auto* segment) {
      const idb::IdbRoutingGeometry geometry(segment);
      for (const auto& [layer, r] : geometry.rectangles()) {
        staged[layer].insert({Box{{r.get_low_x(), r.get_low_y()}, {r.get_high_x(), r.get_high_y()}}, net});
      }
    });
  }
  std::unordered_map<idb::IdbLayer*, int64_t> margins;
  for (const auto& entry : staged) {
    auto* layer = entry.first;
    const auto it = std::ranges::find(technology.layers, layer->get_name(), &ClockWireLayer::name);
    if (it != technology.layers.end()) {
      margins[layer] = std::max(0, it->spacing_dbu.value_or(0) - 1);
    }
  }
  idb::IdbNet* conflict = nullptr;
  const auto check = [&](auto* object, idb::IdbNet* owner) {
    if (conflict || !object) {
      return;
    }
    const idb::IdbRoutingGeometry geometry(object);
    for (const auto& [layer, r] : geometry.rectangles()) {
      const auto found = staged.find(layer);
      if (found == staged.end()) {
        continue;
      }
      const auto m = margins[layer];
      const Box box{{r.get_low_x() - m, r.get_low_y() - m}, {r.get_high_x() + m, r.get_high_y() + m}};
      const auto query = bgi::intersects(box) && bgi::satisfies([&](const auto& item) { return item.second != owner; });
      const auto it = found->second.qbegin(query);
      if (it != found->second.qend()) {
        conflict = it->second;
        return;
      }
    }
  };
  for (auto* net : design.get_net_list()->get_net_list()) {
    net->for_each_segment([&](auto* segment) { check(segment, net); });
  }
  for (auto* net : design.get_special_net_list()->get_net_list()) {
    for (auto* wire : net->get_wire_list()->get_wire_list()) {
      for (auto* segment : wire->get_segment_list()) {
        check(segment, nullptr);
      }
    }
  }
  const auto checkPins = [&](idb::IdbPins* pins) {
    if (pins) {
      for (auto* pin : pins->get_pin_list()) {
        if (pin) {
          check(pin, pin->get_net());
        }
      }
    }
  };
  checkPins(design.get_io_pin_list());
  for (auto* inst : design.get_instance_list()->get_instance_list()) {
    checkPins(inst->get_pin_list());
  }
  return conflict;
}

auto ToIdbClockCellOrientation(CellOrientation facing) -> std::optional<idb::IdbOrient>
{
  switch (facing) {
    case CellOrientation::kN:
      return idb::IdbOrient::kN_R0;
    case CellOrientation::kS:
      return idb::IdbOrient::kS_R180;
    case CellOrientation::kE:
      return idb::IdbOrient::kE_R270;
    case CellOrientation::kW:
      return idb::IdbOrient::kW_R90;
    case CellOrientation::kFN:
      return idb::IdbOrient::kFN_MY;
    case CellOrientation::kFS:
      return idb::IdbOrient::kFS_MX;
    case CellOrientation::kFE:
      return idb::IdbOrient::kFE_MY90;
    case CellOrientation::kFW:
      return idb::IdbOrient::kFW_MX90;
  }
  return std::nullopt;
}
// Pre-existing pin identity. Raw iDB pin pointers are not stable across the write:
// updating an instance's cell master recreates its pins, so the snapshot records
// (instance, pin) names and re-resolves them whenever it reads or restores them.
struct ClockTreeIdbPinKey
{
  std::string inst_name;
  std::string pin_name;
};

struct ClockTreeIdbNetPins
{
  std::vector<ClockTreeIdbPinKey> io_pins;
  std::vector<ClockTreeIdbPinKey> inst_pins;
};

struct ClockTreeIdbMaterializationScope
{
  std::set<std::string> touched_net_names;
  std::set<std::string> clock_tree_inst_names;
  std::unordered_map<const Clock*, std::vector<Net*>> reachable_nets_by_clock;
};

using PendingClockNetWrites = std::unordered_set<idb::IdbNet*>;

struct ClockTreeIdbInstState
{
  std::string master;
  Point<int> origin;
  idb::IdbOrient orientation;
  idb::IdbPlacementStatus status;
  idb::IdbInstanceType type;
  std::map<std::string, std::pair<std::string, idb::IdbSpecialNet*>> pin_nets;
};

struct ClockTreeIdbSpecialPins
{
  std::vector<ClockTreeIdbPinKey> pins;
  std::vector<std::string> instances;
};

struct ClockTreeIdbPreexistingObjects
{
  std::set<std::string> net_names;
  std::unordered_set<std::string> routed_net_names;
  std::unordered_map<std::string, ClockTreeIdbNetPins> pins_by_net_name;
  std::set<std::string> inst_names;
  std::map<std::string, ClockTreeIdbInstState> inst_states;
  std::map<std::string, idb::IdbConnectType> net_types;
  std::map<idb::IdbSpecialNet*, ClockTreeIdbSpecialPins> special_pins;
};

auto AttachIdbPinToClockTreeNet(idb::IdbDesign* idb_design, idb::IdbNet* idb_net, idb::IdbPin* idb_pin) -> bool
{
  if (idb_design == nullptr || idb_net == nullptr || idb_pin == nullptr) {
    return false;
  }

  return idb_design->connectPinToNet(idb_pin, idb_net);
}

auto DetachIdbNetPins(idb::IdbDesign* idb_design, idb::IdbNet* idb_net) -> void
{
  if (idb_design == nullptr || idb_net == nullptr) {
    return;
  }
  idb_design->disconnectAllPinsFromNet(idb_net);
}

auto FindIdbInstPinByCtsPinName(idb::IdbInstance* idb_inst, const std::string& pin_name) -> idb::IdbPin*
{
  if (idb_inst == nullptr || idb_inst->get_pin_list() == nullptr || pin_name.empty()) {
    return nullptr;
  }
  for (auto* idb_pin : idb_inst->get_pin_list()->get_pin_list()) {
    if (idb_pin == nullptr) {
      continue;
    }
    if (idb_pin->get_pin_name() == pin_name) {
      return idb_pin;
    }
    auto* idb_term = idb_pin->get_term();
    if (idb_term != nullptr && idb_term->get_name() == pin_name) {
      return idb_pin;
    }
  }
  return nullptr;
}

auto ResolveIdbPin(idb::IdbDesign* idb_design, const ClockTreeIdbPinKey& key) -> idb::IdbPin*
{
  if (idb_design == nullptr || key.pin_name.empty()) {
    return nullptr;
  }
  if (key.inst_name.empty()) {
    auto* io_pin_list = idb_design->get_io_pin_list();
    return io_pin_list == nullptr ? nullptr : io_pin_list->find_pin(key.pin_name);
  }
  auto* inst_list = idb_design->get_instance_list();
  auto* idb_inst = inst_list == nullptr ? nullptr : inst_list->find_instance(key.inst_name);
  return FindIdbInstPinByCtsPinName(idb_inst, key.pin_name);
}

auto ResolveIdbPin(idb::IdbDesign* idb_design, const Pin* pin) -> idb::IdbPin*
{
  if (pin == nullptr) {
    return nullptr;
  }
  const auto* inst = pin->get_inst();
  return ResolveIdbPin(idb_design, ClockTreeIdbPinKey{inst == nullptr ? std::string{} : inst->get_name(), pin->get_name()});
}

// A placement status only counts as resolved when it names where the instance really is.
// kNone, kUnplaced and kMax all mean the design has not placed it yet, so the clock tree still
// has to: those are the only cases where CTS may choose a coordinate.
auto IsIdbPlacementResolved(idb::IdbPlacementStatus status) -> bool
{
  return status == idb::IdbPlacementStatus::kFixed || status == idb::IdbPlacementStatus::kCover || status == idb::IdbPlacementStatus::kPlaced;
}

auto CollectClockTreeIdbNetPins(idb::IdbNet* idb_net) -> ClockTreeIdbNetPins
{
  ClockTreeIdbNetPins pins;
  if (idb_net == nullptr) {
    return pins;
  }
  if (idb_net->get_io_pins() != nullptr) {
    for (auto* io_pin : idb_net->get_io_pins()->get_pin_list()) {
      if (io_pin != nullptr) {
        pins.io_pins.push_back(ClockTreeIdbPinKey{.inst_name = {}, .pin_name = io_pin->get_pin_name()});
      }
    }
  }
  if (idb_net->get_instance_pin_list() != nullptr) {
    for (auto* inst_pin : idb_net->get_instance_pin_list()->get_pin_list()) {
      if (inst_pin == nullptr || inst_pin->get_instance() == nullptr) {
        continue;
      }
      pins.inst_pins.push_back(ClockTreeIdbPinKey{.inst_name = inst_pin->get_instance()->get_name(), .pin_name = inst_pin->get_pin_name()});
    }
  }
  return pins;
}

}  // namespace

class Wrapper::CtsClockIdbWriter
{
 public:
  CtsClockIdbWriter(Wrapper& wrapper, Design& design) : _wrapper(&wrapper), _design(&design) {}

  auto writeClocksDetailed(const std::vector<Clock*>& clocks, const ClockWireTechnology* technology, std::span<const FastStaParasiticNetFact> routes)
      -> WrapperWriteSummary
  {
    WrapperWriteSummary result;
    if (!validateIdbWriteBoundary(result) || !rebuildAndValidateClockDAG(result)) {
      return result;
    }

    auto scope = collectClockTreeIdbMaterializationScope(clocks);
    if (scope.touched_net_names.empty() && !clocks.empty()) {
      result.success = false;
      result.reason = "invalid_clock_dag";
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization found no reachable clock nets: ", _design->get_clock_dag().get_status());
      return result;
    }
    for (const auto& route : routes) {
      auto* net = _wrapper->_idb_design->get_net_list()->find_net(route.net_name);
      if (!net || !net->has_special_wires() || !scope.touched_net_names.contains(route.net_name) || _wrapper->isPreexistingRoutedNet(route.net_name)
          || _replacement.contains(net))
        continue;
      if (!technology || !_wrapper->_idb_layout
          || !stageClockWire(*_wrapper->_idb_layout, *technology, route, _replacement.try_emplace(net, net).first->second)) {
        result.reason = "invalid_layered_clock_route";
        result.failed_net = route.net_name;
        return result;
      }
    }
    const auto restore_data = captureClockTreeIdbPreexistingObjects(scope);
    if (!validateSourceEdits(scope, restore_data)) {
      result.reason = "clock_source_edit_manifest_conflict";
      return result;
    }
    if (!validateRoutedBoundary(clocks, scope, restore_data, result)) {
      CTSLOG.warn(Loc::current(), "CTS iDB writeback preflight rejected changes to routed net \"", result.failed_net, "\": ", result.reason, ".");
      return result;
    }
    // Pin binding pointers can be invalidated by replacing a master or
    // removing an original object. Always resolve clock objects by name.
    if (!restore_data.inst_states.empty()) {
      _wrapper->clearCtsBindings();
    }

    for (auto* clock : clocks) {
      if (clock == nullptr) {
        continue;
      }
      if (!writeClockToIdb(*clock, scope, restore_data)) {
        result.success = false;
        result.failed_clock = clock->get_clock_name();
        result.failed_net = _failed_net_name.empty() ? clock->get_clock_net_name() : _failed_net_name;
        result.reason = _failure_reason.empty() ? "write_clock_failed" : _failure_reason;
        result.idb_clock_tree_restored = restorePreexistingClockTreeIdbObjects(scope, restore_data);
        CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for clock \"", result.failed_clock, "\", net \"", result.failed_net,
                    "\": ", _failure_reason.empty() ? result.reason : _failure_reason,
                    "; prior iDB state restored=", result.idb_clock_tree_restored ? "true" : "false", ".");
        return result;
      }
    }

    for (const auto& [name, edit] : _design->preexisting_clock_edits().inst_edits) {
      if (!edit.placement_only) {
        continue;
      }
      const auto orientation = edit.new_orientation ? ToIdbClockCellOrientation(*edit.new_orientation) : std::nullopt;
      if (!orientation
          || !_wrapper->_idb_design->placeInstance(name, edit.new_location.get_x(), edit.new_location.get_y(), *orientation,
                                                   idb::IdbPlacementStatus::kPlaced)) {
        result.reason = "clock_gate_neighbor_placement_failed";
        result.idb_clock_tree_restored = restorePreexistingClockTreeIdbObjects(scope, restore_data);
        return result;
      }
    }

    if (!validateResizedGateBindings() || !restoreSpecialPinOrder(restore_data, true)) {
      result.reason = "clock_gate_resize_pin_membership_changed";
      result.idb_clock_tree_restored = restorePreexistingClockTreeIdbObjects(scope, restore_data);
      return result;
    }
    if (const auto dropped = findDroppedPreexistingPin(scope, restore_data, _wrapper->_idb_design); dropped.has_value()) {
      result.success = false;
      result.failed_clock = findClockOwningNet(scope, dropped->first);
      result.failed_net = dropped->first;
      result.reason = "clock_tree_preexisting_pin_dropped:" + dropped->first + ":" + dropped->second;
      result.idb_clock_tree_restored = restorePreexistingClockTreeIdbObjects(scope, restore_data);
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization dropped pre-existing pin \"", dropped->second, "\" of net \"", dropped->first,
                  "\"; prior iDB state restored=", result.idb_clock_tree_restored ? "true" : "false", ".");
      return result;
    }

    const auto swap_routes = [&] {
      for (auto& [net, wires] : _replacement)
        net->get_wire_list()->get_wire_list().swap(wires.get_wire_list());
    };
    swap_routes();
    for (const auto& [net, wires] : _replacement) {
      if (!net->checkConnection()) {
        result.reason = "disconnected_layered_clock_route";
        result.failed_net = net->get_net_name();
        swap_routes();
        result.idb_clock_tree_restored = restorePreexistingClockTreeIdbObjects(scope, restore_data);
        return result;
      }
    }
    if (!_replacement.empty()) {
      if (auto* net = conflictingClockNet(*_wrapper->_idb_design, _replacement, *technology)) {
        result.reason = "conflicting_layered_clock_route";
        result.failed_net = net->get_net_name();
        swap_routes();
        result.idb_clock_tree_restored = restorePreexistingClockTreeIdbObjects(scope, restore_data);
        return result;
      }
    }
    if (!removeAbsorbedObjects()) {
      swap_routes();
      result.success = false;
      result.reason = "clock_source_absorption_write_failed";
      result.idb_clock_tree_restored = restorePreexistingClockTreeIdbObjects(scope, restore_data);
      return result;
    }
    result.success = true;
    result.idb_clock_tree_restored = false;
    auto* idb_inst_list = _wrapper->_idb_design->get_instance_list();
    auto* idb_net_list = _wrapper->_idb_design->get_net_list();
    result.inserted_inst_count = static_cast<std::size_t>(std::ranges::count_if(scope.clock_tree_inst_names, [&](const std::string& inst_name) -> bool {
      return !restore_data.inst_names.contains(inst_name) && idb_inst_list->find_instance(inst_name) != nullptr;
    }));
    result.inserted_net_count = static_cast<std::size_t>(std::ranges::count_if(scope.touched_net_names, [&](const std::string& net_name) -> bool {
      return !restore_data.net_names.contains(net_name) && idb_net_list->find_net(net_name) != nullptr;
    }));
    return result;
  }

 private:
  auto validateIdbWriteBoundary(WrapperWriteSummary& result) -> bool
  {
    if (!_wrapper->is_design_ready() || _wrapper->_idb_design->get_net_list() == nullptr || _wrapper->_idb_design->get_instance_list() == nullptr) {
      result.success = false;
      result.reason = "idb_design_not_ready";
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed: iDB design, net list, or inst list is not ready.");
      return false;
    }
    return true;
  }

  auto rebuildAndValidateClockDAG(WrapperWriteSummary& result) -> bool
  {
    if (_design->rebuildClockDAG()) {
      return true;
    }
    result.success = false;
    result.reason = "invalid_clock_dag";
    CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization rejected an invalid clock DAG: ", _design->get_clock_dag().get_status());
    return false;
  }

  auto collectClockTreeIdbMaterializationScope(const std::vector<Clock*>& clocks) const -> ClockTreeIdbMaterializationScope
  {
    ClockTreeIdbMaterializationScope scope;
    const auto& clock_dag = _design->get_clock_dag();
    for (auto* clock : clocks) {
      if (clock == nullptr) {
        continue;
      }
      auto reachable_nets = clock_dag.reachableNets(clock);
      for (auto* net : reachable_nets) {
        const auto net_name = getClockTreeNetName(*clock, net);
        if (!net_name.empty()) {
          scope.touched_net_names.insert(net_name);
        }
      }
      scope.reachable_nets_by_clock[clock] = std::move(reachable_nets);

      for (auto* inst : clock->get_insts()) {
        if (inst != nullptr && !inst->get_name().empty()) {
          scope.clock_tree_inst_names.insert(inst->get_name());
        }
      }
    }
    return scope;
  }

  auto captureClockTreeIdbPreexistingObjects(const ClockTreeIdbMaterializationScope& scope) -> ClockTreeIdbPreexistingObjects
  {
    ClockTreeIdbPreexistingObjects restore_data;
    auto* idb_net_list = _wrapper->_idb_design->get_net_list();
    auto* idb_inst_list = _wrapper->_idb_design->get_instance_list();

    const auto& edits = _design->preexisting_clock_edits();
    std::set<std::string> net_names_to_capture = scope.touched_net_names;
    net_names_to_capture.insert(edits.absorbed_preexisting_net_names.begin(), edits.absorbed_preexisting_net_names.end());
    const auto capture_inst = [&](const std::string& name) -> void {
      auto* inst = idb_inst_list->find_instance(name);
      if (inst == nullptr || inst->get_cell_master() == nullptr || inst->get_coordinate() == nullptr) {
        return;
      }
      ClockTreeIdbInstState state{
          .master = inst->get_cell_master()->get_name(),
          .origin = {inst->get_coordinate()->get_x(), inst->get_coordinate()->get_y()},
          .orientation = inst->get_orient(),
          .status = inst->get_status(),
          .type = inst->get_type(),
          .pin_nets = {},
      };
      for (auto* pin : inst->get_pin_list()->get_pin_list()) {
        if (pin == nullptr) {
          continue;
        }
        auto* net = pin->get_net();
        const auto net_name = net == nullptr ? std::string{} : net->get_net_name();
        if (net != nullptr) {
          net_names_to_capture.insert(net_name);
        }
        state.pin_nets.emplace(pin->get_pin_name(), std::pair{net_name, pin->get_special_net()});
      }
      restore_data.inst_states.emplace(name, std::move(state));
    };
    for (const auto& [name, edit] : edits.inst_edits) {
      capture_inst(name);
      if (edit.resize_input.empty() || !restore_data.inst_states.contains(name)) {
        continue;
      }
      for (const auto& [pin, nets] : restore_data.inst_states.at(name).pin_nets) {
        auto* special = nets.second;
        if (special == nullptr || restore_data.special_pins.contains(special)) {
          continue;
        }
        ClockTreeIdbSpecialPins order;
        for (auto* member : special->get_instance_pin_list()->get_pin_list()) {
          if (member != nullptr && member->get_instance() != nullptr) {
            order.pins.push_back({.inst_name = member->get_instance()->get_name(), .pin_name = member->get_pin_name()});
          }
        }
        for (auto* instance : special->get_instance_list()->get_instance_list()) {
          if (instance != nullptr) {
            order.instances.push_back(instance->get_name());
          }
        }
        restore_data.special_pins.emplace(special, std::move(order));
      }
    }
    for (const auto& [name, edit] : edits.absorbed_insts) {
      capture_inst(name);
    }
    for (const auto& name : scope.clock_tree_inst_names) {
      auto* idb_inst = idb_inst_list->find_instance(name);
      if (idb_inst == nullptr) {
        continue;
      }
      restore_data.inst_names.insert(name);
      const auto* inst = _design->findInst(name);
      if (inst == nullptr || inst->is_clock_gate() || restore_data.inst_states.contains(name)) {
        continue;
      }
      const bool changing_master = idb_inst->get_cell_master() != nullptr && idb_inst->get_cell_master()->get_name() != inst->get_cell_master();
      if (!IsIdbPlacementResolved(idb_inst->get_status()) || (changing_master && idb_inst->get_type() == idb::IdbInstanceType::kTiming)) {
        capture_inst(name);
      }
    }
    for (const auto& net_name : net_names_to_capture) {
      auto* idb_net = idb_net_list->find_net(net_name);
      if (idb_net == nullptr) {
        continue;
      }
      restore_data.net_names.insert(net_name);
      if (!_replacement.contains(idb_net) && _wrapper->hasPreexistingNetRouting(net_name)) {
        restore_data.routed_net_names.insert(net_name);
      }
      restore_data.net_types.emplace(net_name, idb_net->get_connect_type());
      restore_data.pins_by_net_name[net_name] = CollectClockTreeIdbNetPins(idb_net);
    }
    return restore_data;
  }

  auto validateRoutedBoundary(const std::vector<Clock*>& clocks, const ClockTreeIdbMaterializationScope& scope, const ClockTreeIdbPreexistingObjects& original,
                              WrapperWriteSummary& result) const -> bool
  {
    if (original.routed_net_names.empty()) {
      return true;
    }
    auto* idb_design = _wrapper->_idb_design;
    for (const auto* clock : clocks) {
      if (clock == nullptr) {
        continue;
      }
      for (const auto* net : scope.reachable_nets_by_clock.at(clock)) {
        const auto name = getClockTreeNetName(*clock, net);
        const bool routed = original.routed_net_names.contains(name);
        std::unordered_set<idb::IdbPin*> expected;
        if (routed) {
          const auto& pins = original.pins_by_net_name.at(name);
          for (const auto* group : {&pins.io_pins, &pins.inst_pins}) {
            for (const auto& key : *group) {
              expected.insert(ResolveIdbPin(idb_design, key));
            }
          }
        }
        const auto match_pin = [&](const Pin* pin) -> bool {
          auto* resolved = ResolveIdbPin(idb_design, pin);
          if (routed) {
            return resolved != nullptr && expected.erase(resolved) == 1U;
          }
          auto* source_net = resolved == nullptr ? nullptr : resolved->get_net();
          if (source_net != nullptr && original.routed_net_names.contains(source_net->get_net_name())) {
            result.failed_net = source_net->get_net_name();
            return false;
          }
          return true;
        };
        if (!match_pin(net->get_driver()) || !std::ranges::all_of(net->get_loads(), match_pin) || !std::ranges::all_of(net->get_ignore_loads(), match_pin)
            || !expected.empty()) {
          result.failed_clock = clock->get_clock_name();
          if (result.failed_net.empty()) {
            result.failed_net = name;
          }
          result.reason = "clock_tree_routed_preexisting_net_rewire_forbidden";
          return false;
        }
      }
    }
    for (const auto& [name, state] : original.inst_states) {
      for (const auto& [pin, nets] : state.pin_nets) {
        if (original.routed_net_names.contains(nets.first)) {
          result.failed_net = nets.first;
          result.failed_clock = findClockOwningNet(scope, nets.first);
          result.reason = "clock_tree_routed_preexisting_inst_edit_forbidden";
          return false;
        }
      }
    }
    return true;
  }

  auto clockGateResizeAuthorized(const std::string& name) const -> bool
  {
    const auto& receipts = _design->preexisting_clock_edits().gate_resizes;
    return std::ranges::any_of(
        receipts, [&](const auto& receipt) -> bool { return std::ranges::find(receipt.resized_instances, name) != receipt.resized_instances.end(); });
  }

  auto isProtectedGateArc(const ClockPropagationArc& arc, const std::string& original_master) const -> bool
  {
    return arc.input_pin != nullptr && arc.output_pin != nullptr
           && (arc.kind == ClockPropagationKind::kClockGate
               || (arc.kind == ClockPropagationKind::kClockMux && !arc.mode_selected_mux
                   && _wrapper->queryCombinationalClockGate(original_master, arc.input_pin->get_name(), arc.output_pin->get_name())));
  }

  auto isProtectedGate(const Inst& inst, const std::string& original_master) const -> bool
  {
    if (inst.is_clock_gate()) {
      return true;
    }
    for (const auto* clock : _design->get_clocks()) {
      const auto* arc = clock == nullptr ? nullptr : clock->findPropagationArc(&inst);
      if (arc != nullptr && isProtectedGateArc(*arc, original_master)) {
        return true;
      }
    }
    return false;
  }

  auto validatesGateResizeChain(const ClockGateResizeReceipt& receipt) const -> bool
  {
    const auto* inst = _design->findInst(receipt.gate);
    auto* original = _wrapper->_idb_design->get_instance_list()->find_instance(receipt.gate);
    if (receipt.resized_instances.empty() || inst == nullptr || original == nullptr || original->get_cell_master() == nullptr) {
      return false;
    }
    const auto& edits = _design->preexisting_clock_edits().inst_edits;
    for (const auto* clock : _design->get_clocks()) {
      const auto* gate = clock == nullptr ? nullptr : clock->findPropagationArc(inst);
      if (gate == nullptr || gate->origin != ClockPropagationOrigin::kTracedInput || !isProtectedGateArc(*gate, original->get_cell_master()->get_name())) {
        continue;
      }
      std::map<std::string, const ClockPropagationArc*> chain{{receipt.gate, gate}};
      const auto* stage = gate;
      while (const auto* net = stage->input_pin->get_net()) {
        const auto* driver = net->get_driver();
        stage = clock->findPropagationArc(driver);
        if (stage == nullptr || driver != stage->output_pin || stage->inst == nullptr || stage->input_pin == nullptr
            || stage->origin != ClockPropagationOrigin::kTracedInput
            || (stage->kind != ClockPropagationKind::kBuffer && stage->kind != ClockPropagationKind::kInverter)
            || !chain.try_emplace(stage->inst->get_name(), stage).second) {
          break;
        }
      }
      if (std::ranges::all_of(receipt.resized_instances, [&](const auto& name) {
            const auto arc = chain.find(name);
            const auto edit = edits.find(name);
            return arc != chain.end() && edit != edits.end() && edit->second.resize_input == arc->second->input_pin->get_name()
                   && edit->second.resize_output == arc->second->output_pin->get_name();
          })) {
        return true;
      }
    }
    return false;
  }

  auto validateResizedGateBindings() const -> bool
  {
    const auto& edits = _design->preexisting_clock_edits();
    for (const auto& receipt : edits.gate_resizes) {
      for (const auto& name : receipt.resized_instances) {
        const auto& edit = edits.inst_edits.at(name);
        auto* idb_inst = _wrapper->_idb_design->get_instance_list()->find_instance(name);
        if (idb_inst == nullptr || idb_inst->get_cell_master() == nullptr || idb_inst->get_cell_master()->get_name() != edit.new_master
            || idb_inst->get_pin_list()->get_pin_list().size() != edit.resize_pin_bindings.size()) {
          return false;
        }
        for (const auto& [port, binding] : edit.resize_pin_bindings) {
          auto* idb_pin = idb_inst->get_pin_list()->find_pin(port);
          const auto* pin = _design->findPin(name + "/" + port);
          const auto expected = pin != nullptr && pin->get_net() != nullptr ? pin->get_net()->get_name() : binding.net;
          auto* net = idb_pin == nullptr ? nullptr : idb_pin->get_net();
          auto* special = idb_pin == nullptr ? nullptr : idb_pin->get_special_net();
          if (idb_pin == nullptr || (net == nullptr ? "" : net->get_net_name()) != expected
              || (special == nullptr ? "" : special->get_net_name()) != binding.special_net
              || (net != nullptr
                  && std::ranges::find(net->get_instance_pin_list()->get_pin_list(), idb_pin) == net->get_instance_pin_list()->get_pin_list().end())
              || (special != nullptr
                  && std::ranges::find(special->get_instance_pin_list()->get_pin_list(), idb_pin) == special->get_instance_pin_list()->get_pin_list().end())) {
            return false;
          }
        }
      }
    }
    return true;
  }

  auto validateSourceEdits(const ClockTreeIdbMaterializationScope& scope, const ClockTreeIdbPreexistingObjects& original) const -> bool
  {
    const auto& edits = _design->preexisting_clock_edits();
    std::set<std::string> certified;
    const auto validate_neighbor = [&](const std::string& name) {
      const auto found = edits.inst_edits.find(name);
      auto* original_inst = _wrapper->_idb_design->get_instance_list()->find_instance(name);
      if (!certified.insert(name).second || found == edits.inst_edits.end() || original_inst == nullptr || original_inst->get_cell_master() == nullptr
          || !original_inst->get_cell_master()->is_core() || _design->dont_touch_insts().contains(name) || _design->size_only_insts().contains(name)) {
        return false;
      }
      const auto& edit = found->second;
      auto live = edit;
      if (!edit.placement_only || edit.original_master != edit.new_master || edit.original_orientation != edit.new_orientation
          || edit.original_location == edit.new_location || edit.original_location.get_y() != edit.new_location.get_y()
          || !_wrapper->captureClockResizePinBindings(live) || live.resize_pin_bindings != edit.resize_pin_bindings
          || std::ranges::any_of(edit.resize_pin_bindings, [&](const auto& pin) { return _design->dont_touch_nets().contains(pin.second.net); })) {
        return false;
      }
      return true;
    };
    for (const auto& [name, edit] : edits.inst_edits) {
      if (edit.slot_width_dbu != 0
          && (_design->findInst(name) != nullptr || !validate_neighbor(name)
              || std::abs(static_cast<int64_t>(edit.new_location.get_x()) - edit.original_location.get_x()) > edit.slot_width_dbu)) {
        return false;
      }
    }
    for (const auto& receipt : edits.gate_resizes) {
      if (!validatesGateResizeChain(receipt)) {
        return false;
      }
      for (const auto& move : receipt.buffer_moves) {
        const auto* inst = _design->findInst(move.inst_name);
        const bool synthesized_buffer = std::ranges::any_of(_design->get_clocks(), [&](const auto* clock) {
          const auto* stage = clock == nullptr ? nullptr : clock->findPropagationArc(inst);
          return stage != nullptr && stage->origin == ClockPropagationOrigin::kSynthesized && stage->kind == ClockPropagationKind::kBuffer;
        });
        if (inst == nullptr || original.inst_names.contains(move.inst_name) || !scope.clock_tree_inst_names.contains(move.inst_name)
            || inst->get_cell_master() != move.master || inst->get_location() != move.new_origin || inst->get_orientation() != move.orientation
            || move.new_origin == move.original_origin || inst->is_size_only() || !synthesized_buffer
            || !JudgeInstEdit(*inst, InstEditAction::kMove, {.constraints_unresolved = !_design->edit_constraints_resolved()}).allowed
            || move.pin_nets.size() != inst->get_pins().size()) {
          return false;
        }
        for (const auto& [port, net] : move.pin_nets) {
          const auto* pin = _design->findPin(move.inst_name + "/" + port);
          if (pin == nullptr || pin->get_net() == nullptr || pin->get_net()->get_name() != net || _design->dont_touch_nets().contains(net)
              || _wrapper->isPreexistingRoutedNet(net)) {
            return false;
          }
        }
      }
      for (const auto& name : receipt.moved_neighbors) {
        if (!validate_neighbor(name)) {
          return false;
        }
      }
      for (const auto& name : receipt.resized_instances) {
        const auto found = edits.inst_edits.find(name);
        const auto* inst = _design->findInst(name);
        if (!certified.insert(name).second || found == edits.inst_edits.end() || inst == nullptr) {
          return false;
        }
        const auto& edit = found->second;
        const auto action = name == receipt.gate ? InstEditAction::kResizeClockGate : InstEditAction::kResize;
        auto live = edit;
        if (edit.resize_input.empty() || edit.resize_output.empty() || edit.original_master == edit.new_master || inst->is_size_only()
            || edit.original_orientation != edit.new_orientation || (name == receipt.gate && !isProtectedGate(*inst, edit.original_master))
            || !JudgeInstEdit(*inst, action, {.constraints_unresolved = !_design->edit_constraints_resolved()}).allowed
            || !_wrapper->captureClockResizePinBindings(live) || live.resize_pin_bindings != edit.resize_pin_bindings
            || std::ranges::any_of(edit.resize_pin_bindings,
                                   [&](const auto& entry) -> bool { return _design->dont_touch_nets().contains(entry.second.net); })) {
          return false;
        }
        const auto compatible = _wrapper->queryClockResizeMasters(edit.original_master, edit.resize_input, edit.resize_output);
        if (std::ranges::find(compatible, edit.new_master) == compatible.end()) {
          return false;
        }
      }
    }
    for (const auto& [name, edit] : edits.inst_edits) {
      if ((edit.placement_only || !edit.resize_input.empty() || !edit.resize_pin_bindings.empty()) && !certified.contains(name)) {
        return false;
      }
      if (edit.placement_only) {
        continue;
      }
      const auto state = original.inst_states.find(name);
      const auto* inst = _design->findInst(name);
      if (state == original.inst_states.end() || inst == nullptr || !scope.clock_tree_inst_names.contains(name) || state->second.master != edit.original_master
          || state->second.origin != edit.original_location || state->second.status == idb::IdbPlacementStatus::kFixed
          || state->second.status == idb::IdbPlacementStatus::kCover
          || (edit.original_orientation && ToIdbClockCellOrientation(*edit.original_orientation) != state->second.orientation)
          || inst->get_cell_master() != edit.new_master || inst->get_location() != edit.new_location || inst->get_orientation() != edit.new_orientation) {
        return false;
      }
    }
    for (const auto& [name, edit] : edits.absorbed_insts) {
      const auto state = original.inst_states.find(name);
      if (state == original.inst_states.end() || _design->findInst(name) != nullptr || scope.clock_tree_inst_names.contains(name)
          || state->second.status == idb::IdbPlacementStatus::kFixed || state->second.status == idb::IdbPlacementStatus::kCover) {
        return false;
      }
      for (const auto& [pin, nets] : state->second.pin_nets) {
        const auto special = nets.second == nullptr ? idb::IdbConnectType::kNone : nets.second->get_connect_type();
        auto full_pin_name = name;
        full_pin_name.append("/").append(pin);
        if (original.routed_net_names.contains(nets.first) || (!nets.first.empty() && !edit.pin_names.contains(full_pin_name))
            || (nets.second != nullptr && special != idb::IdbConnectType::kPower && special != idb::IdbConnectType::kGround)) {
          return false;
        }
      }
    }
    for (const auto& name : edits.absorbed_preexisting_net_names) {
      auto* net = _wrapper->_idb_design->get_net_list()->find_net(name);
      if (net == nullptr || net->has_special_def_section() || net->has_special_wires() || scope.touched_net_names.contains(name)
          || _design->findNet(name) != nullptr || original.routed_net_names.contains(name)) {
        return false;
      }
    }
    for (const auto& name : edits.rewired_preexisting_net_names) {
      if (edits.absorbed_preexisting_net_names.contains(name)) {
        continue;
      }
      auto* net = _wrapper->_idb_design->get_net_list()->find_net(name);
      if (net == nullptr || _design->findNet(name) == nullptr || _wrapper->isPreexistingRoutedNet(name)) {
        return false;
      }
    }
    return true;
  }

  auto removeAbsorbedObjects() -> bool
  {
    auto* idb_design = _wrapper->_idb_design;
    const auto& edits = _design->preexisting_clock_edits();
    for (const auto& [name, edit] : edits.absorbed_insts) {
      if (!idb_design->removeInstanceSafe(name)) {
        return false;
      }
    }
    for (const auto& name : edits.absorbed_preexisting_net_names) {
      auto* net = idb_design->get_net_list()->find_net(name);
      if (net == nullptr || net->get_pin_number() != 0 || !idb_design->removeNetSafe(name)) {
        return false;
      }
    }
    return true;
  }

  auto writeClockToIdb(Clock& clock, const ClockTreeIdbMaterializationScope& scope, const ClockTreeIdbPreexistingObjects& restore_data) -> bool
  {
    if (!writeClockTreeInstsToIdb(clock, restore_data)) {
      if (_failed_net_name.empty()) {
        _failed_net_name = clock.get_clock_net_name();
      }
      return false;
    }

    const auto reachable_iter = scope.reachable_nets_by_clock.find(&clock);
    if (reachable_iter == scope.reachable_nets_by_clock.end() || reachable_iter->second.empty()) {
      _failed_net_name = clock.get_clock_net_name();
      _failure_reason = "no_reachable_clock_nets";
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for clock \"", clock.get_clock_name(), "\": no reachable ClockDAG nets.");
      return false;
    }

    auto pending = collectPendingClockNetWrites(clock, scope, restore_data, reachable_iter->second);
    for (auto* net : reachable_iter->second) {
      if (net == nullptr) {
        continue;
      }
      if (restore_data.routed_net_names.contains(getClockTreeNetName(clock, net))) {
        continue;
      }
      auto* idb_net = findOrCreateClockTreeIdbNet(net, clock.get_clock_net_name());
      pending.erase(idb_net);
      if (idb_net == nullptr || !rewriteClockTreeIdbNetPins(idb_net, net, scope, pending)) {
        if (_failed_net_name.empty()) {
          _failed_net_name = getClockTreeNetName(clock, net);
        }
        return false;
      }
    }
    return true;
  }

  auto collectPendingClockNetWrites(const Clock& clock, const ClockTreeIdbMaterializationScope& scope, const ClockTreeIdbPreexistingObjects& restore_data,
                                    const std::vector<Net*>& nets) const -> PendingClockNetWrites
  {
    PendingClockNetWrites pending;
    // Shared clock nets can be written by more than one clock. In that
    // transaction keep each clock's original order of pin disconnections.
    if (scope.reachable_nets_by_clock.size() != 1U) {
      return pending;
    }
    auto* design = _wrapper->_idb_design;
    for (auto* net : nets) {
      const auto name = getClockTreeNetName(clock, net);
      const auto captured = restore_data.pins_by_net_name.find(name);
      if (captured == restore_data.pins_by_net_name.end() || restore_data.routed_net_names.contains(name)) {
        continue;
      }
      auto* idb_net = design->get_net_list()->find_net(name);
      const auto bound = _wrapper->_cts2idb_net_map.find(net);
      if (idb_net == nullptr || (bound != _wrapper->_cts2idb_net_map.end() && bound->second != idb_net)) {
        continue;
      }
      // Verify the pin lists still match the rollback snapshot after
      // instance writes, which can replace a master's physical pins.
      const auto fully_captured = [&](idb::IdbPins* pins, const std::vector<ClockTreeIdbPinKey>& keys) -> bool {
        if (pins == nullptr || pins->get_pin_list().size() != keys.size()) {
          return false;
        }
        // Replacing a master can reconnect its pin at the end of the old
        // net's roster. Check membership independently of that ordering.
        const auto& members = pins->get_pin_list();
        if (std::ranges::equal(members, keys, [&](idb::IdbPin* pin, const ClockTreeIdbPinKey& key) {
              return pin != nullptr && pin->get_net() == idb_net && ResolveIdbPin(design, key) == pin;
            })) {
          return true;
        }
        std::unordered_set<idb::IdbPin*> unmatched(members.begin(), members.end());
        return std::ranges::all_of(keys,
                                   [&](const ClockTreeIdbPinKey& key) {
                                     auto* pin = ResolveIdbPin(design, key);
                                     return pin != nullptr && pin->get_net() == idb_net && unmatched.erase(pin) == 1U;
                                   })
               && unmatched.empty();
      };
      if (fully_captured(idb_net->get_io_pins(), captured->second.io_pins) && fully_captured(idb_net->get_instance_pin_list(), captured->second.inst_pins)) {
        pending.insert(idb_net);
      }
    }
    return pending;
  }

  auto writeClockTreeInstsToIdb(Clock& clock, const ClockTreeIdbPreexistingObjects& restore_data) -> bool
  {
    for (auto* inst : clock.get_insts()) {
      if (inst == nullptr) {
        continue;
      }
      if (createOrUpdateClockTreeInst(inst, restore_data) == nullptr) {
        _failure_reason = "create_or_update_clock_tree_inst_failed";
        _failed_net_name = clock.get_clock_net_name();
        return false;
      }
    }
    return true;
  }

  // CTS owns where a clock-tree object sits and nothing else about an object the design
  // already had. A pre-existing instance that is already placed therefore keeps its
  // orientation, its placement status, its instance type and its coordinate untouched: a
  // fixed pad stays fixed and a mirrored cell stays mirrored, because re-declaring those
  // attributes would silently discard constraints the input DEF carried. An unplaced
  // instance is the opposite case, the clock tree still has to route through it, so placing
  // it completes the input rather than editing it.
  auto queryCanonicalClockTreeOrientation(const Inst& inst) const -> std::optional<idb::IdbOrient>
  {
    const auto facing = inst.get_orientation();
    const auto& pins = inst.get_pins();
    if (!facing.has_value() || pins.size() != 2U || pins[0] == nullptr || pins[1] == nullptr)
      return std::nullopt;
    const auto input = std::ranges::find(pins, PinType::kIn, &Pin::get_type);
    const auto output = std::ranges::find(pins, PinType::kOut, &Pin::get_type);
    if (input == pins.end() || output == pins.end())
      return std::nullopt;
    const auto master_geometry = _wrapper->queryClockBufferGeometry(inst.get_cell_master(), (*input)->get_name(), (*output)->get_name());
    const auto geometry = master_geometry.has_value() ? OrientClockCellGeometry(*master_geometry, *facing) : std::nullopt;
    if (!geometry.has_value())
      return std::nullopt;
    const auto matches = [&](const Point<int>& offset, const Point<int>& actual) -> bool {
      return static_cast<std::int64_t>(inst.get_location().get_x()) + offset.get_x() == actual.get_x()
             && static_cast<std::int64_t>(inst.get_location().get_y()) + offset.get_y() == actual.get_y();
    };
    if (!matches(geometry->input_offset_dbu, (*input)->get_location()) || !matches(geometry->output_offset_dbu, (*output)->get_location()))
      return std::nullopt;
    return ToIdbClockCellOrientation(*facing);
  }

  auto applyClockTreeInstPlacement(idb::IdbInstance* idb_inst, Inst* inst, const ClockTreeIdbPreexistingObjects& restore_data) -> bool
  {
    if (idb_inst == nullptr || inst == nullptr) {
      return false;
    }
    const bool preexisting = restore_data.inst_names.contains(inst->get_name());
    const auto edit = _design->preexisting_clock_edits().inst_edits.find(inst->get_name());
    const bool authorized = edit != _design->preexisting_clock_edits().inst_edits.end();
    if (preexisting && !authorized && IsIdbPlacementResolved(idb_inst->get_status())) {
      auto* origin = idb_inst->get_coordinate();
      return origin != nullptr && origin->get_x() == inst->get_location().get_x() && origin->get_y() == inst->get_location().get_y()
             && (!inst->get_orientation() || ToIdbClockCellOrientation(*inst->get_orientation()) == idb_inst->get_orient());
    }
    auto orient = idb_inst->get_orient() == idb::IdbOrient::kNone ? idb::IdbOrient::kN_R0 : idb_inst->get_orient();
    if (authorized) {
      const auto geometry = _wrapper->queryCellMasterGeometry(inst->get_cell_master());
      const auto facing = inst->get_orientation();
      if (!geometry || !facing) {
        return false;
      }
      const auto oriented = geometry->oriented(*facing);
      if (!oriented || !std::ranges::all_of(inst->get_pins(), [&](const auto* pin) -> bool {
            return pin != nullptr && oriented->signal_pin_offsets.contains(pin->get_name())
                   && pin->get_location() == inst->get_location() + oriented->signal_pin_offsets.at(pin->get_name());
          })) {
        return false;
      }
      const auto fence_rects = _wrapper->queryInstFenceRects(inst->get_name());
      if (!fence_rects.has_value()) {
        return false;
      }
      if (!fence_rects->empty()) {
        const Rect<int> placed_bounds(inst->get_location().get_x(), inst->get_location().get_y(), inst->get_location().get_x() + oriented->footprint.width_dbu,
                                      inst->get_location().get_y() + oriented->footprint.height_dbu);
        if (!RectContainedInRectUnion(placed_bounds, *fence_rects)) {
          return false;
        }
      }
      const auto normalized_orientation = ToIdbClockCellOrientation(*facing);
      if (!normalized_orientation) {
        return false;
      }
      orient = *normalized_orientation;
    } else if (inst->get_pin_geometry() == InstPinGeometry::kMaster) {
      const auto canonical = queryCanonicalClockTreeOrientation(*inst);
      if (!canonical.has_value())
        return false;
      orient = *canonical;
    }
    if (!_wrapper->_idb_design->placeInstance(inst->get_name(), inst->get_location().get_x(), inst->get_location().get_y(), orient,
                                              idb::IdbPlacementStatus::kPlaced)) {
      return false;
    }
    if (!preexisting) {
      idb_inst->set_type(idb::IdbInstanceType::kTiming);
    }
    return true;
  }

  auto createOrUpdateClockTreeInst(Inst* inst, const ClockTreeIdbPreexistingObjects& restore_data) -> idb::IdbInstance*
  {
    if (inst == nullptr) {
      return nullptr;
    }
    if (_wrapper->_idb_layout == nullptr || _wrapper->_idb_layout->get_cell_master_list() == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for inst \"", inst->get_name(),
                  "\": iDB layout or cell master list is not ready.");
      return nullptr;
    }
    auto* cell_master = _wrapper->_idb_layout->get_cell_master_list()->find_cell_master(inst->get_cell_master());
    if (cell_master == nullptr) {
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for inst \"", inst->get_name(), "\": cell master \"", inst->get_cell_master(),
                  "\" is not found.");
      return nullptr;
    }

    auto* idb_inst = _wrapper->_idb_design->get_instance_list()->find_instance(inst->get_name());
    const auto original_state = restore_data.inst_states.find(inst->get_name());
    const auto original_master = original_state != restore_data.inst_states.end()
                                     ? original_state->second.master
                                     : (idb_inst == nullptr || idb_inst->get_cell_master() == nullptr ? "" : idb_inst->get_cell_master()->get_name());
    if (isProtectedGate(*inst, original_master) && !clockGateResizeAuthorized(inst->get_name())) {
      if (idb_inst == nullptr || idb_inst->get_cell_master() == nullptr || idb_inst->get_cell_master()->get_name() != inst->get_cell_master()) {
        CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed: existing clock gate \"", inst->get_name(),
                    "\" is unavailable or changed master.");
        return nullptr;
      }
      if (!_wrapper->_cts2idb_inst_map.contains(inst)) {
        _wrapper->crossRef(idb_inst, inst);
      }
      bindClockTreeInstPins(idb_inst, inst);
      return idb_inst;
    }

    if (idb_inst == nullptr) {
      idb_inst = _wrapper->_idb_design->createInstance(inst->get_name(), inst->get_cell_master(), idb::IdbInstanceType::kTiming);
      if (idb_inst == nullptr) {
        return nullptr;
      }
    } else if (idb_inst->get_cell_master() == nullptr || idb_inst->get_cell_master()->get_name() != inst->get_cell_master()) {
      const auto state = restore_data.inst_states.find(inst->get_name());
      if (!_design->preexisting_clock_edits().inst_edits.contains(inst->get_name()) && idb_inst->get_type() != idb::IdbInstanceType::kTiming) {
        return nullptr;
      }
      if (!_wrapper->_idb_design->replaceInstanceMaster(inst->get_name(), inst->get_cell_master(), true)) {
        return nullptr;
      }
      if (state != restore_data.inst_states.end()) {
        for (const auto& [name, nets] : state->second.pin_nets) {
          auto* pin = FindIdbInstPinByCtsPinName(idb_inst, name);
          const auto net_name = pin == nullptr || pin->get_net() == nullptr ? std::string{} : pin->get_net()->get_net_name();
          if (pin == nullptr || net_name != nets.first || pin->get_special_net() != nets.second) {
            return nullptr;
          }
        }
      }
    }

    if (!applyClockTreeInstPlacement(idb_inst, inst, restore_data)) {
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed: cannot place iDB inst \"", inst->get_name(), "\".");
      return nullptr;
    }
    _wrapper->crossRef(idb_inst, inst);
    bindClockTreeInstPins(idb_inst, inst);
    return idb_inst;
  }

  auto bindClockTreeInstPins(idb::IdbInstance* idb_inst, Inst* inst) -> void
  {
    if (idb_inst == nullptr || inst == nullptr) {
      return;
    }
    for (auto* pin : inst->get_pins()) {
      if (pin == nullptr || _wrapper->_cts2idb_pin_map.contains(pin)) {
        continue;
      }
      auto* idb_pin = FindIdbInstPinByCtsPinName(idb_inst, pin->get_name());
      if (idb_pin != nullptr) {
        _wrapper->crossRef(idb_pin, pin);
      }
    }
  }

  auto findExistingIdbPinForClockNet(Pin* pin) -> idb::IdbPin*
  {
    if (pin == nullptr) {
      return nullptr;
    }
    if (_wrapper->_cts2idb_pin_map.contains(pin)) {
      return _wrapper->_cts2idb_pin_map.at(pin);
    }

    idb::IdbPin* idb_pin = nullptr;
    auto* inst = pin->get_inst();
    if (inst == nullptr) {
      if (_wrapper->_idb_design->get_io_pin_list() != nullptr) {
        idb_pin = _wrapper->_idb_design->get_io_pin_list()->find_pin(pin->get_name());
      }
    } else {
      auto* idb_inst = _wrapper->_cts2idb_inst_map.contains(inst) ? _wrapper->_cts2idb_inst_map.at(inst) : nullptr;
      if (idb_inst == nullptr) {
        idb_inst = _wrapper->_idb_design->get_instance_list()->find_instance(inst->get_name());
        if (idb_inst != nullptr) {
          _wrapper->crossRef(idb_inst, inst);
        }
      }
      idb_pin = FindIdbInstPinByCtsPinName(idb_inst, pin->get_name());
    }

    if (idb_pin != nullptr) {
      _wrapper->crossRef(idb_pin, pin);
    }
    return idb_pin;
  }

  auto findExistingClockTreeIdbNet(Net* net) -> idb::IdbNet*
  {
    if (net == nullptr) {
      return nullptr;
    }
    if (_wrapper->_cts2idb_net_map.contains(net)) {
      return _wrapper->_cts2idb_net_map.at(net);
    }
    auto* idb_net = _wrapper->_idb_design->get_net_list()->find_net(net->get_name());
    if (idb_net != nullptr) {
      _wrapper->crossRef(idb_net, net);
    }
    return idb_net;
  }

  auto findOrCreateClockTreeIdbNet(Net* net, const std::string& default_net_name) -> idb::IdbNet*
  {
    if (net == nullptr) {
      return nullptr;
    }
    if (auto* idb_net = findExistingClockTreeIdbNet(net); idb_net != nullptr) {
      return idb_net;
    }

    const auto net_name = net->get_name().empty() ? default_net_name : net->get_name();
    if (net_name.empty()) {
      _failure_reason = "empty_clock_tree_net_name";
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed: clock tree net name is empty.");
      return nullptr;
    }
    auto* idb_net = _wrapper->_idb_design->createOrFindNet(net_name, idb::IdbConnectType::kClock);
    if (idb_net == nullptr) {
      _failure_reason = "create_clock_tree_net_failed";
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed: failed to create iDB net \"", net_name, "\".");
      return nullptr;
    }
    _wrapper->crossRef(idb_net, net);
    return idb_net;
  }

  auto validatePinCurrentNetInWriteScope(idb::IdbPin* idb_pin, idb::IdbNet* target_net, const ClockTreeIdbMaterializationScope& scope,
                                         const std::string& target_net_name, const std::string& cts_pin_role, Pin* cts_pin) -> bool
  {
    auto* current_net = idb_pin == nullptr ? nullptr : idb_pin->get_net();
    if (current_net == nullptr || current_net == target_net || scope.touched_net_names.contains(current_net->get_net_name())
        || _design->preexisting_clock_edits().absorbed_preexisting_net_names.contains(current_net->get_net_name())) {
      return true;
    }

    _failed_net_name = target_net_name;
    _failure_reason = "clock_tree_pin_current_net_out_of_scope";
    CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for net \"", target_net_name, "\": existing iDB pin for CTS ", cts_pin_role, " \"",
                Design::getPinFullName(cts_pin), "\" is connected to out-of-scope iDB net \"", current_net->get_net_name(), "\".");
    return false;
  }

  auto rewriteClockTreeIdbNetPins(idb::IdbNet* idb_net, Net* cts_net, const ClockTreeIdbMaterializationScope& scope, PendingClockNetWrites& pending) -> bool
  {
    if (idb_net == nullptr || cts_net == nullptr) {
      _failure_reason = "null_clock_tree_net";
      return false;
    }

    const auto net_name = cts_net->get_name().empty() ? idb_net->get_net_name() : cts_net->get_name();
    _failed_net_name = net_name;
    auto* driver = cts_net->get_driver();
    if (driver == nullptr) {
      _failure_reason = "clock_tree_net_driver_missing";
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for net \"", net_name, "\": CTS driver pin is null.");
      return false;
    }

    auto* idb_driver = findExistingIdbPinForClockNet(driver);
    if (idb_driver == nullptr) {
      _failure_reason = "clock_tree_driver_pin_unresolved";
      CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for net \"", net_name, "\": existing iDB pin for CTS driver \"",
                  Design::getPinFullName(driver), "\" was not found.");
      return false;
    }
    if (!validatePinCurrentNetInWriteScope(idb_driver, idb_net, scope, net_name, "driver", driver)) {
      return false;
    }

    std::vector<idb::IdbPin*> idb_loads;
    idb_loads.reserve(cts_net->get_loads().size());
    for (auto* load : cts_net->get_loads()) {
      if (load == nullptr) {
        _failure_reason = "clock_tree_load_pin_missing";
        CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for net \"", net_name, "\": CTS load pin is null.");
        return false;
      }
      auto* idb_load = findExistingIdbPinForClockNet(load);
      if (idb_load == nullptr) {
        _failure_reason = "clock_tree_load_pin_unresolved";
        CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for net \"", net_name, "\": existing iDB pin for CTS load \"",
                    Design::getPinFullName(load), "\" was not found.");
        return false;
      }
      if (!validatePinCurrentNetInWriteScope(idb_load, idb_net, scope, net_name, "load", load)) {
        return false;
      }
      idb_loads.push_back(idb_load);
    }

    std::vector<idb::IdbPin*> idb_ignore_loads;
    idb_ignore_loads.reserve(cts_net->get_ignore_loads().size());
    for (auto* ignore_load : cts_net->get_ignore_loads()) {
      if (ignore_load == nullptr) {
        _failure_reason = "clock_tree_ignore_load_pin_missing";
        CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for net \"", net_name, "\": CTS ignore load pin is null.");
        return false;
      }
      auto* idb_ignore_load = findExistingIdbPinForClockNet(ignore_load);
      if (idb_ignore_load == nullptr) {
        _failure_reason = "clock_tree_ignore_load_pin_unresolved";
        CTSLOG.warn(Loc::current(), "CTS iDB clock-tree materialization failed for net \"", net_name, "\": existing iDB pin for CTS ignore load \"",
                    Design::getPinFullName(ignore_load), "\" was not found.");
        return false;
      }
      if (!validatePinCurrentNetInWriteScope(idb_ignore_load, idb_net, scope, net_name, "ignore load", ignore_load)) {
        return false;
      }
      idb_ignore_loads.push_back(idb_ignore_load);
    }

    if (!idb_net->is_pdn()) {
      idb_net->set_connect_type(idb::IdbConnectType::kClock);
    }
    auto* design = _wrapper->_idb_design;
    DetachIdbNetPins(design, idb_net);
    const auto attach = [&](idb::IdbPin* pin) -> bool {
      auto* source = pin->get_net();
      // This captured, unrouted source will have its entire membership
      // rewritten later in this clock. Detach once before moving the first
      // pin instead of repeatedly scanning its shrinking membership.
      if (pending.erase(source) != 0U) {
        DetachIdbNetPins(design, source);
      }
      return AttachIdbPinToClockTreeNet(design, idb_net, pin);
    };
    if (!attach(idb_driver)) {
      _failure_reason = "clock_tree_driver_pin_connect_failed";
      return false;
    }
    for (auto* idb_load : idb_loads) {
      if (!attach(idb_load)) {
        _failure_reason = "clock_tree_load_pin_connect_failed";
        return false;
      }
    }
    for (auto* idb_ignore_load : idb_ignore_loads) {
      if (!attach(idb_ignore_load)) {
        _failure_reason = "clock_tree_ignore_load_pin_connect_failed";
        return false;
      }
    }
    return true;
  }

  auto removeCreatedNets(const ClockTreeIdbMaterializationScope& scope, const ClockTreeIdbPreexistingObjects& restore_data) -> bool
  {
    auto* idb_net_list = _wrapper->_idb_design->get_net_list();
    bool restored = true;
    for (const auto& net_name : scope.touched_net_names) {
      if (restore_data.net_names.contains(net_name)) {
        continue;
      }
      auto* created_net = idb_net_list->find_net(net_name);
      if (created_net == nullptr) {
        continue;
      }
      DetachIdbNetPins(_wrapper->_idb_design, created_net);
      restored = _wrapper->_idb_design->removeNetSafe(net_name) && restored;
    }
    return restored;
  }

  auto restoreInstStates(const ClockTreeIdbPreexistingObjects& restore_data) -> bool
  {
    auto* design = _wrapper->_idb_design;
    auto* idb_inst_list = design->get_instance_list();
    bool restored = true;
    for (const auto& [name, state] : restore_data.inst_states) {
      auto* current = idb_inst_list->find_instance(name);
      if (current == nullptr) {
        current = design->createInstance(name, state.master, state.type, state.status, state.orientation, state.origin.get_x(), state.origin.get_y());
      } else if (current->get_cell_master() == nullptr || current->get_cell_master()->get_name() != state.master) {
        restored = design->replaceInstanceMaster(name, state.master, true) && restored;
      }
      if (current == nullptr) {
        restored = false;
        continue;
      }
      if (state.orientation == idb::IdbOrient::kNone) {
        current->set_orient(state.orientation, false);
        current->set_coodinate(state.origin.get_x(), state.origin.get_y(), false);
        current->set_status(state.status);
      } else {
        restored = design->placeInstance(name, state.origin.get_x(), state.origin.get_y(), state.orientation, state.status) && restored;
      }
      for (const auto& [pin_name, nets] : state.pin_nets) {
        auto* pin = FindIdbInstPinByCtsPinName(current, pin_name);
        if (pin == nullptr) {
          restored = false;
        } else if (nets.second != nullptr && pin->get_special_net() != nets.second) {
          restored = design->connectPinToSpecialNet(pin, nets.second) && restored;
        }
      }
    }
    return restored;
  }

  auto restoreSpecialPinOrder(const ClockTreeIdbPreexistingObjects& restore_data, bool honor_absorption) const -> bool
  {
    for (const auto& [net, order] : restore_data.special_pins) {
      auto& members = net->get_instance_pin_list()->get_pin_list();
      auto& instances = net->get_instance_list()->get_instance_list();
      // Imported power nets can have unindexed reference lists. Build one
      // membership index per list before restoring its original order.
      const std::unordered_set<idb::IdbPin*> current_pins(members.begin(), members.end());
      const std::unordered_set<idb::IdbInstance*> current_instances(instances.begin(), instances.end());
      const auto absorbed = [&](const auto& name) -> bool { return honor_absorption && _design->preexisting_clock_edits().absorbed_insts.contains(name); };
      std::vector<idb::IdbPin*> resolved;
      resolved.reserve(order.pins.size());
      for (const auto& key : order.pins) {
        if (absorbed(key.inst_name)) {
          continue;
        }
        auto* pin = ResolveIdbPin(_wrapper->_idb_design, key);
        if (pin == nullptr || pin->get_special_net() != net || !current_pins.contains(pin)) {
          return false;
        }
        resolved.push_back(pin);
      }
      std::vector<idb::IdbInstance*> resolved_instances;
      resolved_instances.reserve(order.instances.size());
      for (const auto& name : order.instances) {
        if (absorbed(name)) {
          continue;
        }
        auto* inst = _wrapper->_idb_design->get_instance_list()->find_instance(name);
        if (inst == nullptr || !current_instances.contains(inst)) {
          return false;
        }
        resolved_instances.push_back(inst);
      }
      if (members.size() != resolved.size() || instances.size() != resolved_instances.size()) {
        return false;
      }
      // iDB's reference indexes store membership, independent of vector order.
      members = std::move(resolved);
      instances = std::move(resolved_instances);
    }
    return true;
  }

  auto restoreNetPins(const ClockTreeIdbPreexistingObjects& restore_data) -> bool
  {
    auto* design = _wrapper->_idb_design;
    auto* idb_net_list = design->get_net_list();
    bool restored = true;
    for (const auto& [net_name, net_pins] : restore_data.pins_by_net_name) {
      if (restore_data.routed_net_names.contains(net_name)) {
        continue;
      }
      auto* idb_net = idb_net_list->find_net(net_name);
      if (idb_net == nullptr) {
        idb_net = design->createOrFindNet(net_name, restore_data.net_types.at(net_name));
      }
      if (idb_net == nullptr) {
        restored = false;
        continue;
      }
      idb_net->set_connect_type(restore_data.net_types.at(net_name));
      DetachIdbNetPins(design, idb_net);
      for (const auto& io_key : net_pins.io_pins) {
        auto* io_pin = ResolveIdbPin(design, io_key);
        restored = io_pin != nullptr && AttachIdbPinToClockTreeNet(design, idb_net, io_pin) && restored;
      }
      for (const auto& inst_key : net_pins.inst_pins) {
        auto* inst_pin = ResolveIdbPin(design, inst_key);
        restored = inst_pin != nullptr && AttachIdbPinToClockTreeNet(design, idb_net, inst_pin) && restored;
      }
    }
    return restored;
  }

  auto removeInsertedClockInsts(const ClockTreeIdbMaterializationScope& scope, const ClockTreeIdbPreexistingObjects& restore_data) -> bool
  {
    auto* idb_inst_list = _wrapper->_idb_design->get_instance_list();
    bool restored = true;
    for (const auto& inst_name : scope.clock_tree_inst_names) {
      if (restore_data.inst_names.contains(inst_name) || idb_inst_list->find_instance(inst_name) == nullptr) {
        continue;
      }
      restored = _wrapper->_idb_design->removeInstanceSafe(inst_name) && restored;
    }
    return restored;
  }

  auto restorePreexistingClockTreeIdbObjects(const ClockTreeIdbMaterializationScope& scope, const ClockTreeIdbPreexistingObjects& restore_data) -> bool
  {
    bool idb_clock_tree_restored = removeCreatedNets(scope, restore_data);
    idb_clock_tree_restored = restoreInstStates(restore_data) && idb_clock_tree_restored;
    idb_clock_tree_restored = restoreNetPins(restore_data) && idb_clock_tree_restored;
    idb_clock_tree_restored = restoreSpecialPinOrder(restore_data, false) && idb_clock_tree_restored;
    idb_clock_tree_restored = removeInsertedClockInsts(scope, restore_data) && idb_clock_tree_restored;

    _wrapper->_cts2idb_inst_map.clear();
    _wrapper->_idb2cts_inst_map.clear();
    _wrapper->_cts2idb_net_map.clear();
    _wrapper->_idb2cts_net_map.clear();
    _wrapper->_cts2idb_pin_map.clear();
    _wrapper->_idb2cts_pin_map.clear();
    return idb_clock_tree_restored;
  }

  // Every pin that was on a rewritten net before materialization must still be
  // connected afterwards; a dropped pin is a typed failure, never a silent edit.
  // Pins are re-resolved by name because updating an instance's cell master during
  // the write recreates its pins, which invalidates captured pointers.
  auto findDroppedPreexistingPin(const ClockTreeIdbMaterializationScope& scope, const ClockTreeIdbPreexistingObjects& restore_data, idb::IdbDesign* idb_design)
      -> std::optional<std::pair<std::string, std::string>>
  {
    for (const auto& [net_name, net_pins] : restore_data.pins_by_net_name) {
      if (!scope.touched_net_names.contains(net_name) && !_design->preexisting_clock_edits().absorbed_preexisting_net_names.contains(net_name)) {
        continue;
      }
      for (const auto& io_key : net_pins.io_pins) {
        auto* io_pin = ResolveIdbPin(idb_design, io_key);
        if (io_pin == nullptr
            || ((io_pin->get_net() == nullptr || _design->preexisting_clock_edits().absorbed_preexisting_net_names.contains(io_pin->get_net()->get_net_name()))
                && io_pin->get_special_net() == nullptr)) {
          return std::pair{net_name, io_key.pin_name};
        }
      }
      for (const auto& inst_key : net_pins.inst_pins) {
        if (_design->preexisting_clock_edits().absorbsPin(inst_key.inst_name + "/" + inst_key.pin_name)) {
          continue;
        }
        auto* inst_pin = ResolveIdbPin(idb_design, inst_key);
        if (inst_pin == nullptr
            || ((inst_pin->get_net() == nullptr
                 || _design->preexisting_clock_edits().absorbed_preexisting_net_names.contains(inst_pin->get_net()->get_net_name()))
                && inst_pin->get_special_net() == nullptr)) {
          return std::pair{net_name, inst_key.inst_name + "/" + inst_key.pin_name};
        }
      }
    }
    return std::nullopt;
  }

  static auto findClockOwningNet(const ClockTreeIdbMaterializationScope& scope, const std::string& net_name) -> std::string
  {
    for (const auto& [clock, nets] : scope.reachable_nets_by_clock) {
      if (clock == nullptr) {
        continue;
      }
      for (const auto* net : nets) {
        if (net != nullptr && getClockTreeNetName(*clock, net) == net_name) {
          return clock->get_clock_name();
        }
      }
    }
    return {};
  }

  static auto getClockTreeNetName(const Clock& clock, const Net* net) -> std::string
  {
    if (net == nullptr) {
      return "";
    }
    return net->get_name().empty() ? clock.get_clock_net_name() : net->get_name();
  }

  std::map<idb::IdbNet*, idb::IdbRegularWireList> _replacement;
  Wrapper* _wrapper = nullptr;
  Design* _design = nullptr;
  std::string _failed_net_name;
  std::string _failure_reason;
};

auto Wrapper::writeClock(Design& design, Clock& clock) -> bool
{
  if (_design_source != nullptr) {
    return _design_source->writeClocks(design, {&clock}).success;
  }
  return CtsClockIdbWriter(*this, design).writeClocksDetailed({&clock}).success;
}

auto Wrapper::writeClocksDetailed(Design& design, const std::vector<Clock*>& clocks) -> WrapperWriteSummary
{
  if (_design_source != nullptr) {
    return _design_source->writeClocks(design, clocks);
  }
  return CtsClockIdbWriter(*this, design).writeClocksDetailed(clocks);
}

auto Wrapper::writeClocks(Design& design, const std::vector<Clock*>& clocks) -> bool
{
  return CtsClockIdbWriter(*this, design).writeClocksDetailed(clocks, technology, routes);
}

}  // namespace icts
