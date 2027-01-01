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
 * @file FastSTAEvents.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-05
 * @brief Exact path eligibility, CRPR/CPPR common-path pessimism removal, and clock-event checks.
 */
#include "FastSTAEvents.hh"

#include <algorithm>
#include <array>
#include <boost/container/small_vector.hpp>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAConstraints.hh"

namespace icts {
namespace {
constexpr std::size_t kOutputDelayGroupIndex = 5U;
}
namespace {

auto delta(const std::unordered_map<FastStaNodeId, double>& deltas, FastStaNodeId node) -> double
{
  const auto found = deltas.find(node);
  return found == deltas.end() ? 0.0 : found->second;
}

auto endpointDelay(const FastStaContext& context, FastStaNodeId node_id, bool early) -> double
{
  const auto found = context.endpoint_insertion_delay_ns.find(node_id);
  return found == context.endpoint_insertion_delay_ns.end() ? 0.0 : found->second.at(early ? 0U : 1U);
}

auto deratedDataDelay(const FastStaContext& context, bool setup, FastStaTransition transition, double nominal) -> double
{
  const auto analysis = setup ? 1U : 0U;
  const auto edge = transition == FastStaTransition::kRise ? 0U : 1U;
  const auto factor = context.constraints.data_path_derate.at(analysis).at(edge);
  return factor == 1.0 ? nominal : nominal + (factor - 1.0) * std::abs(nominal);
}

auto timingCheckName(const FastStaTimingCheck& check, bool setup) -> const char*
{
  if (check.asynchronous) {
    return setup ? "recovery" : "removal";
  }
  return setup ? "setup" : "hold";
}

auto clockConstraintUncertainty(const FastStaContext& context, const FastStaTimingPoint& data, const FastStaTimingPoint& capture, bool setup) -> double
{
  const auto transitionMatches = [](SdcTransition selected, FastStaTransition edge) -> bool {
    return selected == SdcTransition::kBoth || (selected == SdcTransition::kRise && edge == FastStaTransition::kRise)
           || (selected == SdcTransition::kFall && edge == FastStaTransition::kFall);
  };
  double result = 0.0;
  for (const auto& uncertainty : context.constraints.clock_uncertainties) {
    if ((setup ? !uncertainty.setup : !uncertainty.hold) || !transitionMatches(uncertainty.from_transition, data.launch_clock_transition)
        || !transitionMatches(uncertainty.to_transition, capture.launch_clock_transition)
        || (!uncertainty.from_clocks.empty() && !uncertainty.from_clocks.contains(data.clockName()))
        || (!uncertainty.to_clocks.empty() && !uncertainty.to_clocks.contains(capture.clockName()))) {
      continue;
    }
    result = std::max(result, uncertainty.value_ns);
  }
  return result;
}

auto pinConstraintUncertainty(const FastStaContext& context, const FastStaTimingCheck& check, const FastStaTimingPoint& capture, bool setup) -> double
{
  if (check.data_node_id >= context.nodes.size()) {
    return 0.0;
  }
  const auto& pin_name = context.nodes.at(check.data_node_id).name();
  double result = 0.0;
  for (const auto& uncertainty : context.constraints.pin_uncertainties) {
    if (uncertainty.pin.name != pin_name || uncertainty.clock_name != capture.clockName()) {
      continue;
    }
    const auto value = setup ? uncertainty.setup_ns : uncertainty.hold_ns;
    if (value.has_value()) {
      result = std::max(result, *value);
    }
  }
  return result;
}

auto clockUncertainty(const FastStaContext& context, const FastStaTimingCheck& check, const FastStaTimingPoint& data, const FastStaTimingPoint& capture,
                      bool setup) -> double
{
  double result = 0.0;
  const auto* launch = FastStaConstraints::clock(context, data.clockName());
  if (launch != nullptr) {
    result = std::max(result, setup ? launch->setup_uncertainty_ns : launch->hold_uncertainty_ns);
  }
  const auto* target = FastStaConstraints::clock(context, capture.clockName());
  if (target != nullptr) {
    result = std::max(result, setup ? target->setup_uncertainty_ns : target->hold_uncertainty_ns);
  }
  result = std::max(result, clockConstraintUncertainty(context, data, capture, setup));
  result = std::max(result, pinConstraintUncertainty(context, check, capture, setup));
  return result;
}

// A Euclidean clock-period lattice avoids enumerating the common hyperperiod.
// Scale-relative machine precision handles floating-point cancellation, not a
// physical timing guard band; the final signed slack is never clamped.
auto periodLattice(double launch, double capture) -> double
{
  auto larger = std::max(launch, capture);
  auto smaller = std::min(launch, capture);
  const auto cancellation = 16.0 * std::numeric_limits<double>::epsilon() * larger;
  while (smaller > cancellation) {
    const auto remainder = std::fmod(larger, smaller);
    larger = smaller;
    smaller = std::min(remainder, std::abs(smaller - remainder));
  }
  return larger;
}

auto transitionIndex(FastStaTransition edge) -> std::size_t
{
  return edge == FastStaTransition::kRise ? 0U : 1U;
}

auto oppositeEdge(FastStaTransition edge) -> FastStaTransition
{
  return edge == FastStaTransition::kRise ? FastStaTransition::kFall : FastStaTransition::kRise;
}

auto lookupClockPoint(const FastStaContext& context, FastStaNodeId node_id, bool early, FastStaTransition source_edge, FastStaTransition local_edge)
    -> const FastStaTimingPoint*
{
  if (node_id >= context.nodes.size()) {
    return nullptr;
  }
  const auto& side = context.nodes[node_id].side();
  const auto src_idx = transitionIndex(source_edge);
  const auto loc_idx = transitionIndex(local_edge);
  const auto& matrix = early ? side.clock_early_timing : side.clock_late_timing;
  if (const auto& pt = matrix.at(src_idx).at(loc_idx); pt.valid) {
    return &pt;
  }
  const auto& scalar = (early ? side.early_timing : side.late_timing).at(loc_idx);
  if (scalar.valid && scalar.launch_clock_transition == source_edge) {
    return &scalar;
  }
  return nullptr;
}

struct ClockPathStep
{
  FastStaNodeId node_id = kInvalidFastStaNodeId;
  FastStaTransition source_edge = FastStaTransition::kRise;
  FastStaTransition local_edge = FastStaTransition::kRise;
};

auto stepClockPredecessor(const FastStaContext& context, const ClockPathStep& current, bool early) -> std::optional<ClockPathStep>
{
  const auto* cur_pt = lookupClockPoint(context, current.node_id, early, current.source_edge, current.local_edge);
  if (cur_pt == nullptr || cur_pt->stage_input_node_id == kInvalidFastStaPointIndex || cur_pt->stage_input_node_id == current.node_id
      || cur_pt->stage_input_node_id >= context.nodes.size()) {
    return std::nullopt;
  }
  const FastStaNodeId prev_id = cur_pt->stage_input_node_id;
  const auto& cur_node = context.nodes[current.node_id];
  const auto& prev_node = context.nodes[prev_id];

  // Net wire edge preserves both source and local clock transitions.
  const bool is_net = cur_node.incoming_net_id < context.nets.size() && context.nets[cur_node.incoming_net_id].driver_node_id == prev_id;
  if (is_net) {
    if (lookupClockPoint(context, prev_id, early, current.source_edge, current.local_edge) != nullptr) {
      return ClockPathStep{prev_id, current.source_edge, current.local_edge};
    }
    return std::nullopt;
  }

  // Cell edge (buffer, inverter, clock gate, mux, or generated clock divider).
  const FastStaLibertyArc* arc = nullptr;
  if (const auto cell_it = context.liberty_cell_by_master.find(cur_node.cellMaster()); cell_it != context.liberty_cell_by_master.end()) {
    const auto& cell = cell_it->second;
    if (!cell.timing_arcs.empty() && cur_pt->driver_arc_variant_index < cell.timing_arcs.size()) {
      arc = &cell.timing_arcs[cur_pt->driver_arc_variant_index];
    } else {
      arc = &cell.timing_arc;
    }
  }

  std::array<FastStaTransition, 2U> loc_candidates{current.local_edge, oppositeEdge(current.local_edge)};
  std::size_t loc_count = 2U;
  if (arc != nullptr && arc->edge_triggered) {
    loc_candidates[0] = arc->trigger_transition;
    loc_count = 1U;
  } else if (arc != nullptr && arc->negative_unate && !arc->positive_unate) {
    loc_candidates[0] = oppositeEdge(current.local_edge);
    loc_count = 1U;
  } else if (arc != nullptr && arc->positive_unate && !arc->negative_unate) {
    loc_candidates[0] = current.local_edge;
    loc_count = 1U;
  }

  const bool same_clock = cur_node.side().clock_name.empty() || prev_node.side().clock_name.empty()
                          || cur_node.side().clock_name == prev_node.side().clock_name;
  std::array<FastStaTransition, 2U> src_candidates{current.source_edge, oppositeEdge(current.source_edge)};
  std::size_t src_count = (same_clock && !(arc != nullptr && arc->edge_triggered)) ? 1U : 2U;

  std::optional<ClockPathStep> best_step;
  double best_slew_diff = std::numeric_limits<double>::infinity();
  double best_arrival_gap = std::numeric_limits<double>::infinity();
  const auto try_candidates = [&](std::size_t s_count) -> void {
    for (std::size_t li = 0U; li < loc_count; ++li) {
      const auto loc = loc_candidates[li];
      for (std::size_t si = 0U; si < s_count; ++si) {
        const auto src = src_candidates[si];
        const auto* prev_pt = lookupClockPoint(context, prev_id, early, src, loc);
        if (prev_pt == nullptr) {
          continue;
        }
        const double slew_diff = std::abs(prev_pt->slew_ns - cur_pt->driver_input_slew_ns);
        const double arrival_gap = cur_pt->arrival_ns - prev_pt->arrival_ns;
        const double penalized_gap = arrival_gap >= -1e-12 ? std::max(0.0, arrival_gap) : (1e9 - arrival_gap);
        const bool better = !best_step.has_value() || slew_diff < best_slew_diff - 1e-12
                            || (std::abs(slew_diff - best_slew_diff) <= 1e-12 && penalized_gap < best_arrival_gap - 1e-12);
        if (better) {
          best_step = ClockPathStep{prev_id, src, loc};
          best_slew_diff = slew_diff;
          best_arrival_gap = penalized_gap;
        }
      }
    }
  };
  try_candidates(src_count);
  if (!best_step.has_value() && src_count == 1U) {
    try_candidates(2U);
  }
  return best_step;
}

auto traceClockAncestors(const FastStaContext& context, ClockPathStep start, bool early) -> boost::container::small_vector<ClockPathStep, 32U>
{
  boost::container::small_vector<ClockPathStep, 32U> chain;
  if (lookupClockPoint(context, start.node_id, early, start.source_edge, start.local_edge) == nullptr) {
    return chain;
  }
  chain.push_back(start);
  const std::size_t limit = context.nodes.size();
  for (std::size_t depth = 0U; depth < limit; ++depth) {
    const auto prev = stepClockPredecessor(context, chain.back(), early);
    if (!prev.has_value()) {
      break;
    }
    const bool cycle = std::ranges::any_of(chain, [&](const ClockPathStep& step) -> bool { return step.node_id == prev->node_id; });
    if (cycle) {
      break;
    }
    chain.push_back(*prev);
  }
  return chain;
}

}  // namespace

void FastStaGateBatch::Summary::add(double slack)
{
  worst = std::min(worst, slack);
  sum += std::min(0.0, slack);
  minimum = std::min(minimum, slack);
}

void FastStaGateBatch::Summary::flush()
{
  endpoints += minimum;
  minimum = 0;
}

auto FastStaGateBatch::Summary::preserves(const Summary& floor) const -> bool
{
  constexpr double kWorstTolerance = 1e-5;
  const double sum_tolerance = std::max(1e-5, 1e-6 * std::abs(floor.sum));
  const double endpoints_tolerance = std::max(1e-5, 1e-6 * std::abs(floor.endpoints));
  return std::isfinite(worst) && std::isfinite(sum) && std::isfinite(endpoints) && std::isfinite(floor.worst) && std::isfinite(floor.sum)
         && std::isfinite(floor.endpoints) && worst >= floor.worst - kWorstTolerance && sum >= floor.sum - sum_tolerance
         && endpoints >= floor.endpoints - endpoints_tolerance;
}

void FastStaGateBatch::reject(const char* why, const Group& group, Witness event, unsigned side)
{
  if (reason.empty()) {
    reason = why;
    rejected = group;
    rejected_side = side;
    failed = event.ep;
  }
  failures.push_back(event);
  valid = false;
}

void FastStaGateBatch::begin(Phase next, std::size_t nodes)
{
  phase = next;
  valid = nodes > 0 && nodes <= UINT32_MAX && (phase == Phase::kInput || nodes == node_count);
  node_count = nodes;
  failed_pin.clear();
  failed_clock_pins.clear();
  failures.clear();
  reason.clear();
  failed_group.clear();
  if (phase == Phase::kInput)
    groups.clear();
  count = 0;
  endpoint = failed = UINT32_MAX;
  events.clear();
  recovered.clear();
  for (auto& [key, state] : groups) {
    state.trial = {};
    state.losses.clear();
    state.worst = std::numeric_limits<double>::infinity();
    for (auto& [high, page] : state.pages)
      page.cursor = 0;
  }
}

void FastStaGateBatch::observe(const Group& group, std::uint32_t ep, std::uint32_t ck, unsigned edges, double raw, double corrected, double zero, double delta,
                               const char* status, std::uint32_t launch)
{
  const Witness event{ep, launch, ck - 1U};
  if (ep != endpoint) {
    flush();
    endpoint = ep;
  }
  if (ep >= node_count || ck > node_count || edges >= 16U || (ck == 0) != std::get<kOutputDelayGroupIndex>(group) || !std::isfinite(raw)
      || !std::isfinite(corrected) || !std::isfinite(zero) || !std::isfinite(delta)) {
    reject("key_mismatch", group, event);
    return;
  }
  auto it = phase == Phase::kInput ? groups.try_emplace(group).first : groups.find(group);
  if (it == groups.end()) {
    reject("group_missing", group, event);
    return;
  }
  auto& state = it->second;
  if (state.key == nullptr)
    state.id = groups.size() - 1;
  state.key = &it->first;
  state.status = status;
  if (phase == Phase::kInput)
    state.bare = std::min(state.bare, zero);
  if (raw < state.worst) {
    state.worst = raw;
    state.delta = delta;
    state.worst_event = event;
  }
  events.push_back({&state, ck, edges, raw, corrected, launch});
}

void FastStaGateBatch::flush()
{
  const auto order = [](const Event& e) -> std::tuple<unsigned long, unsigned int, unsigned int> { return std::tuple{e.state->id, e.ck, e.edges}; };
  std::ranges::sort(events, {}, order);
  for (std::size_t i = 0; i < events.size();) {
    auto row = events[i++];
    while (i < events.size() && order(events[i]) == order(row)) {
      if (events[i].raw < row.raw)
        row.launch = events[i].launch;
      row.raw = std::min(row.raw, events[i].raw);
      row.corrected = std::min(row.corrected, events[i++].corrected);
    }
    auto& state = *row.state;
    const auto high = row.ck >> 26;
    const auto word = (std::uint64_t{endpoint} << 32) | static_cast<std::uint32_t>((row.ck << 6) | (row.edges << 2));
    const auto flags = static_cast<unsigned>(row.raw < 0) | (static_cast<unsigned>(row.corrected < 0) << 1);
    ++count;
    if (phase == Phase::kInput) {
      state.pages[high].keys.push_back(word | flags);
      continue;
    }
    const Witness event{endpoint, row.launch, row.ck - 1U};
    const auto it = state.pages.find(high);
    if (it == state.pages.end() || it->second.cursor >= it->second.keys.size()) {
      reject("key_mismatch", *state.key, event);
      continue;
    }
    auto& saved = it->second.keys[it->second.cursor++];
    if ((saved & ~std::uint64_t{3}) != word || (phase != Phase::kReference && ((flags & ~saved) != 0U))) {
      reject((saved & ~std::uint64_t{3}) != word ? "key_mismatch" : "new_negative", *state.key, event, ((flags & ~saved & 1U) != 0U) ? 0 : 1);
    } else if (phase == Phase::kReference) {
      saved = word | flags;
    } else if (phase == Phase::kTrial && (saved & 3U) != flags) {
      recovered.emplace_back(&saved, flags);
    }
    if ((flags != 0U) && phase == Phase::kReference)
      it->second.negatives[it->second.cursor] = {row.raw, row.corrected};
    if ((flags != 0U) && phase == Phase::kTrial) {
      const auto base = it->second.negatives.find(it->second.cursor);
      if (base != it->second.negatives.end() && (row.raw < base->second[0] || row.corrected < base->second[1]))
        state.losses.push_back(event);
    }
    state.trial[0].add(row.raw);
    state.trial[1].add(row.corrected);
    if (i == events.size() || events[i].state != &state)
      for (auto& totals : state.trial)
        totals.flush();
  }
  events.clear();
}

auto FastStaGateBatch::finish() -> bool
{
  flush();
  if (!valid || (count == 0U) || !holds.empty()) {
    if (reason.empty())
      reason = holds.empty() && valid ? "key_mismatch" : "unmatched_holds";
    return false;
  }
  for (auto& [key, state] : groups) {
    for (auto& [high, page] : state.pages) {
      if (phase != Phase::kInput && page.cursor != page.keys.size()) {
        reject("key_mismatch", key, state.worst_event);
        return false;
      }
    }
    if (phase == Phase::kTrial || phase == Phase::kFinal)
      for (auto side : {0U, 1U})
        if (!state.trial[side].preserves(state.original[side]) || !state.trial[side].preserves(state.retained[side])) {
          reject("group_summary_loss", key, state.losses.empty() ? state.worst_event : state.losses.front(), side);
          if (state.losses.size() > 1)
            failures.insert(failures.end(), state.losses.begin() + 1, state.losses.end());
          break;
        }
  }
  if (!valid)
    return false;
  if (phase == Phase::kReference || phase == Phase::kTrial) {
    for (auto& [key, state] : groups) {
      if (phase == Phase::kReference)
        state.original = state.trial;
      state.retained = state.trial;
    }
    for (auto [word, flags] : recovered)
      *word = (*word & ~std::uint64_t{3}) | flags;
  }
  return true;
}

auto FastStaEvents::role(const FastStaContext& context, const FastStaTimingPoint& point) -> FastStaLaunchRole
{
  if (point.launch_node_id >= context.nodes.size() || point.launch_clock_node_id >= context.nodes.size())
    return FastStaLaunchRole::kPort;
  const auto& origin = context.nodes[point.launch_node_id];
  const auto& exit = context.nodes[point.launch_clock_node_id];
  if (origin.domain == FastStaNodeDomain::kClock)
    return exit.top_level ? FastStaLaunchRole::kPort : FastStaLaunchRole::kClockData;
  return origin.top_level ? FastStaLaunchRole::kPort : FastStaLaunchRole::kRegister;
}

auto FastStaEvents::rule(const FastStaContext& context, const FastStaTimingCheck& check, FastStaTransition transition, const FastStaTimingPoint& data,
                         const FastStaTimingPoint& capture) -> Rule
{
  Rule result;
  const auto& from = data.clockName();
  const auto& to = capture.clockName();
  if (from.empty() || to.empty())
    return result;
  const auto& sdc = context.constraints;
  for (const auto& declaration : sdc.clock_groups) {
    if (from == to)
      continue;
    const auto group
        = [&](const auto& name) -> auto { return std::ranges::find_if(declaration.groups, [&](const auto& names) -> auto { return names.contains(name); }); };
    const auto a = group(from);
    const auto b = group(to);
    if (a == b || (declaration.groups.size() != 1U && (a == declaration.groups.end() || b == declaration.groups.end())))
      continue;
    if (!declaration.allow_paths) {
      const auto* const status = declaration.type == SdcClockGroupType::kAsynchronous ? "asynchronous" : "exclusive_clock_group";
      return {.exempt = true, .budget = {}, .status = status};
    }
    result.status = "allow_paths";
  }
  const auto matches = [&](const auto& objects, FastStaNodeId node_id, const auto& name) -> auto {
    return objects.empty() || std::ranges::any_of(objects, [&](const auto& ref) -> auto {
             return ref.kind == SdcObjectKind::kClock ? ref.name == name && FastStaConstraints::clock(context, ref.name)
                                                      : FastStaConstraints::matches(context, ref, node_id);
           });
  };
  const bool setup = check.kind == FastStaTimingCheckKind::kSetup;
  for (std::size_t i = 0; i < sdc.path_exceptions.size(); ++i) {
    const auto& ex = sdc.path_exceptions[i];
    if (ex.probe || !ex.through.empty() || !(setup ? ex.setup : ex.hold) || !(transition == FastStaTransition::kRise ? ex.rise : ex.fall)
        || !FastStaConstraints::transitionMatches(ex.from_transition, data.launch_clock_transition)
        || !FastStaConstraints::transitionMatches(ex.to_transition, capture.launch_clock_transition) || !matches(ex.from_objects, data.launch_node_id, from)
        || !matches(ex.to_objects, check.data_node_id, to))
      continue;
    if (ex.type == SdcExceptionType::kFalsePath)
      return {.exempt = true, .budget = {}, .cycle_adjustment_ns = 0.0, .index = i + 1, .status = setup ? "false_path_setup" : "false_path_hold"};
    if (ex.type == SdcExceptionType::kMulticycle) {
      const auto multiplier = setup ? ex.setup_multiplier : ex.hold_multiplier;
      if (multiplier && *multiplier > 0) {
        const auto period = FastStaConstraints::period(context, capture.clockName());
        const auto adjustment = setup ? static_cast<double>(*multiplier - 1) * period : -static_cast<double>(*multiplier) * period;
        result.cycle_adjustment_ns = setup ? std::max(result.cycle_adjustment_ns, adjustment) : std::min(result.cycle_adjustment_ns, adjustment);
      }
    }
    if (ex.type == SdcExceptionType::kMaxDelay && setup && ex.ignore_clock_latency && std::isfinite(ex.delay_ns)
        && (!result.budget || ex.delay_ns < *result.budget))
      result = {.budget = ex.delay_ns, .index = i + 1, .status = "max_delay_ignore_clock_latency"};
  }
  return result;
}

auto FastStaEvents::sameTag(const FastStaTimingPoint& lhs, const FastStaTimingPoint& rhs) -> bool
{
  return lhs.clock == rhs.clock && lhs.launch_clock_transition == rhs.launch_clock_transition;
}

auto FastStaEvents::hasClockCrprDivergence(const FastStaContext& context) -> bool
{
  if (context.crpr_mode == FastStaCrprMode::kDisabled) {
    return false;
  }
  if (!context.constraints.timing_derates.empty()) {
    return true;
  }
  for (const auto& node : context.nodes) {
    if (node.domain != FastStaNodeDomain::kClock || node.clock_inactive || !node.hasSide()) {
      continue;
    }
    const auto& side = node.side();
    for (std::size_t edge = 0U; edge < 2U; ++edge) {
      const auto& early = side.early_timing.at(edge);
      const auto& late = side.late_timing.at(edge);
      if (early.valid && late.valid && early.arrival_ns != late.arrival_ns) {
        return true;
      }
      for (std::size_t src = 0U; src < 2U; ++src) {
        const auto& m_early = side.clock_early_timing.at(src).at(edge);
        const auto& m_late = side.clock_late_timing.at(src).at(edge);
        if (m_early.valid && m_late.valid && m_early.arrival_ns != m_late.arrival_ns) {
          return true;
        }
      }
    }
  }
  return false;
}

auto FastStaEvents::crpr(const FastStaContext& context, FastStaNodeId launch_clock_node_id, const std::string& launch_clock_name,
                         FastStaTransition launch_source_edge, std::optional<FastStaTransition> launch_pin_edge, FastStaNodeId capture_clock_node_id,
                         const std::string& capture_clock_name, FastStaTransition capture_source_edge, FastStaTransition capture_pin_edge, bool setup) -> double
{
  if (context.crpr_mode == FastStaCrprMode::kDisabled || launch_clock_node_id >= context.nodes.size() || capture_clock_node_id >= context.nodes.size()) {
    return 0.0;
  }
  const auto& launch_node = context.nodes[launch_clock_node_id];
  const auto& capture_node = context.nodes[capture_clock_node_id];
  if (launch_node.domain != FastStaNodeDomain::kClock || capture_node.domain != FastStaNodeDomain::kClock || launch_node.clock_inactive
      || capture_node.clock_inactive) {
    return 0.0;
  }
  (void) launch_clock_name;
  (void) capture_clock_name;
  const bool src_early = !setup;
  const bool tgt_early = setup;
  FastStaTransition resolved_launch_pin_edge = launch_source_edge;
  if (launch_pin_edge.has_value()) {
    resolved_launch_pin_edge = *launch_pin_edge;
  } else if (lookupClockPoint(context, launch_clock_node_id, src_early, launch_source_edge, launch_source_edge) == nullptr) {
    const auto opp = oppositeEdge(launch_source_edge);
    if (lookupClockPoint(context, launch_clock_node_id, src_early, launch_source_edge, opp) == nullptr) {
      return 0.0;
    }
    resolved_launch_pin_edge = opp;
  }
  const auto src_chain = traceClockAncestors(context, {launch_clock_node_id, launch_source_edge, resolved_launch_pin_edge}, src_early);
  if (src_chain.empty()) {
    return 0.0;
  }
  const auto tgt_chain = traceClockAncestors(context, {capture_clock_node_id, capture_source_edge, capture_pin_edge}, tgt_early);
  if (tgt_chain.empty()) {
    return 0.0;
  }
  for (const auto& src_step : src_chain) {
    for (const auto& tgt_step : tgt_chain) {
      if (src_step.node_id != tgt_step.node_id) {
        continue;
      }
      if (context.crpr_mode == FastStaCrprMode::kSameTransition && src_step.local_edge != tgt_step.local_edge) {
        return 0.0;
      }
      const auto* src_early_pt = lookupClockPoint(context, src_step.node_id, true, src_step.source_edge, src_step.local_edge);
      const auto* src_late_pt = lookupClockPoint(context, src_step.node_id, false, src_step.source_edge, src_step.local_edge);
      const auto* tgt_early_pt = lookupClockPoint(context, tgt_step.node_id, true, tgt_step.source_edge, tgt_step.local_edge);
      const auto* tgt_late_pt = lookupClockPoint(context, tgt_step.node_id, false, tgt_step.source_edge, tgt_step.local_edge);
      if (src_early_pt == nullptr || src_late_pt == nullptr || tgt_early_pt == nullptr || tgt_late_pt == nullptr) {
        return 0.0;
      }
      const double src_delta = std::abs(src_late_pt->arrival_ns - src_early_pt->arrival_ns);
      const double tgt_delta = std::abs(tgt_late_pt->arrival_ns - tgt_early_pt->arrival_ns);
      return std::min(src_delta, tgt_delta);
    }
  }
  return 0.0;
}

auto FastStaEvents::measure(const FastStaContext& context, const FastStaTimingCheck& check, const FastStaTimingPoint& data, const FastStaTimingPoint& capture,
                            double requirement_ns, double cycle_adjustment_ns, const std::unordered_map<FastStaNodeId, double>& clock_deltas,
                            std::optional<double> budget) -> RelationTiming
{
  const auto setup = check.kind == FastStaTimingCheckKind::kSetup;
  const auto launch_clock_arrival = data.launch_clock_arrival_ns + endpointDelay(context, data.launch_clock_node_id, !setup);
  const auto capture_clock_arrival = capture.arrival_ns + endpointDelay(context, check.clock_node_id, setup);
  const auto uncertainty = clockUncertainty(context, check, data, capture, setup);
  const auto effective_requirement = requirement_ns + uncertainty;
  const auto launch_period = FastStaConstraints::period(context, data.clockName());
  const auto capture_period = FastStaConstraints::period(context, capture.clockName());
  const auto launch_phase = FastStaConstraints::phase(context, data.clockName(), data.launch_clock_transition);
  if (budget) {
    const double raw_delay = data.arrival_ns - launch_phase - launch_clock_arrival;
    const double delay = context.constraints.timing_derates.empty() ? deratedDataDelay(context, setup, data.launch_clock_transition, raw_delay) : raw_delay;
    return {delay, *budget - effective_requirement, *budget - delay - effective_requirement, 0.0, 0.0};
  }
  const auto capture_phase = FastStaConstraints::phase(context, capture.clockName(), capture.launch_clock_transition);
  const auto lattice = periodLattice(launch_period, capture_period);
  auto separation = std::fmod(capture_phase - launch_phase, lattice);
  if (separation <= 16.0 * std::numeric_limits<double>::epsilon() * lattice) {
    separation += lattice;
  }
  if (!setup) {
    separation -= lattice;
  }
  separation += cycle_adjustment_ns;
  // Select the earliest non-negative pair on both actual event trains.  This
  // retains the launch-cycle shift for generated and inverted checks, instead
  // of reporting equivalent slack at a fictitious negative capture event.
  auto capture_cycle = std::max(0.0, std::ceil((launch_phase + separation - capture_phase) / capture_period - 16.0 * std::numeric_limits<double>::epsilon()));
  auto capture_event = capture_phase + capture_cycle * capture_period;
  auto launch_event = capture_event - separation;
  const auto maximum_pairings = std::max(1.0, std::round(launch_period / lattice));
  for (std::size_t pairing = 0U; static_cast<double>(pairing) < maximum_pairings; ++pairing) {
    const auto launch_cycles = (launch_event - launch_phase) / launch_period;
    if (std::abs(launch_cycles - std::round(launch_cycles)) <= 32.0 * std::numeric_limits<double>::epsilon() * std::max(1.0, std::abs(launch_cycles))) {
      break;
    }
    capture_event += capture_period;
    launch_event = capture_event - separation;
  }
  double crpr_ns = 0.0;
  if (!check.output_delay && data.launch_clock_node_id != kInvalidFastStaPointIndex) {
    const std::optional<FastStaTransition> launch_pin_edge
        = data.has_launch_clock_pin_transition
              ? std::optional{data.launch_clock_pin_fall ? FastStaTransition::kFall : FastStaTransition::kRise}
              : std::nullopt;
    crpr_ns = crpr(context, data.launch_clock_node_id, data.clockName(), data.launch_clock_transition, launch_pin_edge, check.clock_node_id,
                   capture.clockName(), capture.launch_clock_transition, check.clock_transition, setup);
  }
  const double raw_data_delay = data.arrival_ns - launch_phase - launch_clock_arrival;
  const double data_delay = context.constraints.timing_derates.empty() ? deratedDataDelay(context, setup, data.launch_clock_transition, raw_data_delay)
                                                                       : raw_data_delay;
  const double capture_arrival = capture_clock_arrival + delta(clock_deltas, check.clock_node_id);
  const auto arrival = launch_event + launch_clock_arrival + data_delay;
  const auto required = launch_event + separation + capture_arrival + (setup ? (-effective_requirement + crpr_ns) : (effective_requirement - crpr_ns));
  const auto slack = setup ? required - arrival : arrival - required;
  const auto adverse_skew = (setup ? 1.0 : -1.0) * (launch_clock_arrival - capture_arrival) - crpr_ns;
  return {arrival, required, slack, adverse_skew, crpr_ns};
}

auto FastStaEvents::relationIdentity(const FastStaContext& context, const FastStaTimingCheck& check, FastStaTransition transition,
                                     const FastStaTimingPoint& data, const FastStaTimingPoint& capture) -> std::string
{
  const bool setup = check.kind == FastStaTimingCheckKind::kSetup;
  const auto& launch_name = context.nodes.at(data.launch_node_id).name();
  const auto launch_clock_pin = data.launch_clock_node_id < context.nodes.size() ? context.nodes[data.launch_clock_node_id].name() : std::string{};
  const auto& endpoint_name = context.nodes.at(check.data_node_id).name();
  const auto edge_name = [](FastStaTransition edge) -> const char* { return edge == FastStaTransition::kRise ? "rise" : "fall"; };
  const auto* const check_name = timingCheckName(check, setup);
  const std::string_view prefix = check.clock_gating ? "gating_" : "";
  const auto clock_pin_name = check.output_delay ? std::string{} : context.nodes.at(check.clock_node_id).name();
  const std::string_view fields[] = {data.clockName(),
                                     "|",
                                     capture.clockName(),
                                     "|",
                                     launch_name,
                                     "|",
                                     endpoint_name,
                                     "|",
                                     check.output_delay ? "output_" : prefix,
                                     check_name,
                                     "|",
                                     edge_name(transition),
                                     "|",
                                     edge_name(data.launch_clock_transition),
                                     "|",
                                     edge_name(capture.launch_clock_transition),
                                     "|",
                                     clock_pin_name,
                                     "|",
                                     launch_clock_pin,
                                     "|",
                                     edge_name(check.clock_transition)};
  std::size_t size = 0U;
  for (const auto field : fields) {
    size += field.size();
  }
  std::string identity;
  identity.reserve(size);
  for (const auto field : fields) {
    identity.append(field);
  }
  return identity;
}

auto FastStaEvents::relation(const FastStaContext& context, const FastStaTimingCheck& check, FastStaTransition transition, const FastStaTimingPoint& data,
                             const FastStaTimingPoint& capture, double requirement_ns, const std::unordered_map<FastStaNodeId, double>& clock_deltas)
    -> std::optional<FastStaTimingRelationFact>
{
  const auto exception = rule(context, check, transition, data, capture);
  if (exception.exempt)
    return std::nullopt;
  const auto timing = measure(context, check, data, capture, requirement_ns, exception.cycle_adjustment_ns, clock_deltas, exception.budget);
  return FastStaTimingRelationFact{
      .relation_id = relationIdentity(context, check, transition, data, capture),
      .launch_pin_name = context.nodes.at(data.launch_node_id).name(),
      .capture_pin_name = context.nodes.at(check.data_node_id).name(),
      .launch_node_id = data.launch_node_id,
      .capture_node_id = check.data_node_id,
      .launch_clock_node_id = data.launch_clock_node_id == kInvalidFastStaPointIndex ? kInvalidFastStaNodeId : data.launch_clock_node_id,
      .capture_clock_node_id = check.output_delay ? kInvalidFastStaNodeId : check.clock_node_id,
      .check = check.kind,
      .data_transition = transition,
      .launch_clock_transition = data.launch_clock_transition,
      .capture_clock_transition = capture.launch_clock_transition,
      .slack_ns = timing.slack_ns,
      .uncertainty = {.numerical_ns = 1.0e-12},
      .launch_clock_name = data.clockName(),
      .capture_clock_name = capture.clockName(),
      .arrival_ns = timing.arrival_ns,
      .required_ns = timing.required_ns,
      .requirement_ns = requirement_ns,
      .clock_gating = check.clock_gating,
      .reference_transition = check.clock_transition,
      .asynchronous = check.asynchronous,
      .output_delay = check.output_delay,
      .adverse_clock_skew_ns = timing.adverse_clock_skew_ns,
      .crpr_ns = timing.crpr_ns};
}

auto FastStaStoredCheck::launchClock(const FastStaContext& context) const -> const std::string&
{
  return context.indexedTimingClock(static_cast<std::uint16_t>(clocks));
}

auto FastStaStoredCheck::captureClock(const FastStaContext& context) const -> const std::string&
{
  return context.indexedTimingClock(static_cast<std::uint16_t>(clocks >> 16U));
}

auto FastStaStoredCheck::identity(const FastStaContext& context) const -> std::string
{
  const FastStaTimingCheck model{.data_node_id = capture_node_id,
                                 .clock_node_id = capture_clock_node_id,
                                 .kind = check,
                                 .clock_transition = reference_transition,
                                 .clock_gating = clock_gating,
                                 .asynchronous = asynchronous,
                                 .output_delay = output_delay};
  const FastStaTimingPoint data{.launch_node_id = launch_node_id,
                                .launch_clock_node_id = launch_clock_node_id,
                                .launch_clock_transition = launch_clock_transition,
                                .clock = &launchClock(context)};
  const FastStaTimingPoint capture{.launch_clock_transition = capture_clock_transition, .clock = &captureClock(context)};
  return FastStaEvents::relationIdentity(context, model, data_transition, data, capture);
}

auto FastStaStoredCheck::materialize(const FastStaContext& context) const -> FastStaTimingRelationFact
{
  double crpr_ns = 0.0;
  if (!output_delay && launch_clock_node_id != kInvalidFastStaPointIndex && capture_clock_node_id != kInvalidFastStaPointIndex) {
    bool has_budget = false;
    if (!context.constraints.path_exceptions.empty()) {
      const FastStaTimingCheck model{.data_node_id = capture_node_id,
                                     .clock_node_id = capture_clock_node_id,
                                     .kind = check,
                                     .clock_transition = reference_transition,
                                     .clock_gating = clock_gating,
                                     .asynchronous = asynchronous,
                                     .output_delay = output_delay};
      const FastStaTimingPoint data{.launch_node_id = launch_node_id,
                                    .launch_clock_node_id = launch_clock_node_id,
                                    .launch_clock_transition = launch_clock_transition,
                                    .clock = &launchClock(context)};
      const FastStaTimingPoint capture{.launch_clock_transition = capture_clock_transition, .clock = &captureClock(context)};
      has_budget = FastStaEvents::rule(context, model, data_transition, data, capture).budget.has_value();
    }
    if (!has_budget) {
      const std::optional<FastStaTransition> launch_pin_edge
          = has_launch_clock_pin_transition
                ? std::optional{launch_clock_pin_fall ? FastStaTransition::kFall : FastStaTransition::kRise}
                : std::nullopt;
      crpr_ns = FastStaEvents::crpr(context, launch_clock_node_id, launchClock(context), launch_clock_transition, launch_pin_edge, capture_clock_node_id,
                                    captureClock(context), capture_clock_transition, reference_transition, check == FastStaTimingCheckKind::kSetup);
    }
  }
  return {.relation_id = identity(context),
          .launch_pin_name = context.nodes.at(launch_node_id).name(),
          .capture_pin_name = context.nodes.at(capture_node_id).name(),
          .launch_node_id = launch_node_id,
          .capture_node_id = capture_node_id,
          .launch_clock_node_id = launch_clock_node_id == kInvalidFastStaPointIndex ? kInvalidFastStaNodeId : launch_clock_node_id,
          .capture_clock_node_id = output_delay ? kInvalidFastStaNodeId : capture_clock_node_id,
          .check = check,
          .data_transition = data_transition,
          .launch_clock_transition = launch_clock_transition,
          .capture_clock_transition = capture_clock_transition,
          .slack_ns = slack_ns,
          .uncertainty = {.numerical_ns = 1.0e-12},
          .launch_clock_name = launchClock(context),
          .capture_clock_name = captureClock(context),
          .arrival_ns = arrival_ns,
          .required_ns = required_ns,
          .requirement_ns = requirement_ns,
          .clock_gating = clock_gating,
          .reference_transition = reference_transition,
          .asynchronous = asynchronous,
          .output_delay = output_delay,
          .adverse_clock_skew_ns = adverse_clock_skew_ns,
          .crpr_ns = crpr_ns};
}

}  // namespace icts
