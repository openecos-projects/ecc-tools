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
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @brief Seed and propagate logic arrival and slew with cached Liberty responses.
 */
#include <omp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <boost/container/small_vector.hpp>
#include <boost/container_hash/hash.hpp>
#include <boost/unordered/unordered_flat_map.hpp>
#include <cstddef>
#include <exception>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAConstraints.hh"
#include "FastSTADmpCeff.hh"
#include "FastSTAEvents.hh"
#include "FastSTALogicAnalysis.hh"
#include "FastSTATimingLookup.hh"
#include "FastSTATypes.hh"
#include "Logger.hh"
#include "TimingConstraints.hh"
#include "liberty_model/FastSTACondition.hh"
#include "liberty_model/FastSTALibertyModel.hh"
// clang-format off
namespace icts::fast_sta {
namespace {
auto LogicArcMatches(const FastStaContext& context, const FastStaLibertyArc& candidate, const FastStaTimingArc& arc) -> bool
{
  return candidate.from_port == context.symbol(arc.from_port) && candidate.to_port == context.symbol(arc.to_port) && !candidate.edge_triggered;
}
auto LaunchArcMatches(const FastStaContext& context, const FastStaLibertyArc& candidate, const FastStaTimingLaunch& launch) -> bool
{
  return candidate.from_port == context.symbol(launch.clock_port) && candidate.to_port == context.symbol(launch.output_port) && candidate.edge_triggered
         && candidate.trigger_transition == launch.clock_transition;
}
struct LaunchArcSelection
{
  ArcIndexSelection selection;
  bool cell_model_available = false; std::size_t structural_matches = 0U; std::size_t transition_matches = 0U;
};
struct ResolvedLogicArc
{
  const FastStaLibertyCell* cell = nullptr;
  ArcIndexSelection selection; std::vector<FastStaDriverTables> driver_tables;
}; auto findLogicArcIndexes(const FastStaContext& context, const FastStaTimingArc& arc) -> ResolvedLogicArc
{
  const auto cell = context.liberty_cell_by_master.find(context.symbol(arc.cell_master));
  if (cell == context.liberty_cell_by_master.end()) {
    return {};
  }
  const auto& target = context.nodes.at(arc.to_node_id); const auto lookup = FastStaConstraints::caseLookup(context, target.instName());
  if (!target.threeStateFunction().empty() && FastStaCondition::evaluate(target.threeStateFunction(), lookup) == FastStaLogicValue::kOne) {
    return {};
  }
  const auto& from = context.symbol(arc.from_port); const auto& to = context.symbol(arc.to_port); auto selection = SelectArcIndexes(cell->second, [&](const auto& candidate) -> bool {
    return candidate.from_port == from && candidate.to_port == to && !candidate.edge_triggered
           && FastStaCondition::evaluate(candidate.when, lookup) != FastStaLogicValue::kZero;
  }); std::vector<FastStaDriverTables> driver_tables;
  driver_tables.reserve(selection.indexes.size());
  for (const auto arc : selection.indexes) {
    driver_tables.push_back(FastStaDriverTables::bind(cell->second.timing_arcs[arc]));
  }
  return {&cell->second, std::move(selection), std::move(driver_tables)};
}
using LogicArcKey = std::tuple<FastStaSymbolId, FastStaSymbolId, FastStaSymbolId, std::string_view>;
using LogicArcMemo = boost::unordered_flat_map<LogicArcKey, ResolvedLogicArc, boost::hash<LogicArcKey>>; auto findLaunchArcIndexes(const FastStaContext& context, const FastStaTimingLaunch& launch) -> LaunchArcSelection
{
  LaunchArcSelection result; const auto cell = context.liberty_cell_by_master.find(context.symbol(launch.cell_master));
  if (cell == context.liberty_cell_by_master.end()) {
    return result;
  }
  result.cell_model_available = true;
  for (const auto& candidate : cell->second.timing_arcs) {
    if (candidate.from_port != context.symbol(launch.clock_port) || candidate.to_port != context.symbol(launch.output_port) || !candidate.edge_triggered) {
      continue;
    }
    ++result.structural_matches;
    if (candidate.trigger_transition == launch.clock_transition) {
      ++result.transition_matches;
    }
  }
  result.selection = SelectArcIndexes(cell->second, [&](const auto& candidate) -> bool {
    return LaunchArcMatches(context, candidate, launch)
           && FastStaCondition::evaluate(candidate.when, FastStaConstraints::caseLookup(context, context.nodes.at(launch.output_node_id).instName()))
                  != FastStaLogicValue::kZero;
  }); return result;
}
}  // namespace
namespace {
auto outputLoad(const FastStaContext& context, FastStaNodeId node_id) -> double
{
  auto load_pf = 0.0;
  if (node_id >= context.nodes.size()) {
    return load_pf;
  }
  for (const auto net_id : context.nodes.at(node_id).output_net_ids) {
    if (net_id < context.nets.size() && context.nets.at(net_id).domain == FastStaNetDomain::kLogic) {
      load_pf += LogicNetLoad(context, context.nets.at(net_id));
    }
  }
  return load_pf;
}
auto logicDriverPi(const FastStaContext& context, FastStaNodeId node_id, std::size_t analysis_index, std::size_t transition_index) -> FastStaPiModel
{
  if (node_id >= context.nodes.size()) {
    return {};
  }
  const auto& output_nets = context.nodes.at(node_id).output_net_ids; const auto net_iter = std::ranges::find_if(output_nets, [&](FastStaNetId net_id) -> bool {
    return net_id < context.nets.size() && context.nets.at(net_id).domain == FastStaNetDomain::kLogic && context.nets.at(net_id).parasiticValid();
  }); return net_iter == output_nets.end() ? FastStaPiModel{.far_cap_pf = outputLoad(context, node_id)}
                                       : context.nets.at(*net_iter).driverPi(analysis_index, transition_index);
}
struct DriverLookup { const LogicDriverCache* cache; FastStaNodeId driver; };
auto calculateDriver(DriverLookup lookup, const FastStaLibertyCell& cell, std::size_t arc, const FastStaPiModel& pi,
                     FastStaTransition transition, double slew, const FastStaDriverTables* tables = nullptr) -> FastStaDmpDriverResult
{
  const auto [cache, driver] = lookup;
  const auto& model = cell.timing_arcs.at(arc); const auto calculate = [&]() -> FastStaDmpDriverResult {
    if (tables != nullptr) {
      return FastStaDmpCeff::calcDriverTiming(cell, model, pi, transition, slew, tables->by_transition[TransitionIndex(transition)]);
    }
    return FastStaDmpCeff::calcDriverTiming(cell, model, pi, transition, slew);
  };
  if (cache != nullptr && cache->driver_memo) {
    return cache->driver_memo->calculate(driver, cell, arc, pi, transition, slew);
  }
  const auto worker = static_cast<std::size_t>(omp_get_thread_num());
  if (cache == nullptr || worker >= cache->local_drivers.size()) {
    return calculate();
  }
  auto& entries = cache->local_drivers[worker]; std::size_t hash = std::hash<const FastStaLibertyCell*>{}(&cell); const auto mix = [&](std::size_t value) {
    hash ^= value + kLogicHashCombineGoldenRatio + (hash << kLogicHashCombineShiftLeft) + (hash >> kLogicHashCombineShiftRight);
  };
  mix(arc);
  mix(static_cast<std::size_t>(transition));
  mix(std::hash<double>{}(pi.near_cap_pf));
  mix(std::hash<double>{}(pi.far_cap_pf));
  mix(std::hash<double>{}(pi.resistance_ohm));
  mix(std::hash<double>{}(slew));
  auto& entry = entries[hash % entries.size()]; const LogicDriverCache::DriverKey key{&cell, arc, pi, transition, slew};
  if (entry.first == key) {
    return entry.second;
  }
  auto result = calculate();
  if (result.valid) {
    entry = {key, result};
  }
  return result;
}
auto logicDriverTiming(const FastStaContext& context, const FastStaTimingPoint& point, FastStaTransition transition, const FastStaPiModel& pi,
                       const LogicDriverCache* cache) -> FastStaDmpDriverResult
{
  const auto has_slew_driver = point.slew_driver_model_index != kInvalidFastStaPointIndex && point.slew_driver_arc_variant_index != kInvalidFastStaPointIndex; const auto driver_model_index = has_slew_driver ? point.slew_driver_model_index : point.driver_model_index; const auto driver_arc_variant_index = has_slew_driver ? point.slew_driver_arc_variant_index : point.driver_arc_variant_index; const auto driver_input_slew_ns = has_slew_driver ? point.slew_driver_input_slew_ns : point.driver_input_slew_ns; const auto driver_is_launch = has_slew_driver ? point.slew_driver_is_launch : point.driver_is_launch; const FastStaLibertyArc* model = nullptr; const FastStaLibertyCell* cell = nullptr;
  FastStaNodeId driver = kInvalidFastStaNodeId;
  if (driver_is_launch) {
    if (driver_model_index >= context.logicGraph().launches.size()) {
      return {};
    }
    const auto& launch = context.logicGraph().launches.at(driver_model_index);
    driver = launch.output_node_id; const auto cell_iter = context.liberty_cell_by_master.find(context.symbol(launch.cell_master));
    cell = cell_iter == context.liberty_cell_by_master.end() ? nullptr : &cell_iter->second;
    if (cell != nullptr && driver_arc_variant_index < cell->timing_arcs.size()) {
      const auto& candidate = cell->timing_arcs.at(driver_arc_variant_index);
      if (LaunchArcMatches(context, candidate, launch)) {
        model = &candidate;
      }
    }
  } else {
    if (driver_model_index >= context.logicGraph().arcs.size()) {
      return {};
    }
    const auto& arc = context.logicGraph().arcs.at(driver_model_index);
    driver = arc.to_node_id; const auto cell_iter = context.liberty_cell_by_master.find(context.symbol(arc.cell_master));
    cell = cell_iter == context.liberty_cell_by_master.end() ? nullptr : &cell_iter->second;
    if (cell != nullptr && driver_arc_variant_index < cell->timing_arcs.size()) {
      const auto& candidate = cell->timing_arcs.at(driver_arc_variant_index);
      if (LogicArcMatches(context, candidate, arc)) {
        model = &candidate;
      }
    }
  }
  if (model == nullptr || cell == nullptr) {
    return {};
  }
  return calculateDriver({cache, driver}, *cell, driver_arc_variant_index, pi, transition, driver_input_slew_ns);
}
}  // namespace
namespace {
auto mergeTimingPoint(FastStaTimingPoint& target, const FastStaTimingPoint& candidate, bool early, LogicAnalysis::LaunchMergeStore* merges) -> void
{
  if (!candidate.valid) {
    return;
  }
  const auto slew_improves = !target.valid || (early ? candidate.slew_ns < target.slew_ns : candidate.slew_ns > target.slew_ns); const auto slew_source = slew_improves ? candidate : target; const auto improves = !target.valid || (early ? candidate.arrival_ns < target.arrival_ns : candidate.arrival_ns > target.arrival_ns)
                        || (candidate.arrival_ns == target.arrival_ns && candidate.launch_node_id < target.launch_node_id);
  FastStaPointIndex window = 0U;
  if (merges != nullptr && target.valid && FastStaEvents::sameTag(target, candidate) && target.launch_clock_node_id != kInvalidFastStaPointIndex
      && candidate.launch_clock_node_id != kInvalidFastStaPointIndex
      && (target.window != candidate.window || target.launch_clock_node_id != candidate.launch_clock_node_id)) {
    const auto cost = [early](const auto& point) -> double { return (early ? 1.0 : -1.0) * (point.arrival_ns - point.launch_clock_arrival_ns); }; const double selected = cost(improves ? candidate : target); const auto ref = [](const auto& point) -> FastStaPointIndex { return point.window ? point.window : point.launch_clock_node_id; }; const CompactLaunchMerge merge{ref(target), ref(candidate), cost(target) - selected, cost(candidate) - selected}; const std::scoped_lock lock(merges->mutex);
    if (merges->merges.size() >= CompactLaunchMerge::kMerge) {
      throw std::length_error("FastSTA launch merge index overflow");
    }
    window = CompactLaunchMerge::kMerge | static_cast<FastStaPointIndex>(merges->merges.size());
    merges->merges.push_back(merge);
  }
  if (improves) {
    target = candidate;
  }
  if (window) {
    target.window = window;
  }
  target.slew_ns = slew_source.slew_ns;
  target.slew_driver_model_index = slew_source.slew_driver_model_index;
  target.slew_driver_arc_variant_index = slew_source.slew_driver_arc_variant_index;
  target.slew_driver_input_slew_ns = slew_source.slew_driver_input_slew_ns;
  target.slew_driver_is_launch = slew_source.slew_driver_is_launch;
}
auto applySlewState(FastStaTimingPoint& target, const LogicSlewPoint& source) -> void
{
  if (!target.valid || !source.valid) {
    return;
  }
  target.slew_ns = source.slew_ns;
  target.slew_driver_model_index = source.driver_model_index;
  target.slew_driver_arc_variant_index = source.driver_arc_variant_index;
  target.slew_driver_input_slew_ns = source.driver_input_slew_ns;
  target.slew_driver_is_launch = source.driver_is_launch;
}
}  // namespace
auto TimingSources(const LogicAnalysis& analysis, FastStaNodeId node, std::size_t transition, bool early, FastStaTimingPoint& scratch)
    -> std::span<const FastStaTimingPoint>
{
  if (analysis.tagged) {
    const auto& points = analysis.tagStates(node, early).at(transition);
    if (!points.empty()) {
      return points;
    }
  }
  if (analysis.electrical_pass || !analysis.includes(node) || analysis.compactPathPoint(node)
      || (analysis.sparse_clock_seeds && analysis.pointStorageIndex(node) == kInvalidFastStaPointIndex)) {
    scratch = analysis.point(node, early, transition); return {&scratch, !analysis.tagged || scratch.valid ? 1U : 0U};
  }
  const auto& point = analysis.states(node, early).at(transition); return {&point, !analysis.tagged || point.valid ? 1U : 0U};
}
namespace {
auto mergeLogicPoint(LogicAnalysis& analysis, FastStaNodeId node, FastStaTransition transition, FastStaTimingPoint candidate, bool early) -> void
{
  const auto index = TransitionIndex(transition); const bool compact = analysis.electrical_pass || analysis.compactPathPoint(node);
  if (analysis.path_timing && !analysis.electrical_pass) {
    auto& rows = *analysis.path_timing;
    if (rows.sealing_launches) {
      const auto storage = analysis.pointStorageIndex(node);
      if (compact) {
        rows.points.ensureBlock(storage / decltype(rows.points)::rows_per_block);
      } else {
        rows.waveforms.ensureBlock(storage / decltype(rows.waveforms)::rows_per_block);
      }
      rows.rememberLaunch(candidate);
    }
  }
  FastStaTimingPoint scratch;
  if (compact) {
    scratch = analysis.point(node, early, index);
  }
  auto& aggregate = compact ? scratch : analysis.mutableStates(node, early).at(index); const bool keep_launch = !analysis.gate_control_fanin.empty() && analysis.gate_control_fanin[node]; const auto same_tag = [&](const FastStaTimingPoint& point) {
    if (FastStaEvents::role(*analysis.baseline, point) != FastStaEvents::role(*analysis.baseline, candidate) || !FastStaEvents::sameTag(point, candidate)
        || (keep_launch && point.launch_node_id != candidate.launch_node_id)) {
      return false;
    }
    if (point.launch_clock_node_id == candidate.launch_clock_node_id) {
      return true;
    }
    if (!early && !analysis.baseline->constraints.path_exceptions.empty()
        && std::ranges::any_of(analysis.baseline->constraints.path_exceptions, [&](const auto& ex) {
             return ex.type == SdcExceptionType::kMaxDelay && ex.ignore_clock_latency && ex.through.empty()
                    && std::ranges::any_of(ex.from_objects,
                                           [&](const auto& ref) { return ref.kind == SdcObjectKind::kClock && ref.name == point.clockName(); });
           })) {
      const auto a = point.arrival_ns - point.launch_clock_arrival_ns; const auto b = candidate.arrival_ns - candidate.launch_clock_arrival_ns;
      if ((a < b && point.arrival_ns >= candidate.arrival_ns) || (a > b && point.arrival_ns <= candidate.arrival_ns))
        return false;
    }
    const auto separate = [&](FastStaPointIndex id) -> bool { return id < analysis.distinct_launch_clocks.size() && analysis.distinct_launch_clocks[id]; }; return !keep_launch && !separate(point.launch_clock_node_id) && !separate(candidate.launch_clock_node_id);
  }; const bool distinct_tag = analysis.tagged && aggregate.valid && !same_tag(aggregate); const bool split = analysis.tagged && (distinct_tag || !analysis.tagStates(node, early).at(index).empty());
  auto* merges = analysis.track_launch_merges && !analysis.electrical_pass ? analysis.launch_merges.get() : nullptr;
  if (split) {
    auto& states = analysis.mutableTagStates(node, early).at(index);
    if (states.empty()) {
      states.reserve(2U);
      states.push_back(aggregate);
    }
    const auto found = std::ranges::find_if(states, same_tag);
    if (found == states.end()) {
      states.push_back(candidate);
    } else {
      mergeTimingPoint(*found, candidate, early, merges);
    }
  }
  mergeTimingPoint(aggregate, candidate, early, split ? nullptr : merges);
  if (compact) {
    analysis.setPoint(node, early, index, aggregate);
  }
}
}  // namespace
auto SeedLogicTiming(const FastStaContext& context, const std::unordered_map<FastStaNodeId, double>& clock_deltas, LogicAnalysis& result,
                     const LogicResponseCache* response_cache) -> bool
{
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    const auto& node = context.nodes.at(node_id);
    if (!result.includes(node_id) || !node.top_level || !node.input || node.domain == FastStaNodeDomain::kClock) {
      continue;
    }
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      for (const auto early : {true, false}) {
        const auto existing = result.point(node_id, early, TransitionIndex(transition));
        if (existing.valid) {
          continue;
        }
        auto point = FastStaTimingPoint{.launch_node_id = FastStaPointIndexOf(node_id), .valid = true};
        mergeLogicPoint(result, node_id, transition, std::move(point), early);
      }
    }
  }
  const auto seed_clock = [&](FastStaNodeId node_id) {
    const auto& node = context.nodes.at(node_id);
    if (!result.includes(node_id) || node.domain != FastStaNodeDomain::kClock || node.clock_inactive || node.case_value.has_value()) {
      return;
    }
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      for (const auto early : {true, false}) {
        auto point = early ? node.side().early_timing.at(TransitionIndex(transition)) : node.side().late_timing.at(TransitionIndex(transition));
        if (!point.valid) {
          continue;
        }
        point.launch_clock_node_id = FastStaPointIndexOf(node_id);
        point.launch_clock_arrival_ns = point.arrival_ns + ProposedDelta(clock_deltas, node_id);
        point.arrival_ns = point.launch_clock_arrival_ns + FastStaConstraints::phase(context, point.clockName(), point.launch_clock_transition);
        point.launch_clock_pin_fall = (transition == FastStaTransition::kFall);
        point.has_launch_clock_pin_transition = true;
        mergeLogicPoint(result, node_id, transition, std::move(point), early);
      }
    }
  };
  if (result.sparse_clock_seeds) {
    for (const auto id : result.clock_seeds) {
      seed_clock(id);
    }
  } else {
    for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
      seed_clock(id);
    }
  }
  struct LaunchResponse
  {
    boost::container::small_vector<std::tuple<FastStaTransition, bool, FastStaTimingPoint>, 4U> points; std::string diagnostic; std::size_t fallbacks = 0U; std::size_t extrema = 0U;
    bool skipped = false;
  }; const auto price_launch = [&](std::size_t launch_index) -> LaunchResponse {
    LaunchResponse response; const auto& launch = context.logicGraph().launches.at(launch_index);
    if (launch.output_node_id < context.nodes.size() && !result.includes(launch.output_node_id)) {
      return response;
    }
    if (launch.output_node_id < context.nodes.size() && context.nodes.at(launch.output_node_id).domain == FastStaNodeDomain::kClock) {
      return response;
    }
    if (launch.clock_node_id < context.nodes.size()
        && (context.nodes.at(launch.clock_node_id).clock_inactive || context.nodes.at(launch.clock_node_id).domain != FastStaNodeDomain::kClock)) {
      return response;
    }
    if (launch.output_node_id >= context.nodes.size() || launch.clock_node_id >= context.nodes.size()
        || !context.nodes.at(launch.clock_node_id).clockTiming().valid) {
      response.diagnostic = "launch_clock_arrival_unavailable"; return response;
    }
    const auto arc_selection = findLaunchArcIndexes(context, launch);
    if (!arc_selection.cell_model_available) {
      response.diagnostic = "launch_cell_model_unavailable:" + context.symbol(launch.cell_master); return response;
    }
    response.fallbacks = arc_selection.selection.fallback_count;
    response.extrema = arc_selection.selection.extrema_bundle_count;
    if (arc_selection.selection.indexes.empty()) {
      if (arc_selection.structural_matches == 0U) {
        response.diagnostic = "launch_arc_model_unavailable:" + context.symbol(launch.cell_master) + ":" + context.symbol(launch.clock_port) + ":"
                              + context.symbol(launch.output_port); return response;
      }
      if (arc_selection.transition_matches == 0U) {
        response.diagnostic = "launch_arc_transition_unavailable:" + context.symbol(launch.cell_master) + ":" + context.symbol(launch.clock_port) + ":"
                              + context.symbol(launch.output_port); return response;
      }
      response.skipped = true; return response;
    }
    const auto cell_iter = context.liberty_cell_by_master.find(context.symbol(launch.cell_master));
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      bool transition_valid = false;
      for (const auto arc_index : arc_selection.selection.indexes) {
        for (const auto early : {true, false}) {
          const auto& clock_node = context.nodes.at(launch.clock_node_id); const auto& clock_timing = early ? clock_node.side().early_timing.at(TransitionIndex(launch.clock_transition))
                                           : clock_node.side().late_timing.at(TransitionIndex(launch.clock_transition));
          if (!clock_timing.valid) {
            continue;
          }
          const auto analysis_index = early ? 0U : 1U; const auto driver_pi = logicDriverPi(context, launch.output_node_id, analysis_index, TransitionIndex(transition)); const auto driver = calculateDriver({response_cache, launch.output_node_id}, cell_iter->second, arc_index, driver_pi, transition, clock_timing.slew_ns);
          if (!driver.valid) {
            continue;
          }
          const auto& launch_node = context.nodes.at(launch.output_node_id);
          const double launch_gate_delay_ns = FastStaConstraints::applyDerate(
              driver.gate_delay_ns, context, early, false, launch.clock_transition, SdcDerateDelayKind::kCell, launch_node.instName(),
              launch_node.cellMaster().empty() ? context.symbol(launch.cell_master) : launch_node.cellMaster());
          transition_valid = true; auto timing = FastStaTimingPoint{
              .arrival_ns = clock_timing.arrival_ns + ProposedDelta(clock_deltas, launch.clock_node_id)
                            + FastStaConstraints::phase(context, clock_timing.clockName(), clock_timing.launch_clock_transition) + launch_gate_delay_ns,
              .slew_ns = driver.driver_slew_ns,
              .launch_node_id = FastStaPointIndexOf(launch.output_node_id),
              .launch_clock_node_id = FastStaPointIndexOf(launch.clock_node_id),
              .launch_clock_arrival_ns = clock_timing.arrival_ns + ProposedDelta(clock_deltas, launch.clock_node_id),
              .driver_model_index = FastStaPointIndexOf(launch_index),
              .driver_arc_variant_index = FastStaPointIndexOf(arc_index),
              .driver_input_slew_ns = clock_timing.slew_ns,
              .slew_driver_model_index = FastStaPointIndexOf(launch_index),
              .slew_driver_arc_variant_index = FastStaPointIndexOf(arc_index),
              .slew_driver_input_slew_ns = clock_timing.slew_ns,
              .stage_input_node_id = FastStaPointIndexOf(launch.clock_node_id),
              .launch_clock_transition = clock_timing.launch_clock_transition,
              .driver_is_launch = true,
              .slew_driver_is_launch = true,
              .launch_clock_pin_fall = (launch.clock_transition == FastStaTransition::kFall),
              .has_launch_clock_pin_transition = true,
              .valid = true,
              .clock = clock_timing.clock,
          };
          response.points.emplace_back(transition, early, std::move(timing));
        }
      }
      if (!transition_valid) {
        response.diagnostic = "launch_arc_table_unavailable:" + context.symbol(launch.cell_master); return response;
      }
    }
    return response;
  }; std::vector<std::string> skipped_launch_examples; const auto& launches = context.logicGraph().launches; const auto workers = static_cast<int>(context.worker_count);
  constexpr auto batch_size = LogicScratchRows<LogicSlewRow>::rows_per_block;
  for (std::size_t begin = 0U; begin < launches.size();) {
    const auto count = std::min(batch_size, launches.size() - begin); std::vector<LaunchResponse> responses(count); std::exception_ptr failure;
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && count >= 1024U)
    for (std::ptrdiff_t index = 0; index < static_cast<std::ptrdiff_t>(count); ++index) {
      try {
        responses[index] = price_launch(begin + static_cast<std::size_t>(index));
      } catch (...) {
#pragma omp critical(icts_clock_launch_failure)
        {
          if (!failure) {
            failure = std::current_exception();
          }
        }
      }
    }
    if (failure) {
      std::rethrow_exception(failure);
    }
    for (std::size_t index = 0U; index < count; ++index) {
      auto& response = responses[index]; const auto& launch = launches[begin + index];
      if (!response.diagnostic.empty()) {
        result.diagnostic = std::move(response.diagnostic); return false;
      }
      result.conditional_fallback_arc_count += response.fallbacks; result.conditional_extrema_bundle_count += response.extrema;
      if (response.skipped) {
        ++result.skipped_launch_arc_count;
        if (skipped_launch_examples.size() < 3U) {
          skipped_launch_examples.push_back(context.symbol(launch.cell_master) + ":" + context.symbol(launch.clock_port) + ":"
                                            + context.symbol(launch.output_port));
        }
      }
      for (auto& [transition, early, timing] : response.points) {
        mergeLogicPoint(result, launch.output_node_id, transition, std::move(timing), early);
      }
    }
    begin += count;
  }
  if (result.skipped_launch_arc_count > 0U) {
    std::string examples;
    for (const auto& example : skipped_launch_examples) {
      examples += examples.empty() ? example : ", " + example;
    }
    CTSLOG.warn(Loc::current(), "FastSTA: skipped ", result.skipped_launch_arc_count,
                " launch(es) whose liberty arc is switched off by case values; examples: ", examples, ".");
  }
  return true;
}
auto SeedLogicRootSlew(const FastStaContext& context, const LogicTraversal& traversal, LogicAnalysis& result) -> void
{
  std::vector<bool> launch_outputs(context.nodes.size(), false);
  for (const auto& launch : context.logicGraph().launches) {
    if (launch.output_node_id < launch_outputs.size()) {
      launch_outputs.at(launch.output_node_id) = true;
    }
  }
  for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
    const auto& node = context.nodes.at(node_id);
    if (!result.includes(node_id) || node.domain != FastStaNodeDomain::kLogic || !traversal.incoming.at(node_id).empty() || launch_outputs.at(node_id)
        || node.case_value.has_value()) {
      continue;
    }
    for (std::size_t transition_index = 0U; transition_index < 2U; ++transition_index) {
      result.setPoint(node_id, true, transition_index,
                      FastStaTimingPoint{
                          .arrival_ns = node.side().arrival_seed_early_ns,
                          .slew_ns = std::max(0.0, node.side().slew_seed_early_ns),
                          .launch_node_id = FastStaPointIndexOf(node_id),
                          .valid = true,
                      }); result.setPoint(node_id, false, transition_index,
                      FastStaTimingPoint{
                          .arrival_ns = node.side().arrival_seed_late_ns,
                          .slew_ns = std::max(0.0, node.side().slew_seed_late_ns),
                          .launch_node_id = FastStaPointIndexOf(node_id),
                          .valid = true,
                      });
    }
  }
}
void initializeResponseLoadDelays(LogicResponseCache& response_cache, std::size_t worker_count)
{
  const auto load_blocks = response_cache.load_delays.blockCount();
  const auto workers = static_cast<int>(worker_count);
  std::exception_ptr worker_exception;
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && load_blocks > 1U)
  for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(load_blocks); ++i) {
    try {
      for (auto& delays : response_cache.load_delays.block(i)) {
        delays[0].fill(-1.0);
        delays[1].fill(-1.0);
      }
    } catch (...) {
#pragma omp critical(icts_logic_load_initialization_failure)
      if (!worker_exception)
        worker_exception = std::current_exception();
    }
  }
  if (worker_exception)
    std::rethrow_exception(worker_exception);
}

