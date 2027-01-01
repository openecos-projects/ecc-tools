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
#pragma once
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

#include "FastSTAClockState.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
namespace icts::fast_sta {
inline auto editedPinLocation(const Wrapper& wrapper, const PreexistingInstEdit& edit, const std::string& port) -> std::optional<FastStaPoint>
{
  const auto geometry = wrapper.queryCellMasterGeometry(edit.new_master);
  const auto oriented = geometry && edit.new_orientation ? geometry->oriented(*edit.new_orientation) : std::nullopt;
  if (!oriented || !oriented->signal_pin_offsets.contains(port)) {
    return std::nullopt;
  }
  const auto point = edit.new_location + oriented->signal_pin_offsets.at(port);
  return FastStaPoint{.x_dbu = point.get_x(), .y_dbu = point.get_y()};
}

inline auto sourceEditMatches(const Wrapper& wrapper, const FastStaNode& node, const PreexistingInstEdit& edit) -> bool
{
  const auto location = editedPinLocation(wrapper, edit, node.portName());
  return node.instName() == edit.inst_name && node.cellMaster() == edit.new_master && node.physical_orientation == edit.new_orientation && location
         && location->x_dbu == node.location.x_dbu && location->y_dbu == node.location.y_dbu;
}

inline auto validateInputNode(const FastStaContext& context, const FastStaContext& overlay, const PreexistingClockEdits& edits, const FastStaNode& node,
                              FastStaNodeId existing, std::unordered_set<std::string_view>& verified_masters) -> std::optional<std::string>
{
  const auto& previous = context.nodes.at(existing);
  const auto edit = edits.inst_edits.find(node.instName());
  if (edit != edits.inst_edits.end()) {
    if (previous.instName() != node.instName() || !sourceEditMatches(*context.wrapper, node, edit->second)
        || (previous.cellMaster() != edit->second.original_master && previous.cellMaster() != edit->second.new_master)) {
      return "clock_topology_changed_input_pin:" + node.name();
    }
    if (previous.cellMaster() != node.cellMaster() && verified_masters.insert(node.instName()).second) {
      const auto to = overlay.liberty_cell_by_master.find(node.cellMaster());
      if (to == overlay.liberty_cell_by_master.end()) {
        return "clock_topology_incompatible_input_master:" + node.name();
      }
      const auto compatible
          = edit->second.resize_input.empty()
                ? context.wrapper->queryCompatibleMasters(previous.cellMaster(), to->second.input_port, to->second.output_port)
                : context.wrapper->queryClockResizeMasters(edit->second.original_master, edit->second.resize_input, edit->second.resize_output);
      if (std::ranges::find(compatible, node.cellMaster()) == compatible.end()) {
        return "clock_topology_incompatible_input_master:" + node.name();
      }
    }
    return std::nullopt;
  }
  if (previous.instName() != node.instName() || previous.location.x_dbu != node.location.x_dbu || previous.location.y_dbu != node.location.y_dbu
      || previous.physical_orientation != node.physical_orientation) {
    return "clock_topology_changed_input_pin:" + node.name();
  }
  if (previous.cellMaster() != node.cellMaster()) {
    const auto from = context.liberty_cell_by_master.find(previous.cellMaster());
    const auto to = overlay.liberty_cell_by_master.find(node.cellMaster());
    if (context.wrapper == nullptr || !context.wrapper->queryBufferPorts(previous.cellMaster()) || !context.wrapper->queryBufferPorts(node.cellMaster())
        || from == context.liberty_cell_by_master.end() || to == overlay.liberty_cell_by_master.end() || from->second.input_port != to->second.input_port
        || from->second.output_port != to->second.output_port || from->second.timing_arc.positive_unate != to->second.timing_arc.positive_unate
        || from->second.timing_arc.negative_unate != to->second.timing_arc.negative_unate) {
      return "clock_topology_incompatible_input_master:" + node.name();
    }
  }
  return std::nullopt;
}
inline auto validateOverlayInputs(const FastStaContext& context, const FastStaContext& overlay, const PreexistingClockEdits& edits,
                                  const std::unordered_set<FastStaNetId>& old_clock_nets) -> std::optional<std::string>
{
  for (const auto id : context.clock_overlay_node_ids) {
    if (id < context.input_node_count && !overlay.node_id_by_name.contains(context.nodes.at(id).name()) && !edits.absorbsPin(context.nodes.at(id).name())) {
      return "clock_topology_removed_input_pin:" + context.nodes.at(id).name();
    }
  }
  for (const auto id : context.clock_overlay_net_ids) {
    if (id < context.input_net_count && !overlay.net_id_by_name.contains(context.nets.at(id).name())
        && !edits.absorbed_preexisting_net_names.contains(context.nets.at(id).name())) {
      return "clock_topology_removed_input_net:" + context.nets.at(id).name();
    }
  }
  std::unordered_set<std::string_view> verified_masters;
  for (const auto& node : overlay.nodes) {
    const auto existing = context.findNodeId(node.name());
    if (existing >= context.input_node_count) {
      continue;
    }
    if (auto error = validateInputNode(context, overlay, edits, node, existing, verified_masters)) {
      return error;
    }
  }
  for (const auto& net : overlay.nets) {
    const auto existing = context.findNetId(net.name());
    if (existing < context.input_net_count && !old_clock_nets.contains(existing)) {
      return "clock_topology_replaces_logic_net:" + net.name();
    }
  }

  return std::nullopt;
}
}  // namespace icts::fast_sta
