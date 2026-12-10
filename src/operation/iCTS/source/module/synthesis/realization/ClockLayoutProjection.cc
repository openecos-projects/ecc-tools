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

#include <omp.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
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

auto sameRouteTerminals(const Net& current, const Net& previous, bool& same_rc) -> bool
{
  // Router uses terminal names and positions in load order. Co-located
  // terminals can still affect its tie-breaking through the first occurrence.
  const auto same_terminal = [&](const Pin* a, const Pin* b) -> bool {
    if (a == nullptr || b == nullptr || a->get_location() != b->get_location() || a->get_name() != b->get_name()) {
      return false;
    }
    const auto* owner_a = a->get_inst();
    const auto* owner_b = b->get_inst();
    if (owner_a == nullptr || owner_b == nullptr) {
      return owner_a == owner_b;
    }
    same_rc &= owner_a->get_cell_master() == owner_b->get_cell_master() && owner_a->get_orientation() == owner_b->get_orientation();
    return owner_a->get_name() == owner_b->get_name();
  };
  return same_terminal(current.get_driver(), previous.get_driver()) && std::ranges::equal(current.get_loads(), previous.get_loads(), same_terminal);
}

auto makeSegment(std::size_t clock_index, const Point<int>& begin, const Point<int>& end, LayoutNetRole role, SinkDomainKind sink_domain,
                 ClockLayoutPhase synthesis_phase, int selected_depth, int topology_level, bool routed, bool degraded) -> ClockLayoutSegment
{
  return ClockLayoutSegment{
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

auto appendPinToPinSegments(std::size_t clock_index, const Net& net, LayoutNetRole role, SinkDomainKind sink_domain, ClockLayoutPhase synthesis_phase,
                            ClockLayoutNet& layout_net, ClockLayoutSegmentSource segment_source) -> void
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
    auto segment = makeSegment(clock_index, driver_location, load->get_location(), role, sink_domain, synthesis_phase, layout_net.selected_depth,
                               layout_net.topology_level, false, degraded);
    if (segment_source == ClockLayoutSegmentSource::kFlylinePins) {
      layout_net.flyline_segments.push_back(std::move(segment));
    } else {
      layout_net.routed_segments.push_back(std::move(segment));
    }
  }
}

auto appendClockTreeNetSegments(std::size_t clock_index, const Net& net, LayoutNetRole role, SinkDomainKind sink_domain, ClockLayoutPhase synthesis_phase,
                                ClockLayoutNet& layout_net, ClockLayoutSegmentSource segment_source) -> void
{
  if (segment_source != ClockLayoutSegmentSource::kRoutedTree) {
    appendPinToPinSegments(clock_index, net, role, sink_domain, synthesis_phase, layout_net, segment_source);
    return;
  }

  const auto route_tree = Router::buildRoutedClockNetTree(net);
  if (route_tree.node_count() == 0U || route_tree.edge_count() == 0U) {
    appendPinToPinSegments(clock_index, net, role, sink_domain, synthesis_phase, layout_net, ClockLayoutSegmentSource::kDegradedPins);
    return;
  }

  bool appended_routed_segment = false;
  for (const auto& edge : route_tree.get_edges()) {
    const auto* source = route_tree.get_node(edge.source_node_id);
    const auto* target = route_tree.get_node(edge.target_node_id);
    if (source == nullptr || target == nullptr || !isValidLocation(source->location) || !isValidLocation(target->location)) {
      continue;
    }
    layout_net.routed_segments.push_back(makeSegment(clock_index, source->location, target->location, role, sink_domain, synthesis_phase,
                                                     layout_net.selected_depth, layout_net.topology_level, true, false));
    appended_routed_segment = true;
  }

  if (!appended_routed_segment) {
    appendPinToPinSegments(clock_index, net, role, sink_domain, synthesis_phase, layout_net, ClockLayoutSegmentSource::kDegradedPins);
  }
}

auto netMetadata(const ClockLayoutNet& net) -> ClockLayoutNet
{
  return {.clock_name = net.clock_name,
          .net_name = net.net_name,
          .role = net.role,
          .sink_domain = net.sink_domain,
          .synthesis_phase = net.synthesis_phase,
          .clock_index = net.clock_index,
          .selected_depth = net.selected_depth,
          .topology_level = net.topology_level,
          .topology_level_count = net.topology_level_count,
          .routed_segments = {},
          .flyline_segments = {}};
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
    appendClockTreeNetSegments(clock_index, net, role, sink_domain, synthesis_phase, layout_net, ClockLayoutSegmentSource::kRoutedTree);
    appendClockTreeNetSegments(clock_index, net, role, sink_domain, synthesis_phase, layout_net, ClockLayoutSegmentSource::kFlylinePins);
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

}  // namespace