const auto propagateLogicTimingImpl = [](const FastStaContext& context, const LogicTraversal& traversal, LogicAnalysis& result,
                                         LogicResponseCache* response_cache, LogicSlewSnapshot* slew_snapshot, LogicSlewSnapshot* retained_slew) -> bool {
  if (result.tagged) {
    std::vector<FastStaNodeId> pending; const auto include = [&](FastStaNodeId id) {
      if (context.nodes[id].domain != FastStaNodeDomain::kLogic) {
        return;
      }
      if (result.gate_control_fanin.empty()) {
        result.gate_control_fanin.resize(context.nodes.size());
      }
      if (!result.gate_control_fanin[id]) {
        result.gate_control_fanin[id] = true;
        pending.push_back(id);
      }
    };
    for (const auto& arc : context.logicGraph().arcs) {
      if (context.nodes[arc.to_node_id].domain == FastStaNodeDomain::kClock) {
        include(arc.from_node_id);
      }
    }
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      for (const auto& [source, edge] : traversal.incoming.at(id)) {
        include(source);
      }
    }
  }
  if (result.path_timing && !result.electrical_pass) {
    if (!result.local_index.empty()) {
      for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
        if (result.includes(id)) {
          continue;
        }
        for (const bool early : {true, false}) {
          for (std::size_t edge = 0U; edge < 2U; ++edge) {
            FastStaTimingPoint scratch;
            for (const auto& point : context.logicTimingSources(id, early, edge, scratch)) {
              result.path_timing->rememberLaunch(point);
            }
          }
        }
      }
    }
  }
  if (result.path_timing) {
    result.path_timing->sealing_launches = false;
  }
  // Share driver results without allocating per-arc or per-load arrays for path capture.
  std::optional<LogicDriverCache> path_drivers;
  if (!response_cache && context.live_pins)
    path_drivers.emplace(context);
  const auto* driver_cache = path_drivers ? &*path_drivers : static_cast<const LogicDriverCache*>(response_cache);
  std::vector<std::vector<std::size_t>> first_load_slew_blocks; const bool needs_load_cache = response_cache != nullptr && response_cache->net_load_begin.begin() == response_cache->net_load_begin.end();
  if (needs_load_cache) {
    auto& arc_slots = response_cache->cell_response_index;
    arc_slots.resize(context.logicGraph().arcs.size(), kInvalidFastStaPointIndex);
    auto& level_end = response_cache->cell_response_level_end;
    level_end.reserve(traversal.nodes_by_level.size()); std::size_t arc_count = 0U;
    for (const auto& nodes : traversal.nodes_by_level) {
      for (const auto id : nodes) {
        if (!result.includes(id) || context.nodes[id].case_value.has_value()) {
          continue;
        }
        for (const auto& [source, edge] : traversal.incoming.at(id)) {
          if (!edge.isNet() && arc_slots[edge.model_index] == kInvalidFastStaPointIndex) {
            arc_slots[edge.model_index] = FastStaPointIndexOf(arc_count++);
          }
        }
      }
      level_end.push_back(arc_count);
    }
    response_cache->cell_responses.reset(arc_count); response_cache->cell_slews.reset(arc_count); std::vector<FastStaPointIndex> node_level(context.nodes.size(), 0U); const auto level_count = traversal.nodes_by_level.size();
    for (std::size_t level = 0U; level < level_count; ++level) {
      for (const auto id : traversal.nodes_by_level[level]) {
        node_level[id] = FastStaPointIndexOf(level);
      }
    }
    std::vector<std::vector<FastStaPointIndex>> nets_by_last_level(std::max(std::size_t{1}, level_count));
    for (FastStaNetId id = 0U; id < context.nets.size(); ++id) {
      const auto& net = context.nets[id];
      if (net.domain != FastStaNetDomain::kLogic) {
        continue;
      }
      auto last_level = node_level[net.driver_node_id];
      bool needed = false;
      for (const auto load : context.netLoads(net)) {
        if (result.includes(load)) {
          needed = true;
          last_level = std::max(last_level, node_level[load]);
        }
      }
      if (needed) {
        nets_by_last_level[last_level].push_back(FastStaPointIndexOf(id));
      }
    }
    auto& offsets = response_cache->net_load_begin;
    auto& net_level_end = response_cache->net_response_level_end;
    offsets.resize(context.nets.size(), kInvalidFastStaPointIndex); std::size_t load_count = 0U;
    for (const auto& nets : nets_by_last_level) {
      for (const auto id : nets) {
        offsets[id] = FastStaPointIndexOf(load_count);
        load_count += context.netLoads(context.nets[id]).size();
      }
      net_level_end.push_back(load_count);
    }
    response_cache->load_delays.resize(load_count); response_cache->load_slews.reset(load_count);
    first_load_slew_blocks.resize(level_count + 1U); std::vector<std::size_t> first_use(response_cache->load_slews.blockCount(), level_count); const auto block_size = decltype(response_cache->load_slews)::rows_per_block;
    for (const auto& nets : nets_by_last_level) {
      for (const auto id : nets) {
        const auto& net = context.nets[id]; const auto driver_id = net.driver_node_id; const auto& driver = context.nodes[driver_id]; const auto first = result.includes(driver_id) && driver.domain == FastStaNodeDomain::kLogic && !driver.case_value.has_value()
                               ? static_cast<std::size_t>(node_level[driver_id]) + 1U
                               : 0U; const std::size_t begin = offsets[id]; const auto end = begin + context.netLoads(net).size();
        for (auto block = begin / block_size; block * block_size < end; ++block) {
          first_use[block] = std::min(first_use[block], first);
        }
      }
    }
    for (std::size_t block = 0; block < first_use.size(); ++block) {
      first_load_slew_blocks[first_use[block]].push_back(block);
    }
    initializeResponseLoadDelays(*response_cache, context.worker_count);
    response_cache->complete_nets.resize(context.nets.size());
  }
  std::mutex diagnostic_lock; const auto fail = [&](std::string diagnostic) -> bool {
    const std::scoped_lock guard(diagnostic_lock);
    if (result.diagnostic.empty()) {
      result.diagnostic = std::move(diagnostic);
    }
    return false;
  };
  using DriverStates = std::array<std::array<FastStaDmpDriverResult, 2U>, 2U>;
  boost::unordered_flat_map<const FastStaPinModel*, const FastStaLibertyCell*> receiver_models;
  if (context.pin_models) {
    receiver_models.reserve(context.pin_models->size());
    for (const auto& [key, model] : *context.pin_models) {
      const auto cell = context.liberty_cell_by_master.find(*model.master);
      receiver_models.emplace(&model, cell == context.liberty_cell_by_master.end() ? nullptr : &cell->second);
    }
  }
  std::unordered_set<std::string_view> constrained_instances;
  for (const auto& [pin, value] : context.case_values) {
    const std::string_view name = pin;
    for (auto slash = name.find('/'); slash != name.npos; slash = name.find('/', slash + 1U)) {
      constrained_instances.insert(name.substr(0U, slash));
    }
  }
  const auto same_bits = [](double a, double b) { return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b); }; const auto publishLoads = [&](FastStaNetId net_id, const DriverStates& drivers) {
    if (!response_cache || net_id >= context.nets.size()) {
      return;
    }
    const auto begin = response_cache->net_load_begin[net_id];
    if (begin == kInvalidFastStaPointIndex || response_cache->complete_nets[net_id]) {
      return;
    }
    const auto& net = context.nets[net_id]; const auto node_id = net.driver_node_id; const auto& node = context.nodes[node_id];
    if (!node.threeStateFunction().empty()
        && FastStaCondition::evaluate(node.threeStateFunction(), FastStaConstraints::caseLookup(context, node.instName())) == FastStaLogicValue::kOne) {
      return;
    }
    const auto loads = context.netLoads(net); const auto* signal_rc = net.reducedSignal();
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      const auto edge = TransitionIndex(transition); std::array<FastStaTimingPoint, 2> scratch; std::array<const FastStaTimingPoint*, 2> source{}; std::array<std::optional<FastStaDmpDriverResult>, 2> waveform; std::optional<bool> same_waveform;
      for (std::size_t analysis = 0U; analysis < source.size(); ++analysis) {
        const auto sources = TimingSources(result, node_id, edge, analysis == 0U, scratch[analysis]); const auto valid = std::ranges::find_if(sources, &FastStaTimingPoint::valid);
        if (valid != sources.end()) {
          source[analysis] = &*valid;
        }
      }
      for (std::size_t load = 0U; load < loads.size(); ++load) {
        const auto receiver_id = loads[load]; const auto& receiver_node = context.nodes[receiver_id];
        if (!result.includes(receiver_id) || receiver_node.domain != FastStaNodeDomain::kLogic || receiver_node.case_value.has_value()) {
          continue;
        }
        const auto model = receiver_models.find(receiver_node.source_model); const auto* receiver
            = model != receiver_models.end() && !receiver_node.side().master.has_value() ? model->second : FindLoadLibertyCell(context, receiver_id); const auto rc_node_id = load < net.loadRcNodes().size() ? net.loadRcNodes().at(load) : kInvalidFastStaRcNodeId;
        FastStaDmpLoadResult early_response;
        double early_elmore = 0.0;
        for (std::size_t analysis = 0U; analysis < source.size(); ++analysis) {
          auto& delay_sample = response_cache->load_delays[begin + load][analysis][edge];
          if (delay_sample >= 0.0 || source[analysis] == nullptr) {
            continue;
          }
          const auto& driver = drivers[analysis][edge];
          if (!waveform[analysis]) {
            waveform[analysis]
                = driver.valid ? driver : logicDriverTiming(context, *source[analysis], transition, net.driverPi(analysis, edge), response_cache);
          }
          const auto& wave = *waveform[analysis]; const auto delay = signal_rc != nullptr ? signal_rc->loads[load][analysis][edge] : FindRcTerminalElmore(net.parasitic(), rc_node_id, analysis, edge);
          FastStaDmpLoadResult response;
          if (wave.valid) {
            if (analysis == 1U && waveform[0] && !same_waveform) {
              same_waveform = FastStaDmpCeff::sameLoadWaveform(*waveform[0], wave);
            }
            if (analysis == 1U && early_response.valid && same_waveform.value_or(false) && same_bits(early_elmore, delay)) {
              response = early_response;
            } else {
              response = response_cache->driver_memo ? response_cache->driver_memo->calculateLoad(node_id, receiver_id, wave, delay, receiver)
                                                     : FastStaDmpCeff::calcLoadDelaySlew(wave, delay, receiver);
            }
            if (analysis == 0U) {
              early_response = response;
              early_elmore = delay;
            }
          } else if (source[analysis]->slew_driver_model_index == kInvalidFastStaPointIndex
                     && source[analysis]->driver_model_index == kInvalidFastStaPointIndex) {
            response = FastStaDmpCeff::calcInputPortDelaySlew(source[analysis]->slew_ns, delay, transition, receiver);
          }
          if (response.valid) {
            delay_sample = response.wire_delay_ns;
            if (slew_snapshot == nullptr) {
              response_cache->load_slews[begin + load][analysis][edge] = response.load_slew_ns;
            }
          }
        }
      }
    }
    bool complete = true;
    for (std::size_t slot = 0U; slot < loads.size(); ++slot) {
      const auto id = loads[slot];
      if (result.includes(id) && context.nodes[id].domain == FastStaNodeDomain::kLogic && !context.nodes[id].case_value.has_value()) {
        const auto& delays = response_cache->load_delays[begin + slot];
        complete &= delays[0][0] >= 0.0 && delays[0][1] >= 0.0 && delays[1][0] >= 0.0 && delays[1][1] >= 0.0;
      }
    }
    response_cache->complete_nets[net_id] = complete;
  }; const auto propagate_target = [&](FastStaNodeId target_node_id, DriverStates& drivers, std::size_t& conditional_fallback_count,
                                    std::size_t& conditional_extrema_count, LogicArcMemo& arc_memo) -> bool {
    if (context.nodes.at(target_node_id).case_value.has_value()) {
      return true;
    }
    if (!result.includes(target_node_id)) {
      return true;
    }
    for (const auto& [node_id, edge] : traversal.incoming.at(target_node_id)) {
      if (edge.isNet()) {
        const auto& driver_node = context.nodes.at(node_id);
        if (!driver_node.threeStateFunction().empty()
            && FastStaCondition::evaluate(driver_node.threeStateFunction(), FastStaConstraints::caseLookup(context, driver_node.instName()))
                   == FastStaLogicValue::kOne) {
          continue;
        }
        for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
          const auto index = TransitionIndex(transition);
          for (const auto early : {true, false}) {
            const auto analysis_index = early ? 0U : 1U;
            FastStaTimingPoint scratch;
            for (const auto& source : TimingSources(result, node_id, index, early, scratch)) {
              if (!source.valid) {
                continue;
              }
              if (!response_cache) {
                const auto& net = context.nets[edge.model_index]; const auto slot = edge.load_index; const auto* signal = net.reducedSignal(); const auto delay
                    = signal ? signal->loads[slot][analysis_index][index]
                             : FindRcTerminalElmore(net.parasitic(), slot < net.loadRcNodes().size() ? net.loadRcNodes()[slot] : kInvalidFastStaRcNodeId,
                                                    analysis_index, index); const auto* receiver = FindLoadLibertyCell(context, target_node_id); const auto wave = logicDriverTiming(context, source, transition, net.driverPi(analysis_index, index), driver_cache);
                FastStaDmpLoadResult load;
                if (wave.valid)
                  load = FastStaDmpCeff::calcLoadDelaySlew(wave, delay, receiver);
                else if (source.slew_driver_model_index == kInvalidFastStaPointIndex && source.driver_model_index == kInvalidFastStaPointIndex)
                  load = FastStaDmpCeff::calcInputPortDelaySlew(source.slew_ns, delay, transition, receiver);
                if (!load.valid) {
                  return fail("logic_load_timing_unavailable:" + context.nodes.at(edge.to_node_id).name());
                }
                auto candidate = source;
                if (!result.includes(node_id)) {
                  candidate.window = 0U;
                }
                candidate.arrival_ns += FastStaConstraints::applyDerate(load.wire_delay_ns, context, early, false, transition, SdcDerateDelayKind::kNet, {}, {},
                                                                        net.name());
                candidate.slew_ns = load.load_slew_ns;
                candidate.stage_input_node_id = FastStaPointIndexOf(node_id);
                mergeLogicPoint(result, edge.to_node_id, transition, std::move(candidate), early);
                continue;
              }
              const auto load_slot = static_cast<std::size_t>(response_cache->net_load_begin[edge.model_index]) + edge.load_index; const auto delay = response_cache->load_delays[load_slot][analysis_index][index];
              if (delay < 0.0) {
                return fail("logic_load_timing_unavailable:" + context.nodes.at(edge.to_node_id).name());
              }
              auto candidate = source;
              if (!result.includes(node_id)) {
                candidate.window = 0U;
              }
              candidate.arrival_ns += FastStaConstraints::applyDerate(delay, context, early, false, transition, SdcDerateDelayKind::kNet, {}, {},
                                                                      context.nets[edge.model_index].name());
              candidate.slew_ns = slew_snapshot == nullptr ? response_cache->load_slews[load_slot][analysis_index][index] : 0.0;
              candidate.stage_input_node_id = FastStaPointIndexOf(node_id);
              mergeLogicPoint(result, edge.to_node_id, transition, std::move(candidate), early);
            }
          }
        }
        continue;
      }
      const auto& timing_arc = context.logicGraph().arcs.at(edge.model_index);
      ResolvedLogicArc uncached; const ResolvedLogicArc* resolved = nullptr; const auto& instance = context.nodes[target_node_id].instName();
      if (context.case_values.empty() || (!instance.empty() && !constrained_instances.contains(instance))) {
        const LogicArcKey key{timing_arc.cell_master, timing_arc.from_port, timing_arc.to_port, context.nodes[target_node_id].threeStateFunction()};
        const auto memo_result = arc_memo.try_emplace(key);
        const auto entry = memo_result.first;
        const auto inserted = memo_result.second;
        if (inserted) {
          entry->second = findLogicArcIndexes(context, timing_arc);
        }
        resolved = &entry->second;
      } else {
        uncached = findLogicArcIndexes(context, timing_arc);
        resolved = &uncached;
      }
      const auto& arc_selection = resolved->selection; conditional_fallback_count += arc_selection.fallback_count; conditional_extrema_count += arc_selection.extrema_bundle_count;
      if (arc_selection.indexes.empty()) {
        continue;
      }
      CellResponses local; const auto slot = response_cache ? response_cache->cell_response_index[edge.model_index] : 0U;
      auto& cached_responses = response_cache ? response_cache->cell_responses[slot] : local;
      auto* cached_slews = response_cache && slew_snapshot == nullptr ? &response_cache->cell_slews[slot] : nullptr; const auto variant_count = arc_selection.indexes.size();
      for (std::size_t variant = 0U; variant < variant_count; ++variant) {
        const auto arc_index = arc_selection.indexes[variant]; const auto& model = resolved->cell->timing_arcs[arc_index]; const auto& driver_tables = resolved->driver_tables[variant];
        for (const auto input_transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
          std::array<FastStaTransition, 2U> outputs{input_transition, input_transition}; auto output_count = 1U; const bool timing_arc_negative_only = timing_arc.negative_unate && !timing_arc.positive_unate;
          if (model.negative_unate || (!model.positive_unate && timing_arc_negative_only)) {
            outputs.front() = OppositeTransition(input_transition);
          } else {
            const bool timing_arc_positive_only = timing_arc.positive_unate && !timing_arc.negative_unate;
            if (model.positive_unate || timing_arc_positive_only) {
              output_count = 1U;
            } else {
              outputs = {FastStaTransition::kRise, FastStaTransition::kFall};
              output_count = 2U;
            }
          }
          for (std::size_t output_index = 0U; output_index < output_count; ++output_index) {
            const auto output_transition = outputs.at(output_index);
            for (const auto early : {true, false}) {
              const auto analysis_index = early ? 0U : 1U;
              FastStaTimingPoint scratch;
              for (const auto& source : TimingSources(result, node_id, TransitionIndex(input_transition), early, scratch)) {
                if (!source.valid) {
                  continue;
                }
                const auto response = cached_responses.find(FastStaPointIndexOf(arc_index), input_transition, output_transition, analysis_index, cached_slews);
                double gate_delay_ns = 0.0;
                double driver_slew_ns = 0.0;
                bool driver_valid = false;
                FastStaDmpDriverResult computed_driver;
                if (response) {
                  gate_delay_ns = response->gate_delay_ns;
                  driver_slew_ns = response->driver_slew_ns;
                  driver_valid = response->valid;
                } else {
                  const auto driver_pi = logicDriverPi(context, edge.to_node_id, analysis_index, TransitionIndex(output_transition));
                  computed_driver = calculateDriver({driver_cache, edge.to_node_id}, *resolved->cell, arc_index, driver_pi, output_transition, source.slew_ns,
                                                    &driver_tables);
                  gate_delay_ns = computed_driver.gate_delay_ns;
                  driver_slew_ns = computed_driver.driver_slew_ns;
                  driver_valid = computed_driver.valid;
                  if (cached_slews != nullptr) {
                    cached_responses.push_back(CellResponse{.gate_delay_ns = gate_delay_ns,
                                                            .driver_slew_ns = driver_slew_ns,
                                                            .arc_variant_index = FastStaPointIndexOf(arc_index),
                                                            .input_transition = input_transition,
                                                            .output_transition = output_transition,
                                                            .analysis_index = static_cast<std::uint8_t>(analysis_index),
                                                            .valid = driver_valid},
                                               *cached_slews);
                  }
                }
                if (!driver_valid) {
                  continue;
                }
                auto candidate = source;
                if (!result.includes(node_id)) {
                  candidate.window = 0U;
                }
                const auto& target_node = context.nodes[target_node_id];
                candidate.arrival_ns += FastStaConstraints::applyDerate(
                    gate_delay_ns, context, early, false, input_transition, SdcDerateDelayKind::kCell, target_node.instName(),
                    target_node.cellMaster().empty() ? context.symbol(timing_arc.cell_master) : target_node.cellMaster());
                candidate.slew_ns = driver_slew_ns;
                candidate.driver_model_index = FastStaPointIndexOf(edge.model_index);
                candidate.driver_arc_variant_index = FastStaPointIndexOf(arc_index);
                candidate.driver_input_slew_ns = source.slew_ns;
                candidate.slew_driver_model_index = FastStaPointIndexOf(edge.model_index);
                candidate.slew_driver_arc_variant_index = FastStaPointIndexOf(arc_index);
                candidate.slew_driver_input_slew_ns = source.slew_ns;
                candidate.stage_input_node_id = FastStaPointIndexOf(node_id);
                candidate.driver_is_launch = false;
                candidate.slew_driver_is_launch = false; const auto target = result.point(edge.to_node_id, early, TransitionIndex(output_transition)); const bool slew_improves = !target.valid || (early ? candidate.slew_ns < target.slew_ns : candidate.slew_ns > target.slew_ns);
                if (slew_improves && computed_driver.valid) {
                  drivers[analysis_index][TransitionIndex(output_transition)] = std::move(computed_driver);
                }
                mergeLogicPoint(result, edge.to_node_id, output_transition, std::move(candidate), early);
              }
            }
          }
        }
      }
    }
    if (slew_snapshot != nullptr) {
      const auto slewAt = [&](std::size_t state) { return slew_snapshot->point(result, target_node_id, state); };
      for (std::size_t transition_index = 0U; transition_index < 2U; ++transition_index) {
        if (result.compactPathPoint(target_node_id) && !result.path_timing->provenance_overrides.empty()) {
          for (const bool early : {true, false}) {
            auto point = result.point(target_node_id, early, transition_index);
            applySlewState(point, slewAt((early ? 0U : 2U) + transition_index)); result.setPoint(target_node_id, early, transition_index, point);
          }
        } else if (result.compactPathPoint(target_node_id)) {
          auto& points = result.path_timing->points[result.pointStorageIndex(target_node_id)];
          for (const auto state : {transition_index, 2U + transition_index}) {
            const auto slew = slewAt(state);
            if (points.launch[state] != kInvalidFastStaPointIndex && slew.valid) {
              points.slew_ns[state] = slew.slew_ns;
            }
          }
        } else {
          applySlewState(result.mutableStates(target_node_id, true).at(transition_index), slewAt(transition_index));
          applySlewState(result.mutableStates(target_node_id, false).at(transition_index), slewAt(2U + transition_index));
        }
        if (result.tagged) {
          for (const bool early : {true, false}) {
            if (!result.tagStates(target_node_id, early).at(transition_index).empty()) {
              for (auto& state : result.mutableTagStates(target_node_id, early).at(transition_index)) {
                applySlewState(state, slewAt((early ? 0U : 2U) + transition_index));
              }
            }
          }
        }
      }
    }
    return true;
  };
  constexpr std::size_t max_propagation_workers = 8U; const auto worker_count = static_cast<int>(std::clamp(context.worker_count, std::size_t{1}, max_propagation_workers)); std::vector<std::vector<std::size_t>> release_drivers; std::vector<std::vector<std::size_t>> release_inputs;
  const bool has_levels = !traversal.nodes_by_level.empty();
  if (slew_snapshot != nullptr && has_levels) {
    release_drivers.resize(traversal.nodes_by_level.size()); release_inputs.resize(traversal.nodes_by_level.size()); std::vector<std::size_t> driver_last(slew_snapshot->drivers.blockCount()); std::vector<std::size_t> input_last(slew_snapshot->inputs.blockCount());
    for (std::size_t level = 0; level < traversal.nodes_by_level.size(); ++level) {
      for (const auto id : traversal.nodes_by_level[level]) {
        if (!result.includes(id) || context.nodes[id].case_value.has_value()) {
          continue;
        }
        const auto index = result.index(id); const auto slot = slew_snapshot->storage_index.empty() ? index : slew_snapshot->storage_index[index];
        if (!slew_snapshot->compact_nodes.empty() && slew_snapshot->compact_nodes[index]) {
          input_last[slot / decltype(slew_snapshot->inputs)::rows_per_block] = level;
          if (!slew_snapshot->input_drivers.empty()) {
            const auto driver = slew_snapshot->input_drivers[slot];
            if (result.includes(driver)) {
              const auto driver_slot = slew_snapshot->storage_index[result.index(driver)];
              driver_last[driver_slot / decltype(slew_snapshot->drivers)::rows_per_block] = level;
            }
          }
        } else {
          driver_last[slot / decltype(slew_snapshot->drivers)::rows_per_block] = level;
        }
      }
    }
    for (std::size_t block = 0; block < driver_last.size(); ++block) {
      release_drivers[driver_last[block]].push_back(block);
    }
    for (std::size_t block = 0; block < input_last.size(); ++block) {
      release_inputs[input_last[block]].push_back(block);
    }
  }
  std::vector<std::vector<std::size_t>> retain_drivers; std::vector<std::vector<std::size_t>> retain_inputs;
  if (retained_slew != nullptr) {
    retained_slew->drivers.reset(result.electrical.size());
    retained_slew->inputs.reset(result.electrical_inputs.size()); const auto level_count = traversal.nodes_by_level.size(); retain_drivers.resize(level_count); retain_inputs.resize(level_count); std::vector<std::size_t> driver_last(result.electrical.blockCount()); std::vector<std::size_t> input_last(result.electrical_inputs.blockCount()); const auto record = [&](FastStaNodeId id, std::size_t level) {
      if (!result.includes(id)) {
        return;
      }
      const auto slot = result.pointStorageIndex(id);
      if (slot == kInvalidFastStaPointIndex) {
        return;
      }
      if (result.compactPathPoint(id)) {
        input_last[slot / decltype(result.electrical_inputs)::rows_per_block] = level;
      } else {
        driver_last[slot / decltype(result.electrical)::rows_per_block] = level;
      }
    };
    for (std::size_t level = 0U; level < level_count; ++level) {
      for (const auto id : traversal.nodes_by_level[level]) {
        record(id, level);
        if (!result.includes(id) || context.nodes[id].case_value.has_value()) {
          continue;
        }
        for (const auto& [source, edge] : traversal.incoming.at(id)) {
          (void) edge; record(source, level);
        }
      }
    }
    if (level_count == 0U) {
      for (std::size_t block = 0U; block < driver_last.size(); ++block) {
        retained_slew->retainDrivers(result, block);
      }
      for (std::size_t block = 0U; block < input_last.size(); ++block) {
        retained_slew->retainInputs(result, block);
      }
    } else {
      for (std::size_t block = 0U; block < driver_last.size(); ++block) {
        retain_drivers[driver_last[block]].push_back(block);
      }
      for (std::size_t block = 0U; block < input_last.size(); ++block) {
        retain_inputs[input_last[block]].push_back(block);
      }
    }
  }
  std::vector<std::vector<std::size_t>> release_arrival_drivers; std::vector<std::vector<std::size_t>> release_arrival_inputs;
  if (result.capture_paths_only && !result.electrical_pass && !traversal.nodes_by_level.empty()) {
    const auto levels = traversal.nodes_by_level.size(); const auto& timing = *result.path_timing; std::vector<std::size_t> driver_last(timing.waveforms.blockCount()); std::vector<std::size_t> input_last(timing.points.blockCount()); const auto record = [&](FastStaNodeId id, std::size_t level) {
      if (!result.includes(id)) {
        return;
      }
      const auto slot = result.pointStorageIndex(id);
      if (slot == kInvalidFastStaPointIndex) {
        return;
      }
      if (result.compactPathPoint(id)) {
        auto& last = input_last[slot / decltype(timing.points)::rows_per_block];
        last = std::max(last, level);
      } else {
        auto& last = driver_last[slot / decltype(timing.waveforms)::rows_per_block];
        last = std::max(last, level);
      }
    };
    for (std::size_t level = 0U; level < levels; ++level) {
      for (const auto id : traversal.nodes_by_level[level]) {
        record(id, level);
        if (result.includes(id) && !context.nodes[id].case_value.has_value()) {
          for (const auto& incoming : traversal.incoming.at(id)) {
            record(incoming.first, level);
          }
        }
      }
    }
    for (const auto& arc : context.logicGraph().arcs)
      if (context.nodes[arc.to_node_id].domain == FastStaNodeDomain::kClock)
        record(arc.from_node_id, levels);
    for (const auto& check : context.logicGraph().checks) {
      if (check.data_node_id < context.nodes.size()) {
        record(check.data_node_id, levels);
      }
    }
    for (const auto& delay : context.constraints.io_delays) {
      if (!delay.input) {
        const auto port = context.findNodeId(delay.port.name);
        if (port < context.nodes.size() && context.nodes[port].domain == FastStaNodeDomain::kLogic) {
          record(port, levels);
        }
      }
    }
    release_arrival_drivers.resize(levels + 1U); release_arrival_inputs.resize(levels + 1U);
    for (std::size_t block = 0U; block < driver_last.size(); ++block) {
      release_arrival_drivers[driver_last[block]].push_back(block);
    }
    for (std::size_t block = 0U; block < input_last.size(); ++block) {
      release_arrival_inputs[input_last[block]].push_back(block);
    }
  }
  std::atomic<bool> complete{true}; std::exception_ptr worker_exception; std::size_t visited = 0U; std::size_t conditional_fallback_count = 0U; std::size_t conditional_extrema_count = 0U; const auto record_exception = [&] {
#pragma omp critical(icts_logic_propagation_failure)
    {
      if (!worker_exception) {
        worker_exception = std::current_exception();
      }
    }
    complete.store(false, std::memory_order_relaxed);
  };
