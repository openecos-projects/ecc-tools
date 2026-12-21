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
/** @file ClockTreeUpdater.cc @brief Materialize a locally priced edit batch in an unpublished Design. */
#include <algorithm>
#include <ranges>
#include <utility>
#include <vector>

#include "ClockEvalState.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/InstEditAuthority.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"
#include "synthesis/realization/BufferInsertion.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "synthesis/realization/ClockNetlistOps.hh"

namespace icts::optimization {
namespace {

struct Objects
{
  Net* net = nullptr;
  Pin* input = nullptr;
  Inst* instance = nullptr;
};

auto updatePose(const Branch& branch, const Objects& objects, const LocalLegalization::CellPlacement& placement) -> void
{
  objects.instance->set_cell_master(branch.driverData().cell->cell_master);
  objects.instance->set_location(placement.origin);
  objects.instance->set_master_pin_geometry(placement.orientation);
  objects.input->set_location(branch.input);
  objects.net->get_driver()->set_location(branch.driverData().output);
}

auto addBuffer(const Clock& clock, ClockLayoutClock& layout, const Branch& branch, const ClockLayoutNet& parent, const std::string& name,
               const LocalLegalization::CellPlacement& placement, ClockBuildOutput& output) -> Objects
{
  const auto& cell = *branch.driverData().cell;
  auto created = topology::CreateBufferInstance(output, name + "_buf", cell.cell_master, cell.input_port, cell.output_port, placement.origin);
  if (cell.timing_arc.negative_unate) {
    created.inst->set_type(InstType::kInverter);
    output.propagation_arcs.back().kind = ClockPropagationKind::kInverter;
  }
  auto* net = topology::CreateNet(output, name + "_net", created.output_pin, {});
  const Objects objects{net, created.input_pin, created.inst};
  updatePose(branch, objects, placement);
  layout.nets.push_back({.clock_name = clock.get_clock_name(),
                         .net_name = net->get_name(),
                         .role = LayoutNetRole::kDownstream,
                         .sink_domain = parent.sink_domain,
                         .synthesis_phase = parent.synthesis_phase,
                         .clock_index = layout.clock_index,
                         .routed_segments = {},
                         .flyline_segments = {}});
  layout.insts.push_back({.clock_name = clock.get_clock_name(),
                          .inst_name = created.inst->get_name(),
                          .cell_master = cell.cell_master,
                          .origin = placement.origin,
                          .width_dbu = placement.geometry.width_dbu,
                          .height_dbu = placement.geometry.height_dbu,
                          .role = LayoutInstRole::kTopologyBuffer,
                          .sink_domain = parent.sink_domain,
                          .synthesis_phase = parent.synthesis_phase,
                          .clock_index = layout.clock_index});
  return objects;
}

}  // namespace

struct ClockPlacementJournal::Edit
{
  Inst* inst;
  Pin* input;
  Pin* output;
  std::string master;
  Point<int> origin;
  Point<int> input_location;
  Point<int> output_location;
  InstPinGeometry pin_geometry;
  std::optional<CellOrientation> orientation;
};

struct ClockPlacementJournal::Reconnection
{
  Net* net;
  std::vector<Pin*> loads;
};

struct ClockPlacementJournal::Graph
{
  Design* design;
  ClockDAG before;
};

ClockPlacementJournal::ClockPlacementJournal() = default;
ClockPlacementJournal::~ClockPlacementJournal()
{
  rollback();
}

auto ClockPlacementJournal::record(Inst& inst, Pin& input, Pin& output) -> void
{
  _edits.push_back({&inst, &input, &output, inst.get_cell_master(), inst.get_location(), input.get_location(), output.get_location(), inst.get_pin_geometry(),
                    inst.get_orientation()});
}

auto ClockPlacementJournal::record(Net& net) -> void
{
  if (_recorded_nets.insert(&net).second) {
    _connections.push_back({&net, net.get_loads()});
  }
}

auto ClockPlacementJournal::rebuild(Design& design) -> bool
{
  if (_connections.empty()) {
    return true;
  }
  _graph = std::make_unique<Graph>();
  _graph->design = &design;
  std::swap(_graph->before, design._clock_dag);
  return design.rebuildClockDAG();
}

auto ClockPlacementJournal::rollback() noexcept -> void
{
  for (const auto& connection : _connections) {
    for (auto* load : connection.net->get_loads()) {
      if (load->get_net() == connection.net) {
        load->set_net(nullptr);
      }
    }
  }
  for (auto& connection : _connections | std::views::reverse) {
    for (auto* load : connection.loads) {
      load->set_net(connection.net);
    }
    connection.net->set_loads(std::move(connection.loads));
  }
  _connections.clear();
  _recorded_nets.clear();
  if (_graph != nullptr) {
    std::swap(_graph->before, _graph->design->_clock_dag);
    _graph.reset();
  }
  for (auto& edit : _edits | std::views::reverse) {
    edit.inst->swap_cell_master(edit.master);
    edit.inst->set_location(edit.origin);
    edit.inst->set_pin_geometry(edit.pin_geometry);
    edit.inst->set_orientation(edit.orientation);
    edit.input->set_location(edit.input_location);
    edit.output->set_location(edit.output_location);
  }
  _edits.clear();
}

auto ClockPlacementJournal::commit() noexcept -> void
{
  _edits.clear();
  _connections.clear();
  _recorded_nets.clear();
  _graph.reset();
}

auto ApplyClockTreeEdits(Design& design, ClockLayout& layout, std::size_t clock_index, unsigned checkpoint, const ClockTreeModel& tree,
                         std::unordered_set<std::string>& inserted_balancing, ClockPlacementJournal* placement_undo,
                         std::unordered_set<std::string>* edited_nets, ClockLayoutJournal* layout_undo) -> bool
{
  return ApplyClockTreeEdits(design, layout, clock_index, checkpoint, ClockEditView{tree.nodes(), tree.environment().wrapper, tree.hasTopologyEdits()},
                             inserted_balancing, placement_undo, edited_nets, layout_undo);
}

auto ApplyClockTreeEdits(Design& design, ClockLayout& layout, std::size_t clock_index, unsigned checkpoint, ClockEditView view,
                         std::unordered_set<std::string>& inserted_balancing, ClockPlacementJournal* placement_undo,
                         std::unordered_set<std::string>* edited_nets, ClockLayoutJournal* layout_undo) -> bool
{
  auto* clock = design.get_clocks().at(clock_index);
  auto* projected = layout.findClock(clock_index);
  if (clock == nullptr || projected == nullptr) {
    return false;
  }
  const auto& nodes = view.nodes;
  if (placement_undo != nullptr && view.topology
      && std::ranges::any_of(nodes, [](const Branch& branch) { return branch.new_buffer ? branch.active : !branch.active; })) {
    return false;
  }
  std::vector<Objects> objects(nodes.size());
  std::unordered_map<std::string, std::size_t> layout_nets;
  std::unordered_map<std::string, std::size_t> layout_insts;
  for (std::size_t i = 0; i < projected->nets.size(); ++i) {
    layout_nets.emplace(projected->nets[i].net_name, i);
  }
  for (std::size_t i = 0; i < projected->insts.size(); ++i) {
    layout_insts.emplace(projected->insts[i].inst_name, i);
  }
  ClockBuildOutput output;
  for (NodeId id = 0; id < nodes.size(); ++id) {
    const auto& branch = nodes[id];
    if (branch.new_buffer) {
      if (!branch.active) {
        continue;
      }
      auto ancestor = branch.parent;
      while (nodes[ancestor].new_buffer) {
        ancestor = nodes[ancestor].parent;
      }
      const auto parent = layout_nets.find(nodes[ancestor].driverData().net.value());
      if (parent == layout_nets.end()) {
        return false;
      }
      const auto base = "cts_unified_opt_" + std::to_string(clock_index) + "_" + std::to_string(checkpoint) + "_" + std::to_string(id);
      auto prefix = base;
      const auto& cell = *branch.driverData().cell;
      // Each node ID has a distinct base in this batch. Earlier batches and
      // input objects can already occupy the base or one of its suffixes.
      const auto in_use = [&](const std::string& stem) {
        const auto inst_name = stem + "_buf";
        const auto net_name = stem + "_net";
        const auto* wrapper = view.wrapper;
        return design.findInst(inst_name) != nullptr || design.findNet(net_name) != nullptr || design.findPin(inst_name + "/" + cell.input_port) != nullptr
               || design.findPin(inst_name + "/" + cell.output_port) != nullptr
               || (wrapper != nullptr && wrapper->hasPreexistingClockEditName(inst_name, net_name));
      };
      for (std::size_t suffix = 1U; in_use(prefix); ++suffix) {
        prefix = base + "_" + std::to_string(suffix);
      }
      const auto projection = projected->nets[parent->second];
      if (!branch.driverData().placement.has_value()) {
        return false;
      }
      objects[id] = addBuffer(*clock, *projected, branch, projection, prefix, *branch.driverData().placement, output);
      if (branch.balancing) {
        inserted_balancing.insert(objects[id].instance->get_name());
      }
      continue;
    }
    auto* input = design.findPin(branch.input_pin.value());
    auto* net = branch.driver() ? design.findNet(branch.driverData().net.value()) : nullptr;
    auto* instance = branch.generated ? design.findInst(branch.driverData().instance.value()) : nullptr;
    if (input == nullptr || (branch.driver() && net == nullptr) || (branch.generated && instance == nullptr)) {
      return false;
    }
    objects[id] = {net, input, instance};
    if (const auto& placement = branch.driverData().placement; branch.active && branch.generated && placement.has_value()) {
      const auto projection = layout_insts.find(branch.driverData().instance.value());
      if (projection == layout_insts.end()) {
        return false;
      }
      auto* output_pin = net->get_driver();
      const bool physical_change = instance->get_cell_master() != branch.driverData().cell->cell_master || instance->get_location() != placement->origin
                                   || instance->get_orientation() != placement->orientation || instance->get_pin_geometry() != InstPinGeometry::kMaster
                                   || input->get_location() != branch.input || output_pin->get_location() != branch.driverData().output;
      if (physical_change) {
        if (placement_undo != nullptr) {
          placement_undo->record(*instance, *input, *output_pin);
        }
        updatePose(branch, objects[id], *placement);
        if (edited_nets != nullptr) {
          edited_nets->insert(net->get_name());
          if (input->get_net() != nullptr) {
            edited_nets->insert(input->get_net()->get_name());
          }
        }
      }
      auto& placed = projected->insts[projection->second];
      if (placed.cell_master != branch.driverData().cell->cell_master || placed.origin != placement->origin || placed.width_dbu != placement->geometry.width_dbu
          || placed.height_dbu != placement->geometry.height_dbu) {
        if (layout_undo != nullptr) {
          layout_undo->record(placed);
        }
        placed.cell_master = branch.driverData().cell->cell_master;
        placed.origin = placement->origin;
        placed.width_dbu = placement->geometry.width_dbu;
        placed.height_dbu = placement->geometry.height_dbu;
      }
    }
  }
  std::vector<topology::TopologyNetConnectionInput> connections;
  std::unordered_set<std::string> retired_nets;
  std::unordered_set<std::string> retired_insts;
  for (NodeId id = 0; id < nodes.size(); ++id) {
    const auto& branch = nodes[id];
    auto* net = objects[id].net;
    if (net == nullptr) {
      continue;
    }
    std::vector<Pin*> pins;
    if (branch.active) {
      for (const auto child : branch.driverData().children) {
        if (objects[child].input == nullptr) {
          return false;
        }
        pins.push_back(objects[child].input);
      }
    } else {
      retired_nets.insert(branch.driverData().net.value());
      retired_insts.insert(branch.driverData().instance.value());
      inserted_balancing.erase(branch.driverData().instance.value());
    }
    if (pins != net->get_loads()) {
      if (!branch.edit_net) {
        return false;
      }
      if (edited_nets != nullptr) {
        edited_nets->insert(net->get_name());
      }
      connections.push_back({.net = net, .driver = net->get_driver(), .sinks = std::move(pins)});
    }
  }
  if (placement_undo != nullptr) {
    if (!retired_insts.empty() || !output.inserted_insts.empty()) {
      return false;
    }
    for (const auto& connection : connections) {
      placement_undo->record(*connection.net);
      if (edited_nets != nullptr) {
        edited_nets->insert(connection.net->get_name());
      }
    }
  }
  // Detach the entire changed set before reconnecting. A load moved between
  // edited nets, including an inserted split, has one owner throughout publish.
  for (const auto& connection : connections) {
    topology::ReconnectExistingNet({.net = connection.net, .driver = connection.driver, .sinks = {}});
  }
  for (const auto& connection : connections) {
    topology::ConnectNet(connection);
  }
  if (edited_nets != nullptr) {
    for (const auto& net : output.inserted_nets) {
      edited_nets->insert(net->get_name());
    }
  }
  if (!output.inserted_insts.empty()
      && !ClockNetlistOps::attachInsertedObjects({.candidate_design = &design,
                                                  .clock = clock,
                                                  .inserted_insts = &output.inserted_insts,
                                                  .inserted_pins = &output.inserted_pins,
                                                  .inserted_nets = &output.inserted_nets,
                                                  .propagation_arcs = &output.propagation_arcs})) {
    return false;
  }
  for (NodeId id = 0; id < nodes.size(); ++id) {
    if (!nodes[id].active && objects[id].instance != nullptr) {
      auto parent = nodes[id].parent;
      while (parent != kNoNode && !nodes[parent].active) {
        parent = nodes[parent].parent;
      }
      if (parent == kNoNode || objects[parent].net == nullptr) {
        return false;
      }
      // Retirement keeps the disconnected input's upstream ownership for its
      // validation, while the active net's load list has already been detached.
      objects[id].input->set_net(objects[parent].net);
      if (!design.retireDisconnectedClockBuffer(*clock, *objects[id].instance, *objects[id].net, {}).valid) {
        return false;
      }
    }
  }
  std::erase_if(projected->nets, [&](const auto& net) -> bool { return retired_nets.contains(net.net_name); });
  std::erase_if(projected->insts, [&](const auto& inst) -> bool { return retired_insts.contains(inst.inst_name); });
  return true;
}

}  // namespace icts::optimization
