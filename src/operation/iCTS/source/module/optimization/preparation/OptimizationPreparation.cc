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
 * @file OptimizationPreparation.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief Preparation helpers for CTS post-synthesis optimization.
 */

#include "optimization/preparation/OptimizationPreparation.hh"

#include <algorithm>
#include <cmath>
#include <compare>
#include <cstddef>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "Logger.hh"
#include "Point.hh"
#include "config/Config.hh"
#include "design/ClockDAG.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "io/Wrapper.hh"
#include "optimization/model/ClockSizingOptimizationData.hh"
#include "router/Router.hh"

namespace icts::clock_sizing_optimization {

auto BuildClockRouteGeometry(const ClockLayout& clock_layout, std::size_t clock_index) -> FastStaClockRouteGeometry
{
  FastStaClockRouteGeometry route_geometry;
  route_geometry.design_dbu_per_um = clock_layout.get_design_dbu_per_um();
  const auto* layout_clock = clock_layout.findClock(clock_index);
  if (layout_clock == nullptr) {
    return route_geometry;
  }
  route_geometry.clock_nets.reserve(layout_clock->nets.size());
  for (const auto& layout_net : layout_clock->nets) {
    FastStaClockNetRouteGeometry clock_net_route;
    clock_net_route.net_name = layout_net.net_name;
    clock_net_route.routed_segments.reserve(layout_net.routed_segments.size());
    for (const auto& segment : layout_net.routed_segments) {
      if (!segment.routed || segment.degraded) {
        continue;
      }
      clock_net_route.routed_segments.push_back(FastStaRcSegment{
          .begin = FastStaPoint{.x_dbu = segment.begin.get_x(), .y_dbu = segment.begin.get_y()},
          .end = FastStaPoint{.x_dbu = segment.end.get_x(), .y_dbu = segment.end.get_y()},
      });
    }
    if (!clock_net_route.routed_segments.empty()) {
      route_geometry.clock_nets.push_back(std::move(clock_net_route));
    }
  }
  return route_geometry;
}

auto CaptureGraphProfile(const FastSTA& fast_sta, FastStaContextId context_id) -> ClockSizingRuntimeProfile
{
  ClockSizingRuntimeProfile profile;
  const auto graph_profile = fast_sta.queryGraphProfile(context_id);
  if (!graph_profile.has_value()) {
    return profile;
  }
  profile.node_count = graph_profile->node_count;
  profile.owned_clock_node_count = graph_profile->owned_clock_node_count;
  profile.net_count = graph_profile->net_count;
  profile.sink_count = graph_profile->sink_count;
  profile.buffer_input_count = graph_profile->buffer_input_count;
  profile.buffer_output_count = graph_profile->buffer_output_count;
  return profile;
}

auto CopyOuterProfile(ClockSizingRuntimeProfile& destination, const ClockSizingRuntimeProfile& source) -> void
{
  destination.build_route_tree_cache_s = source.build_route_tree_cache_s;
  destination.build_clock_sizing_context_s = source.build_clock_sizing_context_s;
  destination.build_clock_sizing_context_cpu_s = source.build_clock_sizing_context_cpu_s;
  destination.separate_timing_relations_s = source.separate_timing_relations_s;
  destination.separate_timing_relations_cpu_s = source.separate_timing_relations_cpu_s;
  destination.inject_route_trees_s = source.inject_route_trees_s;
  destination.collect_optimizable_buffers_s = source.collect_optimizable_buffers_s;
  destination.collect_optimizable_buffers_cpu_s = source.collect_optimizable_buffers_cpu_s;
  destination.collect_cap_baseline_s = source.collect_cap_baseline_s;
  destination.collect_cap_baseline_cpu_s = source.collect_cap_baseline_cpu_s;
  destination.collect_slew_baseline_s = source.collect_slew_baseline_s;
  destination.collect_slew_baseline_cpu_s = source.collect_slew_baseline_cpu_s;
  destination.solve_clock_s = source.solve_clock_s;
  destination.solve_clock_cpu_s = source.solve_clock_cpu_s;
  destination.apply_accepted_edits_s = source.apply_accepted_edits_s;
  destination.apply_accepted_edits_cpu_s = source.apply_accepted_edits_cpu_s;
  destination.refresh_timing_contexts_s = source.refresh_timing_contexts_s;
  destination.refresh_timing_contexts_cpu_s = source.refresh_timing_contexts_cpu_s;
  destination.finalize_clock_context_s = source.finalize_clock_context_s;
  destination.finalize_clock_context_cpu_s = source.finalize_clock_context_cpu_s;
  destination.clock_total_s = source.clock_total_s;
  destination.clock_total_cpu_s = source.clock_total_cpu_s;
  destination.node_count = source.node_count;
  destination.owned_clock_node_count = source.owned_clock_node_count;
  destination.net_count = source.net_count;
  destination.sink_count = source.sink_count;
  destination.buffer_input_count = source.buffer_input_count;
  destination.buffer_output_count = source.buffer_output_count;
  destination.optimizable_buffer_count = source.optimizable_buffer_count;
}

namespace {

auto ResolveOutputCapLimit(Wrapper& wrapper, const std::string& cell_master) -> std::optional<double>
{
  auto max_cap_pf = wrapper.queryCellOutPinCapLimit(cell_master);
  if (!max_cap_pf.has_value()) {
    max_cap_pf = wrapper.queryCellOutPinCapTableAxisMax(cell_master);
  }
  return max_cap_pf;
}

}  // namespace

auto CollectClockSizingBufferMasters(const ClockSizingMasterQueryInput& input) -> ClockSizingMasterCollection
{
  if (input.wrapper == nullptr) {
    CTSLOG.error(Loc::current(), "Optimization: buffer master query requires Wrapper.");
  }
  if (input.buffer_cell_masters == nullptr) {
    CTSLOG.error(Loc::current(), "Optimization: buffer master query requires candidate masters.");
  }
  auto& wrapper = *input.wrapper;
  ClockSizingMasterCollection collection;
  collection.configured_candidate_count = input.buffer_cell_masters->size();
  auto& infos = collection.masters;
  infos.reserve(input.buffer_cell_masters->size());
  for (const auto& cell_master : *input.buffer_cell_masters) {
    if (cell_master.empty()) {
      continue;
    }
    const auto output_cap_limit_pf = ResolveOutputCapLimit(wrapper, cell_master);
    const auto input_cap_pf = wrapper.queryCharInputPinCap(cell_master);
    const auto area_um2 = wrapper.queryCellAreaUm2(cell_master);
    if (!output_cap_limit_pf.has_value() || !input_cap_pf.has_value() || !area_um2.has_value()) {
      ++collection.unavailable_candidate_count;
      continue;
    }
    infos.push_back(ClockSizingBufferMaster{
        .cell_master = cell_master, .input_cap_pf = *input_cap_pf, .output_cap_limit_pf = *output_cap_limit_pf, .area_um2 = *area_um2, .drive_rank = 0U});
  }

  std::ranges::sort(infos, [](const ClockSizingBufferMaster& lhs, const ClockSizingBufferMaster& rhs) -> bool {
    if (std::abs(lhs.output_cap_limit_pf - rhs.output_cap_limit_pf) > kClockSizingEpsilon) {
      return lhs.output_cap_limit_pf < rhs.output_cap_limit_pf;
    }
    if (std::abs(lhs.area_um2 - rhs.area_um2) > kClockSizingEpsilon) {
      return lhs.area_um2 < rhs.area_um2;
    }
    return lhs.cell_master < rhs.cell_master;
  });
  for (std::size_t index = 0U; index < infos.size(); ++index) {
    infos.at(index).drive_rank = static_cast<unsigned>(index);
  }
  return collection;
}

auto BuildClockSizingRouteTrees(const Design& design, const std::vector<Clock*>& clocks) -> ClockSizingRouteTreeCache
{
  ClockSizingRouteTreeCache route_tree_by_net;
  const auto& clock_dag = design.get_clock_dag();
  for (auto* clock : clocks) {
    if (clock == nullptr) {
      continue;
    }
    const auto* graph = clock_dag.graphForClock(clock);
    if (graph == nullptr) {
      continue;
    }
    for (auto* net : graph->nets) {
      if (net == nullptr || route_tree_by_net.contains(net)) {
        continue;
      }
      route_tree_by_net.emplace(net, Router::buildClockNetTree(*net));
    }
  }
  return route_tree_by_net;
}

auto FindMasterInfo(const std::vector<ClockSizingBufferMaster>& master_infos, std::string_view cell_master) -> const ClockSizingBufferMaster*
{
  const auto iter = std::ranges::find_if(master_infos, [cell_master](const ClockSizingBufferMaster& info) -> bool { return info.cell_master == cell_master; });
  return iter == master_infos.end() ? nullptr : &(*iter);
}

auto CollectClockSizingCapLimits(const FastSTA& fast_sta, FastStaContextId context_id) -> std::vector<ClockSizingCapLimit>
{
  std::vector<ClockSizingCapLimit> baseline;
  const auto scope = fast_sta.queryClockElectricalScope(context_id);
  if (!scope.has_value()) {
    return baseline;
  }
  baseline.reserve(scope->net_ids.size());
  for (const auto net_id : scope->net_ids) {
    const auto cap_status = fast_sta.queryCapStatus(context_id, net_id);
    baseline.push_back(ClockSizingCapLimit{.net_id = net_id,
                                           .load_cap_pf = cap_status.has_value() ? cap_status->load_cap_pf : 0.0,
                                           .max_cap_pf = cap_status.has_value() ? cap_status->max_cap_pf : 0.0,
                                           .violated = cap_status.has_value() && cap_status->violated});
  }
  return baseline;
}

auto CollectClockSizingSlewLimits(const FastSTA& fast_sta, FastStaContextId context_id) -> std::vector<ClockSizingSlewLimit>
{
  std::vector<ClockSizingSlewLimit> baseline;
  const auto scope = fast_sta.queryClockElectricalScope(context_id);
  if (!scope.has_value()) {
    return baseline;
  }
  baseline.reserve(scope->node_ids.size());
  for (const auto node_id : scope->node_ids) {
    const auto slew_status = fast_sta.querySlewStatus(context_id, node_id);
    baseline.push_back(ClockSizingSlewLimit{.node_id = node_id,
                                            .slew_ns = slew_status.has_value() ? slew_status->slew_ns : 0.0,
                                            .max_slew_ns = slew_status.has_value() ? slew_status->max_slew_ns : 0.0,
                                            .role = slew_status.has_value() ? slew_status->role : FastStaSlewRole::kUnknown,
                                            .available = slew_status.has_value(),
                                            .violated = slew_status.has_value() && slew_status->violated});
  }
  return baseline;
}

auto CollectClockSizingBuffers(const Design& design, const FastSTA& fast_sta, FastStaContextId context_id,
                               const std::vector<ClockSizingBufferMaster>& master_infos) -> std::vector<ClockSizingBuffer>
{
  std::vector<ClockSizingBuffer> buffers;
  if (master_infos.empty()) {
    return buffers;
  }
  const auto fast_sta_buffers = fast_sta.collectClockSizingBuffers(context_id);
  std::size_t missing_inst_count = 0U;
  std::size_t not_buffer_count = 0U;
  std::size_t master_mismatch_count = 0U;
  buffers.reserve(fast_sta_buffers.size());
  for (const auto& fast_sta_buffer : fast_sta_buffers) {
    auto* inst = design.findInst(fast_sta_buffer.inst_name);
    if (inst == nullptr) {
      ++missing_inst_count;
      continue;
    }
    if (!inst->is_buffer()) {
      ++not_buffer_count;
      continue;
    }
    const auto protected_pin = [&](const Pin* pin) {
      return pin && pin->get_net() && design.dont_touch_nets().contains(pin->get_net()->get_name());
    };
    if (!inst->allows_sizing() || design.dont_touch_insts().contains(inst->get_name()) || std::ranges::any_of(inst->get_pins(), protected_pin)) {
      continue;
    }
    if (FindMasterInfo(master_infos, fast_sta_buffer.cell_master) == nullptr) {
      ++master_mismatch_count;
      continue;
    }
    buffers.push_back(ClockSizingBuffer{.node_id = fast_sta_buffer.node_id,
                                        .inst = inst,
                                        .inst_name = fast_sta_buffer.inst_name,
                                        .current_master = fast_sta_buffer.cell_master,
                                        .candidates = master_infos});
  }
  if (buffers.empty() && !fast_sta_buffers.empty()) {
    CTSLOG.warn(Loc::current(), "Optimization: rejected all ", fast_sta_buffers.size(), " FastSTA clock sizing candidates: missing_inst=", missing_inst_count,
                ", not_buffer=", not_buffer_count, ", master_mismatch=", master_mismatch_count, ".");
  }
  return buffers;
}

auto InjectRouteTrees(const Design& design, FastSTA& fast_sta, FastStaContextId context_id, const Clock& clock,
                      const ClockSizingRouteTreeCache& route_tree_by_net) -> bool
{
  const auto* graph = design.get_clock_dag().graphForClock(&clock);
  if (graph == nullptr) {
    return false;
  }
  for (auto* net : graph->nets) {
    if (net == nullptr) {
      continue;
    }
    const auto route_iter = route_tree_by_net.find(net);
    if (route_iter == route_tree_by_net.end()) {
      CTSLOG.warn(Loc::current(), "Optimization: route tree is unavailable for net \"", net->get_name(), "\".");
      return false;
    }
    FastStaClockNetRcTreeCounts rc_tree_counts;
    if (!fast_sta.injectNetRouteTree(context_id, *net, route_iter->second, rc_tree_counts)) {
      CTSLOG.warn(Loc::current(), "Optimization: fast STA route-tree injection failed for net \"", net->get_name(), "\".");
      return false;
    }
  }

  if (!fast_sta.updateTiming(context_id)) {
    return false;
  }

  if (!fast_sta.updatePower(context_id)) {
    return false;
  }
  return true;
}

auto ResolveClockTargetSkewNs(const Config& config) -> double
{
  return std::max(0.0, config.get_skew_bound());
}

}  // namespace icts::clock_sizing_optimization