#define FAST_STA_REDUCTION_CLAUSE reduction(+ : visited, conditional_fallback_count, conditional_extrema_count)
  const bool parallel_enabled = !omp_in_parallel() && worker_count > 1 && context.nodes.size() > 1024U;
#pragma omp parallel num_threads(worker_count) if (parallel_enabled) FAST_STA_REDUCTION_CLAUSE
#undef FAST_STA_REDUCTION_CLAUSE
  {
    try {
      LogicArcMemo arc_memo;
      if (!first_load_slew_blocks.empty() && !first_load_slew_blocks.front().empty()) {
#pragma omp single
        {
          try {
            for (const auto block : first_load_slew_blocks.front()) {
              response_cache->load_slews.ensureBlock(block);
            }
          } catch (...) {
            record_exception();
          }
        }
      }
#pragma omp for schedule(static)
      for (std::ptrdiff_t index = 0; index < std::ssize(context.nets); ++index) {
        const auto& net = context.nets[index];
        if (net.domain != FastStaNetDomain::kLogic || !complete.load(std::memory_order_relaxed)) {
          continue;
        }
        try {
          const auto& driver = context.nodes.at(net.driver_node_id);
          if (!result.includes(net.driver_node_id) || driver.domain != FastStaNodeDomain::kLogic || driver.case_value.has_value()) {
            publishLoads(index, {});
          }
        } catch (...) {
          record_exception();
        }
      }
      for (std::size_t level = 0; level < traversal.nodes_by_level.size(); ++level) {
        const auto& level_nodes = traversal.nodes_by_level[level];
        if (response_cache && slew_snapshot == nullptr) {
          const auto& ends = response_cache->cell_response_level_end; const auto block_size = decltype(response_cache->cell_responses)::rows_per_block; const auto blocks_through = [block_size](std::size_t end) { return (end + block_size - 1U) / block_size; }; const auto first = level == 0U ? 0U : blocks_through(ends[level - 1U]); const auto last = blocks_through(ends[level]); const auto& load_blocks = first_load_slew_blocks[level + 1U];
          if (first != last || !load_blocks.empty()) {
#pragma omp single
            {
              try {
                for (auto block = first; block < last; ++block) {
                  response_cache->cell_responses.ensureBlock(block); response_cache->cell_slews.ensureBlock(block);
                }
                for (const auto block : load_blocks) {
                  response_cache->load_slews.ensureBlock(block);
                }
              } catch (...) {
                record_exception();
              }
            }
          }
        }
        if (result.path_timing) {
          auto& rows = *result.path_timing; const auto level_end = rows.level_ends[level]; const auto waveform_end = level_end.first; const auto point_end = level_end.second; const auto previous_end = level == 0U ? std::pair<std::size_t, std::size_t>{} : rows.level_ends[level - 1U]; const auto waveform_begin = previous_end.first; const auto point_begin = previous_end.second; const auto allocate = [](auto& blocks, std::size_t begin, std::size_t end) {
            const auto size = std::remove_reference_t<decltype(blocks)>::rows_per_block;
            for (auto block = (begin + size - 1U) / size; block < (end + size - 1U) / size; ++block) {
              blocks.ensureBlock(block);
            }
          }; const auto block_count = [](const auto& blocks, std::size_t count) {
            const auto size = std::remove_cvref_t<decltype(blocks)>::rows_per_block; return (count + size - 1U) / size;
          };
          if (block_count(rows.waveforms, waveform_begin) != block_count(rows.waveforms, waveform_end)
              || block_count(rows.points, point_begin) != block_count(rows.points, point_end)) {
#pragma omp single
            {
              try {
                if (result.electrical_pass) {
                  allocate(result.electrical, waveform_begin, waveform_end);
                  allocate(result.electrical_inputs, point_begin, point_end);
                } else {
                  allocate(rows.waveforms, waveform_begin, waveform_end);
                  allocate(rows.points, point_begin, point_end);
                }
              } catch (...) {
                record_exception();
              }
            }
          }
        }
#pragma omp for schedule(guided, 64)
        for (std::ptrdiff_t index = 0; index < std::ssize(level_nodes); ++index) {
          if (!complete.load(std::memory_order_relaxed)) {
            continue;
          }
          const auto id = level_nodes[index];
          if (!result.includes(id) || context.nodes[id].case_value.has_value()) {
            continue;
          }
          ++visited;
          try {
            DriverStates drivers;
            if (propagate_target(id, drivers, conditional_fallback_count, conditional_extrema_count, arc_memo)) {
              for (const auto net_id : context.nodes[id].output_net_ids) {
                publishLoads(net_id, drivers);
              }
            } else {
              complete.store(false, std::memory_order_relaxed);
            }
          } catch (...) {
            record_exception();
          }
        }
        if (!response_cache && (retained_slew || slew_snapshot)) {
#pragma omp single nowait
          {
            try {
              if (retained_slew) {
                for (auto block : retain_drivers[level])
                  retained_slew->retainDrivers(result, block);
                for (auto block : retain_inputs[level])
                  retained_slew->retainInputs(result, block);
              } else {
                for (auto block : release_drivers[level])
                  slew_snapshot->drivers.releaseBlock(block);
                for (auto block : release_inputs[level])
                  slew_snapshot->inputs.releaseBlock(block);
              }
            } catch (...) {
              record_exception();
            }
          }
        }
        if (response_cache && retained_slew != nullptr) {
          const auto rows_per_block = decltype(response_cache->cell_slews)::rows_per_block; const auto load_rows_per_block = decltype(response_cache->load_slews)::rows_per_block; const auto& arc_levels = response_cache->cell_response_level_end; const auto& net_levels = response_cache->net_response_level_end; const auto first_arc = level == 0U ? 0U : arc_levels[level - 1U] / rows_per_block; const auto last_arc = arc_levels[level] / rows_per_block; const auto first_net = level == 0U ? 0U : net_levels[level - 1U] / load_rows_per_block; const auto last_net = net_levels[level] / load_rows_per_block;
          if (first_arc != last_arc || first_net != last_net || !retain_drivers[level].empty() || !retain_inputs[level].empty()) {
#pragma omp single nowait
            {
              try {
                for (auto block = first_arc; block < last_arc; ++block) {
                  response_cache->cell_slews.releaseBlock(block);
                }
                for (auto block = first_net; block < last_net; ++block) {
                  response_cache->load_slews.releaseBlock(block);
                }
                for (const auto block : retain_drivers[level]) {
                  retained_slew->retainDrivers(result, block);
                }
                for (const auto block : retain_inputs[level]) {
                  retained_slew->retainInputs(result, block);
                }
              } catch (...) {
                record_exception();
              }
            }
          }
        }
        if (!release_arrival_drivers.empty() && (!release_arrival_drivers[level].empty() || !release_arrival_inputs[level].empty())) {
#pragma omp single nowait
          {
            for (const auto block : release_arrival_drivers[level]) {
              result.path_timing->waveforms.releaseBlock(block);
            }
            for (const auto block : release_arrival_inputs[level]) {
              result.path_timing->points.releaseBlock(block);
            }
          }
        }
        if (response_cache && slew_snapshot != nullptr) {
          const auto& level_end = response_cache->cell_response_level_end; const auto rows_per_block = decltype(response_cache->cell_responses)::rows_per_block; const auto begin_block = level == 0U ? 0U : level_end[level - 1U] / rows_per_block; const auto end_block = level_end[level] / rows_per_block; const auto load_rows_per_block = decltype(response_cache->load_delays)::rows_per_block; const auto& load_level_end = response_cache->net_response_level_end; const auto load_begin_block = level == 0U ? 0U : load_level_end[level - 1U] / load_rows_per_block; const auto load_end_block = load_level_end[level] / load_rows_per_block;
          if (begin_block == end_block && load_begin_block == load_end_block && release_drivers[level].empty() && release_inputs[level].empty()) {
            continue;
          }
#pragma omp single nowait
          {
            for (auto block = begin_block; block < end_block; ++block) {
              response_cache->cell_responses.releaseBlock(block);
            }
            for (auto block = load_begin_block; block < load_end_block; ++block) {
              response_cache->load_delays.releaseBlock(block);
            }
            for (const auto block : release_drivers[level]) {
              slew_snapshot->drivers.releaseBlock(block);
            }
            for (const auto block : release_inputs[level]) {
              slew_snapshot->inputs.releaseBlock(block);
            }
          }
        }
      }

    } catch (...) {
#pragma omp critical(icts_logic_propagation_failure)
      {
        if (!worker_exception) {
          worker_exception = std::current_exception();
        }
      }
      complete.store(false, std::memory_order_relaxed);
    }
  }
  if (worker_exception) {
    std::rethrow_exception(worker_exception);
  }
  if (!complete.load(std::memory_order_relaxed)) {
    return false;
  }
  result.visited_logic_node_count += visited; result.conditional_fallback_arc_count += conditional_fallback_count; result.conditional_extrema_bundle_count += conditional_extrema_count; return true;
}; auto PropagateLogicTiming(const FastStaContext& context, const LogicTraversal& traversal, LogicAnalysis& result, LogicResponseCache* response_cache,
                          LogicSlewSnapshot* slew_snapshot, LogicSlewSnapshot* retained_slew) -> bool
{
  return propagateLogicTimingImpl(context, traversal, result, response_cache, slew_snapshot, retained_slew);
}
}  // namespace icts::fast_sta
// clang-format on
