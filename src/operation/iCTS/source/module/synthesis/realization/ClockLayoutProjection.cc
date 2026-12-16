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
 * @file ClockLayoutProjection.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-29
 * @brief CTS clock layout projection construction helper implementation.
 */

#include "synthesis/realization/ClockLayoutProjection.hh"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>

#include "ClockLayout.hh"
#include "Logger.hh"
#include "Point.hh"
#include "SteinerTree.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"
#include "routing/Router.hh"

namespace icts {
namespace {

enum class ClockLayoutSegmentSource
{
  kRoutedTree,
  kFlylinePins,
  kDegradedPins
};

auto isValidLocation(const Point<int>& point) -> bool
{
  return point.get_x() >= 0 && point.get_y() >= 0;
}

auto makeSegment(const Clock& clock, std::size_t clock_index, const Net& net, const Point<int>& begin, const Point<int>& end, LayoutNetRole role,
                 SinkDomainKind sink_domain, ClockLayoutPhase synthesis_phase, int selected_depth, int topology_level, bool routed, bool degraded)
    -> ClockLayoutSegment
{
  return ClockLayoutSegment{
      .clock_name = clock.get_clock_name(),
      .net_name = net.get_name(),
      .begin = begin,
      .end = end,
      .net_role = role,
      .sink_domain = sink_domain,
      .synthesis_phase = synthesis_phase,
      .clock_index = clock_index,
      .topology_depth = selected_depth,
      .topology_level = topology_level,
      .routed = routed,
      .degraded = degraded,
  };
}

auto appendPinToPinSegments(const Clock& clock, std::size_t clock_index, const Net& net, LayoutNetRole role, SinkDomainKind sink_domain,
                            ClockLayoutPhase synthesis_phase, ClockLayoutNet& layout_net, ClockLayoutSegmentSource segment_source) -> void
{
  auto* driver = net.get_driver();
  if (driver == nullptr || !isValidLocation(driver->get_location())) {
    return;
  }

  const bool degraded = segment_source == ClockLayoutSegmentSource::kDegradedPins;
  const auto driver_location = driver->get_location();
  for (auto* load : net.get_loads()) {
    if (load == nullptr || !isValidLocation(load->get_location())) {
      continue;
    }
    auto segment = makeSegment(clock, clock_index, net, driver_location, load->get_location(), role, sink_domain, synthesis_phase, layout_net.selected_depth,
                               layout_net.topology_level, false, degraded);
    if (segment_source == ClockLayoutSegmentSource::kFlylinePins) {
      layout_net.flyline_segments.push_back(std::move(segment));
    } else {
      layout_net.routed_segments.push_back(std::move(segment));
    }
  }
}

auto appendClockTreeNetSegments(const Clock& clock, std::size_t clock_index, const Net& net, LayoutNetRole role, SinkDomainKind sink_domain,
                                ClockLayoutPhase synthesis_phase, ClockLayoutNet& layout_net, ClockLayoutSegmentSource segment_source) -> void
{
  if (segment_source != ClockLayoutSegmentSource::kRoutedTree) {
    appendPinToPinSegments(clock, clock_index, net, role, sink_domain, synthesis_phase, layout_net, segment_source);
    return;
  }

  const auto route_tree = Router::buildRoutedClockNetTree(net);
  if (route_tree.node_count() == 0U || route_tree.edge_count() == 0U) {
    appendPinToPinSegments(clock, clock_index, net, role, sink_domain, synthesis_phase, layout_net, ClockLayoutSegmentSource::kDegradedPins);
    return;
  }

  bool appended_routed_segment = false;
  for (const auto& edge : route_tree.get_edges()) {
    const auto* source = route_tree.get_node(edge.source_node_id);
    const auto* target = route_tree.get_node(edge.target_node_id);
    if (source == nullptr || target == nullptr || !isValidLocation(source->location) || !isValidLocation(target->location)) {
      continue;
    }
    layout_net.routed_segments.push_back(makeSegment(clock, clock_index, net, source->location, target->location, role, sink_domain, synthesis_phase,
                                                     layout_net.selected_depth, layout_net.topology_level, true, false));
    appended_routed_segment = true;
  }

  if (!appended_routed_segment) {
    appendPinToPinSegments(clock, clock_index, net, role, sink_domain, synthesis_phase, layout_net, ClockLayoutSegmentSource::kDegradedPins);
  }
}

auto makeLayoutNet(const Clock& clock, std::size_t clock_index, const Net& net, LayoutNetRole role, SinkDomainKind sink_domain,
                   ClockLayoutPhase synthesis_phase, int selected_depth, int topology_level_count, int topology_level) -> ClockLayoutNet
{
  ClockLayoutNet layout_net{
      .clock_name = clock.get_clock_name(),
      .net_name = net.get_name(),
      .role = role,
      .sink_domain = sink_domain,
      .synthesis_phase = synthesis_phase,
      .clock_index = clock_index,
      .selected_depth = selected_depth,
      .topology_level = topology_level,
      .topology_level_count = topology_level_count,
      .routed_segments = {},
      .flyline_segments = {},
  };
  if (!clock.isExternalPadBoundaryNet(net)) {
    appendClockTreeNetSegments(clock, clock_index, net, role, sink_domain, synthesis_phase, layout_net, ClockLayoutSegmentSource::kRoutedTree);
    appendClockTreeNetSegments(clock, clock_index, net, role, sink_domain, synthesis_phase, layout_net, ClockLayoutSegmentSource::kFlylinePins);
  }
  return layout_net;
}

auto makeLayoutInst(const Clock& clock, std::size_t clock_index, const Inst& inst, LayoutInstRole role, SinkDomainKind sink_domain,
                    ClockLayoutPhase synthesis_phase, int selected_depth, int topology_level) -> ClockLayoutInst
{
  return ClockLayoutInst{
      .clock_name = clock.get_clock_name(),
      .inst_name = inst.get_name(),
      .cell_master = inst.get_cell_master(),
      .origin = inst.get_location(),
      .width_dbu = 0,
      .height_dbu = 0,
      .role = role,
      .sink_domain = sink_domain,
      .synthesis_phase = synthesis_phase,
      .clock_index = clock_index,
      .topology_depth = selected_depth,
      .topology_level = topology_level,
  };
}

auto makeSinkLayoutInst(const Clock& clock, std::size_t clock_index, const Pin& sink, SinkDomainKind sink_domain) -> std::optional<ClockLayoutInst>
{
  auto* inst = sink.get_inst();
  if (inst == nullptr) {
    return std::nullopt;
  }

  auto layout_inst = makeLayoutInst(clock, clock_index, *inst, LayoutInstRole::kClockLoad, sink_domain, ClockLayoutPhase::kReadData, -1, -1);
  if (!isValidLocation(layout_inst.origin) && isValidLocation(sink.get_location())) {
    layout_inst.origin = sink.get_location();
  }
  return layout_inst;
}

auto inferNetTopologyLevel(LayoutNetRole role, int selected_depth) -> int
{
  if (role == LayoutNetRole::kSinkTree) {
    return selected_depth >= 0 ? selected_depth : 0;
  }
  return 0;
}

auto selectedDepthToInt(const std::optional<unsigned>& selected_depth) -> int
{
  return selected_depth.has_value() ? static_cast<int>(*selected_depth) : -1;
}

auto findInsertedInstLevel(const std::vector<InsertedInstLevel>& levels, const Inst* inst) -> int
{
  if (inst == nullptr) {
    return -1;
  }
  const auto iter = std::ranges::find_if(levels, [inst](const InsertedInstLevel& level) -> bool { return level.inst == inst; });
  return iter == levels.end() ? -1 : iter->topology_level;
}

auto findInsertedNetLevel(const std::vector<InsertedNetLevel>& levels, const Net* net) -> std::optional<int>
{
  if (net == nullptr) {
    return std::nullopt;
  }
  const auto iter = std::ranges::find_if(levels, [net](const InsertedNetLevel& level) -> bool { return level.net == net; });
  return iter == levels.end() ? std::nullopt : std::optional<int>{iter->topology_level};
}

auto resolveNetTopologyLevel(const std::vector<InsertedNetLevel>& levels, const Net* net, LayoutNetRole role, int selected_depth) -> int
{
  const auto inserted_level = findInsertedNetLevel(levels, net);
  return inserted_level.has_value() ? *inserted_level : inferNetTopologyLevel(role, selected_depth);
}

}  // namespace

auto ClockLayoutProjection::refreshNetGeometry(ClockLayout& clock_layout, const Design& design) -> ClockLayoutGeometryStatus
{
  auto candidate = clock_layout;
  const auto clocks = design.get_clocks();
  for (auto& layout_clock : candidate.get_clocks()) {
    if (layout_clock.clock_index >= clocks.size()) {
      return {.failure_reason = "clock_layout_clock_index_invalid:" + layout_clock.clock_name};
    }
    const auto* clock = clocks[layout_clock.clock_index];
    if (clock == nullptr || clock->get_clock_name() != layout_clock.clock_name || clock->get_clock_net_name() != layout_clock.clock_net_name) {
      return {.failure_reason = "clock_layout_clock_identity_mismatch:" + layout_clock.clock_name + ":" + layout_clock.clock_net_name};
    }
    std::erase_if(layout_clock.nets,
                  [&](const auto& net) -> bool { return design.preexisting_clock_edits().absorbed_preexisting_net_names.contains(net.net_name); });
    for (auto& layout_net : layout_clock.nets) {
      const auto* net = design.findNet(layout_net.net_name);
      if (net != nullptr && clock->isExternalPadBoundaryNet(*net)) {
        layout_net.routed_segments.clear();
        layout_net.flyline_segments.clear();
        continue;
      }
      if (net == nullptr || net->get_driver() == nullptr || !isValidLocation(net->get_driver()->get_location())) {
        return {.failure_reason = "clock_layout_net_driver_unavailable:" + layout_net.net_name};
      }
      const auto source = net->get_driver()->get_location();
      bool coincident = true;
      for (const auto* load : net->get_loads()) {
        if (load == nullptr || !isValidLocation(load->get_location())) {
          return {.failure_reason = "clock_layout_load_location_unavailable:" + layout_net.net_name};
        }
        coincident = coincident && load->get_location().get_x() == source.get_x() && load->get_location().get_y() == source.get_y();
      }
      layout_net.routed_segments.clear();
      layout_net.flyline_segments.clear();
      appendClockTreeNetSegments(*clock, layout_clock.clock_index, *net, layout_net.role, layout_net.sink_domain, layout_net.synthesis_phase, layout_net,
                                 ClockLayoutSegmentSource::kRoutedTree);
      appendClockTreeNetSegments(*clock, layout_clock.clock_index, *net, layout_net.role, layout_net.sink_domain, layout_net.synthesis_phase, layout_net,
                                 ClockLayoutSegmentSource::kFlylinePins);
      if (!coincident && (layout_net.routed_segments.empty() || std::ranges::any_of(layout_net.routed_segments, [](const auto& segment) -> bool {
                            return !segment.routed || segment.degraded;
                          }))) {
        return {.failure_reason = "clock_layout_route_tree_unavailable:" + layout_net.net_name};
      }
    }
  }
  clock_layout = std::move(candidate);
  return {.success = true, .failure_reason = {}};
}

auto ClockLayoutProjection::appendPreservedInputNets(ClockLayout& layout, const Design& design, const Design& previous, const Wrapper& wrapper)
    -> ClockLayoutGeometryStatus
{
  const auto synthesized_outputs = [](const Design& tree) -> std::unordered_set<const Pin*> {
    std::unordered_set<const Pin*> outputs;
    for (const auto* clock : tree.get_clocks()) {
      if (clock == nullptr) {
        continue;
      }
      for (const auto& arc : clock->get_propagation_arcs()) {
        if (arc.origin == ClockPropagationOrigin::kSynthesized && arc.output_pin != nullptr) {
          outputs.insert(arc.output_pin);
        }
      }
    }
    return outputs;
  };
  const auto previous_outputs = synthesized_outputs(previous);
  const auto draft_outputs = synthesized_outputs(design);
  auto candidate = layout;
  const auto clocks = design.get_clocks();
  for (std::size_t index = 0U; index < clocks.size(); ++index) {
    const auto* clock = clocks[index];
    if (clock == nullptr)
      return {.failure_reason = "clock_layout_input_clock_unavailable"};
    const auto* projected = candidate.findClock(index);
    if (projected != nullptr && (projected->clock_name != clock->get_clock_name() || projected->clock_net_name != clock->get_clock_net_name()))
      return {.failure_reason = "clock_layout_input_clock_identity_mismatch:" + clock->get_clock_name()};
    candidate.ensureClock(clock->get_clock_name(), clock->get_clock_net_name(), index);
    if (const auto* original = previous.findClock(clock->get_clock_name(), clock->get_clock_net_name()); original != nullptr) {
      for (const auto* net : original->get_nets()) {
        if (net != nullptr && !previous_outputs.contains(net->get_driver()) && design.findNet(net->get_name()) == nullptr
            && !design.preexisting_clock_edits().absorbed_preexisting_net_names.contains(net->get_name())) {
          return {.failure_reason = "clock_layout_dropped_input_net:" + net->get_name()};
        }
      }
    }
    auto* source_net = clock->get_clock_source_net();
    if (source_net == nullptr && clock->get_clock_source() != nullptr)
      source_net = clock->get_clock_source()->get_net();
    auto nets = clock->get_nets();
    if (source_net != nullptr && std::ranges::find(nets, source_net) == nets.end())
      nets.push_back(source_net);
    for (const auto* net : nets) {
      if (net == nullptr || net->get_driver() == nullptr)
        return {.failure_reason = "clock_layout_input_net_unavailable:" + clock->get_clock_name()};
      if (wrapper.isPreexistingRoutedNet(net->get_name()))
        return {.failure_reason = "preexisting_routed_clock_net_unsupported:" + net->get_name()};
      if (candidate.findNet(index, net->get_name()) != nullptr)
        continue;
      const auto* prior_net = previous.findNet(net->get_name());
      if (prior_net == nullptr || previous_outputs.contains(prior_net->get_driver()) || draft_outputs.contains(net->get_driver())) {
        return {.failure_reason = "clock_layout_generated_net_missing:" + clock->get_clock_name() + ":" + net->get_name()};
      }
      auto preserved = makeLayoutNet(*clock, index, *net, net == source_net ? LayoutNetRole::kClockSource : LayoutNetRole::kDownstream,
                                     SinkDomainKind::kUnknown, ClockLayoutPhase::kReadData, -1, 0, 0);
      candidate.addNet(std::move(preserved));
    }
  }
  layout = std::move(candidate);
  return {.success = true, .failure_reason = {}};
}

auto ClockLayoutProjection::appendSinkInsts(ClockLayout& clock_layout, const Clock& clock, std::size_t clock_index, const std::vector<Pin*>& sinks,
                                            SinkDomainKind sink_domain) -> void
{
  std::unordered_set<const Inst*> seen_insts;
  for (const auto* sink : sinks) {
    if (sink == nullptr || sink->get_inst() == nullptr || seen_insts.contains(sink->get_inst())) {
      continue;
    }
    auto sink_layout_inst = makeSinkLayoutInst(clock, clock_index, *sink, sink_domain);
    if (!sink_layout_inst.has_value()) {
      continue;
    }
    seen_insts.insert(sink->get_inst());
    clock_layout.addInst(*sink_layout_inst);
  }
}

auto ClockLayoutProjection::makeMergeDomainLayout(const Clock& clock, std::size_t clock_index, SinkDomainKind sink_domain,
                                                  const ClockBuildResult& synthesis_build) -> ClockLayout
{
  const int selected_depth = selectedDepthToInt(synthesis_build.summary.topology_depth);
  const int topology_level_count = static_cast<int>(synthesis_build.summary.topology_level_count);
  ClockLayout clock_layout;
  if (synthesis_build.output.tree_output.root_net != nullptr) {
    clock_layout.addNet(makeLayoutNet(clock, clock_index, *synthesis_build.output.tree_output.root_net, LayoutNetRole::kSourceToRoot, sink_domain,
                                      ClockLayoutPhase::kSourceToRootSegment, selected_depth, topology_level_count, 0));
  }
  for (const auto& inst : synthesis_build.output.inserted_insts) {
    if (inst != nullptr) {
      clock_layout.addInst(makeLayoutInst(clock, clock_index, *inst, LayoutInstRole::kTopologyBuffer, sink_domain, ClockLayoutPhase::kDownstreamTopology,
                                          selected_depth, findInsertedInstLevel(synthesis_build.output.inserted_inst_levels, inst.get())));
    }
  }
  for (const auto& net : synthesis_build.output.inserted_nets) {
    if (net != nullptr) {
      clock_layout.addNet(makeLayoutNet(
          clock, clock_index, *net, LayoutNetRole::kSinkTree, sink_domain, ClockLayoutPhase::kDownstreamTopology, selected_depth, topology_level_count,
          resolveNetTopologyLevel(synthesis_build.output.inserted_net_levels, net.get(), LayoutNetRole::kSinkTree, selected_depth)));
    }
  }
  return clock_layout;
}

auto ClockLayoutProjection::merge(ClockLayout& target, const ClockLayout& source) -> void
{
  // Route through addNet/addInst so a net keeps a single projection: the latest one.
  // The source net is projected twice in the merge flow (once by the merge domain's
  // tree, once after the source trunk reworks it), and a raw append would keep the
  // stale first projection and double-model the net in the FastSTA route geometry.
  for (const auto& source_clock : source.get_clocks()) {
    // Net/instance projections alone cannot carry the declaration-level net
    // identity. Preserve it when folding a completed per-clock projection.
    target.ensureClock(source_clock.clock_name, source_clock.clock_net_name, source_clock.clock_index);
    for (const auto& source_net : source_clock.nets) {
      target.addNet(source_net);
    }
    for (const auto& source_inst : source_clock.insts) {
      target.addInst(source_inst);
    }
  }
}

}  // namespace icts
