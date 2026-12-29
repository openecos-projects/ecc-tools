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
 * @brief Exact path eligibility and conservative, CRPR-disabled clock-event checks.
 */
#include "FastSTAEvents.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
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
  constexpr double tolerance = 1e-5;
  return worst >= floor.worst - tolerance && sum >= floor.sum - tolerance && endpoints >= floor.endpoints - tolerance;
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
  if (!state.key)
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
  const auto order = [](const Event& e) { return std::tuple{e.state->id, e.ck, e.edges}; };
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
    if ((saved & ~std::uint64_t{3}) != word || (phase != Phase::kReference && (flags & ~saved))) {
      reject((saved & ~std::uint64_t{3}) != word ? "key_mismatch" : "new_negative", *state.key, event, (flags & ~saved & 1U) ? 0 : 1);
    } else if (phase == Phase::kReference) {
      saved = word | flags;
    } else if (phase == Phase::kTrial && (saved & 3U) != flags) {
      recovered.emplace_back(&saved, flags);
    }
    if (flags && phase == Phase::kReference)
      it->second.negatives[it->second.cursor] = {row.raw, row.corrected};
    if (flags && phase == Phase::kTrial) {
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
  if (!valid || !count || !holds.empty()) {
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
    if (declaration.type != SdcClockGroupType::kAsynchronous || from == to)
      continue;
    const auto group = [&](const auto& name) { return std::ranges::find_if(declaration.groups, [&](const auto& names) { return names.contains(name); }); };
    const auto a = group(from);
    const auto b = group(to);
    if (a == b || (declaration.groups.size() != 1U && (a == declaration.groups.end() || b == declaration.groups.end())))
      continue;
    if (!declaration.allow_paths)
      return {.exempt = true, .budget = {}, .status = "asynchronous"};
    result.status = "allow_paths";
  }
  const auto matches = [&](const auto& objects, const auto& name) {
    return !objects.empty()
           && std::ranges::all_of(objects, [&](const auto& ref) { return ref.kind == SdcObjectKind::kClock && FastStaConstraints::clock(context, ref.name); })
           && std::ranges::any_of(objects, [&](const auto& ref) { return ref.name == name; });
  };
  const bool setup = check.kind == FastStaTimingCheckKind::kSetup;
  for (std::size_t i = 0; i < sdc.path_exceptions.size(); ++i) {
    const auto& ex = sdc.path_exceptions[i];
    if (ex.probe || !ex.through.empty() || !(setup ? ex.setup : ex.hold) || !(transition == FastStaTransition::kRise ? ex.rise : ex.fall)
        || !FastStaConstraints::transitionMatches(ex.from_transition, data.launch_clock_transition)
        || !FastStaConstraints::transitionMatches(ex.to_transition, capture.launch_clock_transition) || !matches(ex.from_objects, from)
        || !matches(ex.to_objects, to))
      continue;
    if (ex.type == SdcExceptionType::kFalsePath && !setup && !ex.setup)
      return {.exempt = true, .budget = {}, .index = i + 1, .status = "false_path_hold"};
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

auto FastStaEvents::measure(const FastStaContext& context, const FastStaTimingCheck& check, const FastStaTimingPoint& data, const FastStaTimingPoint& capture,
                            double requirement_ns, const std::unordered_map<FastStaNodeId, double>& clock_deltas, std::optional<double> budget)
    -> RelationTiming
{
  const auto setup = check.kind == FastStaTimingCheckKind::kSetup;
  const auto launch_period = FastStaConstraints::period(context, data.clockName());
  const auto capture_period = FastStaConstraints::period(context, capture.clockName());
  const auto launch_phase = FastStaConstraints::phase(context, data.clockName(), data.launch_clock_transition);
  if (budget) {
    const double delay = data.arrival_ns - launch_phase - data.launch_clock_arrival_ns;
    return {delay, *budget - requirement_ns, *budget - delay - requirement_ns, 0.0};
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
  auto arrival = data.arrival_ns + launch_event - launch_phase;
  auto required = launch_event + separation + capture.arrival_ns + delta(clock_deltas, check.clock_node_id) + (setup ? -requirement_ns : requirement_ns);
  return {arrival, required, setup ? required - arrival : arrival - required,
          (setup ? 1.0 : -1.0) * (data.launch_clock_arrival_ns - capture.arrival_ns - delta(clock_deltas, check.clock_node_id))};
}

auto FastStaEvents::relationIdentity(const FastStaContext& context, const FastStaTimingCheck& check, FastStaTransition transition,
                                     const FastStaTimingPoint& data, const FastStaTimingPoint& capture) -> std::string
{
  const bool setup = check.kind == FastStaTimingCheckKind::kSetup;
  const auto& launch_name = context.nodes.at(data.launch_node_id).name();
  const auto launch_clock_pin = data.launch_clock_node_id < context.nodes.size() ? context.nodes[data.launch_clock_node_id].name() : std::string{};
  const auto& endpoint_name = context.nodes.at(check.data_node_id).name();
  const auto edge_name = [](FastStaTransition edge) -> const char* { return edge == FastStaTransition::kRise ? "rise" : "fall"; };
  const auto check_name = check.asynchronous ? (setup ? "recovery" : "removal") : (setup ? "setup" : "hold");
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
  const auto timing = measure(context, check, data, capture, requirement_ns, clock_deltas, exception.budget);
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
      .adverse_clock_skew_ns = timing.adverse_clock_skew_ns};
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
          .adverse_clock_skew_ns = adverse_clock_skew_ns};
}

}  // namespace icts
