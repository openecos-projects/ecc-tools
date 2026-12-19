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

auto FastStaEvents::sameTag(const FastStaTimingPoint& lhs, const FastStaTimingPoint& rhs) -> bool
{
  return lhs.clock == rhs.clock && lhs.launch_clock_transition == rhs.launch_clock_transition;
}

auto FastStaEvents::measure(const FastStaContext& context, const FastStaTimingCheck& check, const FastStaTimingPoint& data, const FastStaTimingPoint& capture,
                            double requirement_ns, const std::unordered_map<FastStaNodeId, double>& clock_deltas) -> RelationTiming
{
  const auto setup = check.kind == FastStaTimingCheckKind::kSetup;
  const auto launch_period = FastStaConstraints::period(context, data.clockName());
  const auto capture_period = FastStaConstraints::period(context, capture.clockName());
  const auto launch_phase = FastStaConstraints::phase(context, data.clockName(), data.launch_clock_transition);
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
  const auto& endpoint_name = context.nodes.at(check.data_node_id).name();
  const auto edge_name = [](FastStaTransition edge) -> const char* { return edge == FastStaTransition::kRise ? "rise" : "fall"; };
  const auto check_name = check.asynchronous ? (setup ? "recovery" : "removal") : (setup ? "setup" : "hold");
  const auto clock_pin_name = context.nodes.at(check.clock_node_id).name();
  const std::string_view fields[] = {data.clockName(),
                                     "|",
                                     capture.clockName(),
                                     "|",
                                     launch_name,
                                     "|",
                                     endpoint_name,
                                     "|",
                                     check.clock_gating ? "gating_" : "",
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
  const auto timing = measure(context, check, data, capture, requirement_ns, clock_deltas);
  return FastStaTimingRelationFact{
      .relation_id = relationIdentity(context, check, transition, data, capture),
      .launch_pin_name = context.nodes.at(data.launch_node_id).name(),
      .capture_pin_name = context.nodes.at(check.data_node_id).name(),
      .launch_node_id = data.launch_node_id,
      .capture_node_id = check.data_node_id,
      .launch_clock_node_id = data.launch_clock_node_id == kInvalidFastStaPointIndex ? kInvalidFastStaNodeId : data.launch_clock_node_id,
      .capture_clock_node_id = check.clock_node_id,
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
                                 .asynchronous = asynchronous};
  const FastStaTimingPoint data{.launch_node_id = launch_node_id, .launch_clock_transition = launch_clock_transition, .clock = &launchClock(context)};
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
          .capture_clock_node_id = capture_clock_node_id,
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
          .adverse_clock_skew_ns = adverse_clock_skew_ns};
}

}  // namespace icts
