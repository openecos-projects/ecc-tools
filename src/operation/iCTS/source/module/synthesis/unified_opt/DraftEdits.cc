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
/** @file DraftEdits.cc @brief Materialize a locally priced edit batch in an unpublished Design. */
#include <algorithm>
#include <utility>
#include <vector>

#include "DraftSnapshot.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/InstEditAuthority.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "synthesis/realization/ClockTreeRealization.hh"
#include "synthesis/topology/buffer/BufferInsertion.hh"

namespace icts::unified_opt {
namespace {

struct Objects
{
  Net* net = nullptr;
  Pin* input = nullptr;
  Inst* instance = nullptr;
};

auto updatePose(const Branch& branch, const Objects& objects, const LocalLegalization::CellPlacement& placement) -> void
{
  objects.instance->set_cell_master(branch.cell->cell_master);
  objects.instance->set_location(placement.origin);
  objects.instance->set_master_pin_geometry(placement.orientation);
  objects.input->set_location(branch.input);
  objects.net->get_driver()->set_location(branch.output);
}

auto addBuffer(const Clock& clock, ClockLayoutClock& layout, const Branch& branch, const ClockLayoutNet& parent, const std::string& name,
               const LocalLegalization::CellPlacement& placement, Topology::Build& build) -> Objects
{
  const auto& cell = *branch.cell;
  auto created = topology::CreateBufferInstance(build, name + "_buf", cell.cell_master, cell.input_port, cell.output_port, placement.origin);
  if (cell.timing_arc.negative_unate) {
    created.inst->set_type(InstType::kInverter);
    build.output.propagation_arcs.back().kind = ClockPropagationKind::kInverter;
  }
  auto* net = topology::CreateNet(build, name + "_net", created.output_pin, {});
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

auto ApplyLocalTree(Design& design, ClockLayout& layout, std::size_t clock_index, unsigned checkpoint, const LocalTree& tree,
                    std::unordered_set<std::string>& inserted_balancing) -> bool
{
  auto* clock = design.get_clocks().at(clock_index);
  auto* projected = layout.findClock(clock_index);
  if (clock == nullptr || projected == nullptr) {
    return false;
  }
  const auto& nodes = tree.nodes();
  std::vector<Objects> objects(nodes.size());
  std::unordered_map<std::string, std::size_t> layout_nets;
  std::unordered_map<std::string, std::size_t> layout_insts;
  for (std::size_t i = 0; i < projected->nets.size(); ++i) {
    layout_nets.emplace(projected->nets[i].net_name, i);
  }
  for (std::size_t i = 0; i < projected->insts.size(); ++i) {
    layout_insts.emplace(projected->insts[i].inst_name, i);
  }
  Topology::Build build;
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
      const auto parent = layout_nets.find(nodes[ancestor].net);
      if (parent == layout_nets.end()) {
        return false;
      }
      const auto prefix = "cts_unified_opt_" + std::to_string(clock_index) + "_" + std::to_string(checkpoint) + "_" + std::to_string(id);
      const auto projection = projected->nets[parent->second];
      if (!branch.placement.has_value()) {
        return false;
      }
      objects[id] = addBuffer(*clock, *projected, branch, projection, prefix, *branch.placement, build);
      if (branch.balancing) {
        inserted_balancing.insert(objects[id].instance->get_name());
      }
      continue;
    }
    auto* input = design.findPin(branch.input_pin);
    auto* net = branch.driver() ? design.findNet(branch.net) : nullptr;
    auto* instance = branch.generated ? design.findInst(branch.instance) : nullptr;
    if (input == nullptr || (branch.driver() && net == nullptr) || (branch.generated && instance == nullptr)) {
      return false;
    }
    objects[id] = {net, input, instance};
    if (const auto& placement = branch.placement; branch.active && branch.generated && placement.has_value()) {
      const auto projection = layout_insts.find(branch.instance);
      if (projection == layout_insts.end()) {
        return false;
      }
      updatePose(branch, objects[id], *placement);
      auto& placed = projected->insts[projection->second];
      placed.cell_master = branch.cell->cell_master;
      placed.origin = placement->origin;
      placed.width_dbu = placement->geometry.width_dbu;
      placed.height_dbu = placement->geometry.height_dbu;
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
      for (const auto child : branch.children) {
        if (objects[child].input == nullptr) {
          return false;
        }
        pins.push_back(objects[child].input);
      }
    } else {
      retired_nets.insert(branch.net);
      retired_insts.insert(branch.instance);
      inserted_balancing.erase(branch.instance);
    }
    if (pins != net->get_loads()) {
      if (!branch.edit_net) {
        return false;
      }
      connections.push_back({.net = net, .driver = net->get_driver(), .sinks = std::move(pins)});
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
  if (!build.output.inserted_insts.empty()
      && !ClockTreeRealization::commitInsertedObjects({.design = &design,
                                                       .clock = clock,
                                                       .inserted_insts = &build.output.inserted_insts,
                                                       .inserted_pins = &build.output.inserted_pins,
                                                       .inserted_nets = &build.output.inserted_nets,
                                                       .propagation_arcs = &build.output.propagation_arcs})) {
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

}  // namespace icts::unified_opt
