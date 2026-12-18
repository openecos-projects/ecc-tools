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
 * @file TreeMaterializer.cc
 * @brief Materialize a closed cluster tree as buffers and nets.
 */

#include <algorithm>
#include <string>

#include "ClusterTree.hh"
#include "Logger.hh"
#include "synthesis/realization/BufferInsertion.hh"

namespace icts::clustering {

auto MaterializeTree(const ClusterSynthInput& input, std::span<const ClusterNode> nodes, std::span<const std::size_t> roots,
                     std::span<const std::size_t> delay_nodes) -> ClockBuildResult
{
  ClockBuildResult result;
  std::vector<std::pair<std::size_t, int>> order;
  for (const auto root : roots) {
    order.emplace_back(root, 0);
  }
  std::vector<topology::BufferCreation> created(nodes.size());
  std::vector<std::size_t> level_counts;
  std::size_t escape_drivers = 0U;
  std::size_t source_facing_drivers = 0U;
  for (std::size_t index = 0U; index < order.size(); ++index) {
    const auto [id, level] = order[index];
    const auto& node = nodes[id];
    if (!node.driver) {
      created[id].input_pin = node.load.pin;
      continue;
    }
    const auto& choice = *node.driver;
    if (choice.anchor == AnchorKind::kMacroEscape) {
      ++escape_drivers;
    }
    source_facing_drivers += static_cast<std::size_t>(choice.anchor == AnchorKind::kSourceFacing);
    const auto& master = choice.master->driver.liberty;
    const auto name = topology::MakeObjectName(input.object_name_prefix, "unified_buf_" + std::to_string(index));
    const auto buffer = topology::CreateBufferInstance(result.output, name, master.cell_master, master.input_port, master.output_port, choice.placement.origin);
    buffer.inst->set_master_pin_geometry(choice.placement.orientation);
    buffer.inst->set_boundary_delay(std::ranges::binary_search(delay_nodes, id));
    buffer.input_pin->set_location(node.load.access_geom.point);
    buffer.output_pin->set_location(choice.output);
    if (master.timing_arc.negative_unate) {
      buffer.inst->set_type(InstType::kInverter);
      result.output.propagation_arcs.back().kind = ClockPropagationKind::kInverter;
    }
    const auto depth = static_cast<std::size_t>(level);
    if (level_counts.size() <= depth) {
      level_counts.resize(depth + 1U);
    }
    result.output.inserted_inst_levels.push_back({buffer.inst, level, level_counts[depth]++});
    created[id] = buffer;
    for (const auto child : node.children) {
      order.emplace_back(child, level + 1);
    }
  }
  std::ranges::fill(level_counts, 0U);
  for (std::size_t index = 0U; index < order.size(); ++index) {
    const auto [id, level] = order[index];
    const auto& node = nodes[id];
    if (!node.driver) {
      continue;
    }
    std::vector<Pin*> loads;
    for (const auto child : node.children) {
      loads.push_back(created[child].input_pin);
    }
    const auto name = topology::MakeObjectName(input.object_name_prefix, "unified_net_" + std::to_string(index));
    auto* net = topology::CreateNet(result.output, name, created[id].output_pin, loads, !input.defer_connections);
    result.output.inserted_net_levels.push_back({net, level, level_counts[static_cast<std::size_t>(level)]++});
  }
  auto& tree = result.output.tree_output;
  tree.root_net = input.root_net;
  for (const auto root : roots) {
    tree.root_input_pins.push_back(created[root].input_pin);
    if (tree.root_inst == nullptr && created[root].inst != nullptr) {
      tree.root_input_pin = created[root].input_pin;
      tree.root_inst = created[root].inst;
      tree.root_output_pin = created[root].output_pin;
    }
  }
  if (tree.root_input_pin == nullptr) {
    tree.root_input_pin = tree.root_input_pins.front();
  }
  result.summary.success = true;
  result.summary.topology_level_count = level_counts.size();
  if (!level_counts.empty()) {
    result.summary.topology_depth = static_cast<unsigned>(level_counts.size() - 1U);
  }
  result.summary.topology_inserted_buffer_count = result.output.inserted_insts.size();
  result.summary.topology_inserted_net_count = result.output.inserted_nets.size();
  CTSLOG.info(Loc::current(), "UnifiedCluster retained anchors: root=", input.root_net->get_name(), ", drivers=", result.output.inserted_insts.size(),
              ", macro_escape=", escape_drivers, ", source_facing=", source_facing_drivers);
  return result;
}

}  // namespace icts::clustering