auto ClockLayoutJournal::record(ClockLayoutInst& inst) -> void
{
  _insts.emplace_back(&inst, inst);
}

auto ClockLayoutJournal::record(std::vector<ClockLayoutNet>& nets, std::size_t original, std::size_t retained, bool removed) -> void
{
  // Allocate the journal slot before moving anything out of the live layout.
  auto& edit = _nets.emplace_back(NetEdit{&nets, retained, removed, {}});
  edit.before = std::move(nets[original]);
}

auto ClockLayoutJournal::rollback() noexcept -> void
{
  for (auto& edit : _nets | std::views::reverse) {
    if (edit.removed) {
      // Refresh only shrinks the vector, so its original capacity is available.
      edit.nets->insert(edit.nets->begin() + static_cast<std::ptrdiff_t>(edit.slot), std::move(edit.before));
    } else {
      (*edit.nets)[edit.slot] = std::move(edit.before);
    }
  }
  for (auto& [inst, before] : _insts | std::views::reverse) {
    *inst = std::move(before);
  }
  commit();
}

auto ClockLayoutJournal::commit() noexcept -> void
{
  _nets.clear();
  _insts.clear();
}

auto ClockLayoutProjection::refreshNetGeometry(ClockLayout& clock_layout, const Design& design, const Design* previous_design,
                                               std::unordered_set<std::string>* dirty_rc_nets, const std::unordered_set<std::string>* edited_nets,
                                               ClockLayoutJournal* journal) -> ClockLayoutGeometryStatus
{
  struct NetRefresh
  {
    std::optional<ClockLayoutNet> updated;
    std::exception_ptr error;
    std::string diagnostic;
    bool remove = false;
    bool dirty_rc = false;
  };
  const auto clocks = design.get_clocks();
  auto& layout_clocks = clock_layout.get_clocks();
  std::vector<std::vector<NetRefresh>> updates(layout_clocks.size());
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  for (std::size_t clock_slot = 0U; clock_slot < layout_clocks.size(); ++clock_slot) {
    const auto& layout_clock = layout_clocks[clock_slot];
    if (layout_clock.clock_index >= clocks.size()) {
      return {.failure_reason = "clock_layout_clock_index_invalid:" + layout_clock.clock_name};
    }
    const auto* clock = clocks[layout_clock.clock_index];
    if (clock == nullptr || clock->get_clock_name() != layout_clock.clock_name || clock->get_clock_net_name() != layout_clock.clock_net_name) {
      return {.failure_reason = "clock_layout_clock_identity_mismatch:" + layout_clock.clock_name};
    }
    const auto* previous_clock = previous_design == nullptr ? nullptr : previous_design->findClock(layout_clock.clock_name, layout_clock.clock_net_name);
    auto& refreshes = updates[clock_slot];
    refreshes.resize(layout_clock.nets.size());
    const auto refresh = [&](const ClockLayoutNet& layout_net, NetRefresh& result) {
      if (edited_nets != nullptr && !edited_nets->contains(layout_net.net_name)) {
        return;
      }
      if (design.preexisting_clock_edits().absorbed_preexisting_net_names.contains(layout_net.net_name)) {
        result.remove = true;
        result.dirty_rc = true;
        return;
      }
      const auto* net = design.findNet(layout_net.net_name);
      if (net != nullptr && clock->isExternalPadBoundaryNet(*net)) {
        result.dirty_rc = true;
        if (!layout_net.routed_segments.empty() || !layout_net.flyline_segments.empty()) {
          result.updated = netMetadata(layout_net);
        }
        return;
      }
      if (net == nullptr || net->get_driver() == nullptr || !isValidLocation(net->get_driver()->get_location())) {
        result.diagnostic = "clock_layout_net_driver_unavailable:" + layout_net.net_name;
        return;
      }
      const auto source = net->get_driver()->get_location();
      bool coincident = true;
      for (const auto* load : net->get_loads()) {
        if (load == nullptr || !isValidLocation(load->get_location())) {
          result.diagnostic = "clock_layout_load_location_unavailable:" + layout_net.net_name;
          return;
        }
        coincident = coincident && load->get_location().get_x() == source.get_x() && load->get_location().get_y() == source.get_y();
      }
      const auto* previous = previous_clock == nullptr ? nullptr : previous_design->findNet(layout_net.net_name);
      bool same_rc = true;
      if (previous == nullptr || previous_clock->isExternalPadBoundaryNet(*previous) || !sameRouteTerminals(*net, *previous, same_rc)) {
        auto& next = result.updated.emplace(netMetadata(layout_net));
        appendClockTreeNetSegments(layout_clock.clock_index, *net, next.role, next.sink_domain, next.synthesis_phase, next,
                                   ClockLayoutSegmentSource::kRoutedTree);
        appendClockTreeNetSegments(layout_clock.clock_index, *net, next.role, next.sink_domain, next.synthesis_phase, next,
                                   ClockLayoutSegmentSource::kFlylinePins);
      }
      result.dirty_rc = result.updated.has_value() || !same_rc;
      const auto& routed = result.updated ? result.updated->routed_segments : layout_net.routed_segments;
      if (!coincident && (routed.empty() || std::ranges::any_of(routed, [](const auto& segment) { return !segment.routed || segment.degraded; }))) {
        result.diagnostic = "clock_layout_route_tree_unavailable:" + layout_net.net_name;
      }
    };
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && refreshes.size() >= 32U)
    for (std::ptrdiff_t net_slot = 0; net_slot < std::ssize(refreshes); ++net_slot) {
      auto& update = refreshes[net_slot];
      try {
        refresh(layout_clock.nets[net_slot], update);
      } catch (...) {
        update.error = std::current_exception();
      }
    }
    for (const auto& update : refreshes) {
      if (update.error) {
        std::rethrow_exception(update.error);
      }
      if (!update.diagnostic.empty()) {
        return {.failure_reason = update.diagnostic};
      }
    }
  }
  if (dirty_rc_nets != nullptr) {
    for (std::size_t clock_slot = 0U; clock_slot < layout_clocks.size(); ++clock_slot) {
      const auto& nets = layout_clocks[clock_slot].nets;
      const auto& refreshes = updates[clock_slot];
      for (std::size_t net_slot = 0U; net_slot < nets.size(); ++net_slot) {
        if (refreshes[net_slot].dirty_rc) {
          dirty_rc_nets->insert(nets[net_slot].net_name);
        }
      }
    }
  }
  if (journal != nullptr) {
    std::size_t changed = 0U;
    for (const auto& refreshes : updates) {
      changed += std::ranges::count_if(refreshes, [](const auto& update) { return update.remove || update.updated.has_value(); });
    }
    journal->reserveNets(changed);
  }
  for (std::size_t clock_slot = 0U; clock_slot < layout_clocks.size(); ++clock_slot) {
    auto& nets = layout_clocks[clock_slot].nets;
    auto& refreshes = updates[clock_slot];
    std::size_t retained = 0U;
    for (std::size_t net_slot = 0U; net_slot < nets.size(); ++net_slot) {
      auto& update = refreshes[net_slot];
      if (journal != nullptr && (update.remove || update.updated)) {
        journal->record(nets, net_slot, retained, update.remove);
      }
      if (update.remove) {
        continue;
      }
      if (update.updated) {
        nets[retained] = std::move(*update.updated);
      } else if (retained != net_slot) {
        nets[retained] = std::move(nets[net_slot]);
      }
      ++retained;
    }
    nets.resize(retained);
  }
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
    auto& projection = candidate.ensureClock(clock->get_clock_name(), clock->get_clock_net_name(), index);
    std::unordered_set<std::string> projected_nets;
    projected_nets.reserve(projection.nets.size());
    for (const auto& net : projection.nets) {
      projected_nets.insert(net.net_name);
    }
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
      if (!projected_nets.insert(net->get_name()).second)
        continue;
      const auto* prior_net = previous.findNet(net->get_name());
      if (prior_net == nullptr || previous_outputs.contains(prior_net->get_driver()) || draft_outputs.contains(net->get_driver())) {
        return {.failure_reason = "clock_layout_generated_net_missing:" + clock->get_clock_name() + ":" + net->get_name()};
      }
      auto preserved = makeLayoutNet(*clock, index, *net, net == source_net ? LayoutNetRole::kClockSource : LayoutNetRole::kDownstream,
                                     SinkDomainKind::kUnknown, ClockLayoutPhase::kReadData, -1, 0, 0);
      projection.nets.push_back(std::move(preserved));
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
  auto& projection = clock_layout.ensureClock(clock.get_clock_name(), clock.get_clock_net_name(), clock_index);
  const auto& output = synthesis_build.output;
  projection.insts.reserve(output.inserted_insts.size());
  std::unordered_map<const Inst*, int> inst_levels;
  inst_levels.reserve(output.inserted_inst_levels.size());
  for (const auto& entry : output.inserted_inst_levels) {
    inst_levels.try_emplace(entry.inst, entry.topology_level);
  }
  for (const auto& inst : output.inserted_insts) {
    if (inst != nullptr) {
      const auto level = inst_levels.find(inst.get());
      projection.insts.push_back(makeLayoutInst(clock, clock_index, *inst, LayoutInstRole::kTopologyBuffer, sink_domain, ClockLayoutPhase::kDownstreamTopology,
                                                selected_depth, level == inst_levels.end() ? -1 : level->second));
    }
  }
  std::unordered_map<const Net*, int> net_levels;
  net_levels.reserve(output.inserted_net_levels.size());
  for (const auto& entry : output.inserted_net_levels) {
    net_levels.try_emplace(entry.net, entry.topology_level);
  }
  const auto* root = output.tree_output.root_net;
  std::vector<const Net*> nets;
  nets.reserve(output.inserted_nets.size() + (root != nullptr));
  if (root != nullptr) {
    nets.push_back(root);
  }
  bool inserted_root = false;
  for (const auto& net : output.inserted_nets) {
    if (net == nullptr) {
      continue;
    }
    if (net.get() == root) {
      inserted_root = true;
    } else {
      nets.push_back(net.get());
    }
  }
  projection.nets.resize(nets.size());
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  const auto& levels = std::as_const(net_levels);
#pragma omp parallel for schedule(guided) num_threads(workers) if (!omp_in_parallel() && workers > 1 && nets.size() >= 32U)
  for (std::ptrdiff_t slot = 0; slot < std::ssize(nets); ++slot) {
    const auto* net = nets[slot];
    const bool source = net == root && !inserted_root;
    const auto level = levels.find(net);
    projection.nets[slot]
        = makeLayoutNet(clock, clock_index, *net, source ? LayoutNetRole::kSourceToRoot : LayoutNetRole::kSinkTree, sink_domain,
                        source ? ClockLayoutPhase::kSourceToRootSegment : ClockLayoutPhase::kDownstreamTopology, selected_depth, topology_level_count,
                        source                  ? 0
                        : level == levels.end() ? inferNetTopologyLevel(LayoutNetRole::kSinkTree, selected_depth)
                                                : level->second);
  }
  return clock_layout;
}

auto ClockLayoutProjection::merge(ClockLayout& target, ClockLayout source) -> void
{
  Merger(target).merge(std::move(source));
}

auto ClockLayoutProjection::Merger::merge(ClockLayout source) -> void
{
  // Replace a previously projected net in its original slot.
  auto& target_clocks = _target.get_clocks();
  for (auto& source_clock : source.get_clocks()) {
    // Net/instance projections alone cannot carry the declaration-level net
    // identity. Preserve it when folding a completed per-clock projection.
    auto& destination = _target.ensureClock(source_clock.clock_name, source_clock.clock_net_name, source_clock.clock_index);
    if (!source_clock.nets.empty()) {
      const auto slot = static_cast<std::size_t>(&destination - target_clocks.data());
      auto [clock_slots, fresh] = _net_slots.try_emplace(slot);
      auto& by_name = clock_slots->second;
      if (fresh) {
        by_name.reserve(destination.nets.size() + source_clock.nets.size());
        for (std::size_t index = 0U; index < destination.nets.size(); ++index) {
          by_name.try_emplace(destination.nets[index].net_name, index);
        }
      }
      for (auto& net : source_clock.nets) {
        const auto [entry, inserted] = by_name.try_emplace(net.net_name, destination.nets.size());
        if (inserted) {
          destination.nets.push_back(std::move(net));
        } else {
          destination.nets[entry->second] = std::move(net);
        }
      }
    }
    destination.insts.insert(destination.insts.end(), std::make_move_iterator(source_clock.insts.begin()), std::make_move_iterator(source_clock.insts.end()));
  }
}

}  // namespace icts
