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
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "graph/TimingStateQuery.hpp"

#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TimingTolerance.hpp"

namespace ista {

bool TimingStateQuery::isDisableArc(Arc& arc)
{
  return arc.get_is_disable_arc() || arc.get_is_loop_disable();
}

bool TimingStateQuery::shouldStopDataPropagation(Arc& arc)
{
  if (arc.get_type() == ArcType::kNet)
    return isSequentialClockPin(arc.get_sink_pin(_database.strings()));
  const auto* cell_arc = arc.libertyArcId(_database.strings()) ? _database.liberty().findCellArcView(*arc.libertyArcId(_database.strings())) : nullptr;
  if (cell_arc == nullptr || !cell_arc->get_is_latch_data_arc())
    return false;
  const auto& instance = _database.network().instances().at(arc.get_owner_name(_database.strings()));
  const auto& enable = instance.get_clock_pin_name();
  const auto value = _database.graph().simValues().value(enable);
  // The static simulator already excludes a closed enable via Liberty's
  // when condition. A known open enable acts as a combinational data path.
  if (value == TimingCaseValue::kZero || value == TimingCaseValue::kOne)
    return false;
  const auto point = _database.graph().points().find(enable);
  if (point != _database.graph().points().end())
    for (const auto& [clock, state] : point->second.get_clock_state_map())
      if (!state.is_source_path_only && _database.sdc().get_clock_map().contains(clock))
        return false;
  // An ordinary data arrival at the gate pin is not a latch opening clock.
  return true;
}

std::optional<double> TimingStateQuery::resolveDataArcLaunchArrival(Arc& arc, const TimingPathState& source_path_state, AnalysisType analysis_type,
                                                                    TransType output_trans_type, double data_arc_delay)
{
  const double source_arrival = source_path_state.get_arrival();
  if (arc.get_type() != ArcType::kCell || !arc.libertyArcId(_database.strings())) {
    return source_arrival;
  }
  const auto* cell_arc = _database.liberty().findCellArcView(*arc.libertyArcId(_database.strings()));
  if (cell_arc == nullptr || !cell_arc->get_is_latch_data_arc()) {
    return source_arrival;
  }
  auto inst_it = _database.network().instances().find(arc.get_owner_name(_database.strings()));
  if (inst_it == _database.network().instances().end()) {
    return source_arrival;
  }
  const auto& instance = inst_it->second;
  const std::string& enable = instance.get_clock_pin_name();
  if (enable.empty()) {
    return source_arrival;
  }
  const auto case_val = _database.graph().simValues().value(enable);
  if (case_val == TimingCaseValue::kZero || case_val == TimingCaseValue::kOne) {
    return source_arrival;
  }
  const std::string& source_clock = source_path_state.get_clock_name();
  if (source_clock.empty()) {
    return source_arrival;
  }
  const auto clk_it = _database.sdc().get_clock_map().find(source_clock);
  if (clk_it == _database.sdc().get_clock_map().end()) {
    return source_arrival;
  }
  const auto point_it = _database.graph().points().find(enable);
  if (point_it == _database.graph().points().end()) {
    return source_arrival;
  }
  const auto state_it = point_it->second.get_clock_state_map().find(source_clock);
  if (state_it == point_it->second.get_clock_state_map().end() || state_it->second.is_source_path_only) {
    return source_arrival;
  }

  TransType open_local_trans = TransType::kRise;
  const auto& clock_arcs = instance.get_clock_to_q_arc().get_timing_arc_list();
  if (!clock_arcs.empty() && clock_arcs.front().get_trigger_trans_type() != TransType::kNone) {
    open_local_trans = clock_arcs.front().get_trigger_trans_type();
  }

  const TimingClock& clk = clk_it->second;
  const double period = clk.get_period();
  double launch_edge = 0.0;
  if (const auto edge_idx = source_path_state.get_launch_clock_edge_index(); edge_idx && *edge_idx < clk.edgeCount()) {
    launch_edge = clk.edge(*edge_idx).time;
  } else {
    launch_edge = source_path_state.get_launch_clock_trans_type() == TransType::kFall ? clk.get_fall_edge() : clk.get_rise_edge();
  }
  if (!std::isfinite(period) || period <= 0.0 || !std::isfinite(launch_edge) || !std::isfinite(source_arrival)) {
    return source_arrival;
  }

  constexpr double kLatchOpeningEpsilon = 1e-12;
  const ClockState& clock_state = state_it->second;
  std::optional<double> earliest_open;
  std::size_t opening_index = 0;
  bool transparent = false;
  bool missing_closing = false;
  const auto close_local_trans = open_local_trans == TransType::kRise ? TransType::kFall : TransType::kRise;
  auto consider_edge = [&](TransType src_trans, double arrival_offset, std::optional<double> closing_offset) {
    if (!std::isfinite(arrival_offset)) {
      return;
    }
    missing_closing |= !closing_offset || !std::isfinite(*closing_offset);
    const std::size_t first = src_trans == TransType::kFall ? 1 : 0;
    const std::size_t count = clk.edgeCount();
    for (std::size_t index = first; index < count; index += 2) {
      double edge = clk.edge(index).time;
      if (!std::isfinite(edge)) {
        continue;
      }
      if (closing_offset && std::isfinite(*closing_offset)) {
        // Pair adjacent source edges before adding their distinct local latencies.
        // A late closing edge can keep the preceding window open for early data.
        double close = clk.edge((index + 1) % count).time;
        if (close <= edge) {
          close += period;
        }
        const double open = edge + arrival_offset;
        close += *closing_offset;
        const double cycle = std::floor((source_arrival - open + kLatchOpeningEpsilon) / period);
        transparent |= source_arrival + kLatchOpeningEpsilon >= open + cycle * period && source_arrival < close + cycle * period - kLatchOpeningEpsilon;
      }
      // Keep the launch-cycle anchor: late paths must not be folded into a later cycle.
      if (edge + kLatchOpeningEpsilon < launch_edge) {
        edge += std::ceil((launch_edge - edge - kLatchOpeningEpsilon) / period) * period;
      }
      const double candidate = edge + arrival_offset;
      if (std::isfinite(candidate) && (!earliest_open || candidate < *earliest_open)) {
        earliest_open = candidate;
        opening_index = index;
      }
    }
  };

  for (const auto& [src_trans, wave] : clock_state.waveforms) {
    if (!wave.arrival(analysis_type, open_local_trans).has_value()) {
      continue;
    }
    const auto close_source = src_trans == TransType::kRise ? TransType::kFall : TransType::kRise;
    const auto* close_wave = clock_state.waveform(close_source);
    std::optional<double> closing_offset;
    if (close_wave && close_wave->arrival(AnalysisType::kMax, close_local_trans)) {
      closing_offset = getClockArrival(enable, source_clock, AnalysisType::kMax, close_local_trans, close_source);
    }
    consider_edge(src_trans, getClockArrival(enable, source_clock, analysis_type, open_local_trans, src_trans), closing_offset);
  }
  if (!earliest_open) {
    if (const auto direct_arrival = clock_state.arrival(analysis_type, open_local_trans)) {
      consider_edge(open_local_trans, *direct_arrival, clock_state.arrival(AnalysisType::kMax, close_local_trans));
    }
  }
  if (!earliest_open || missing_closing || transparent || source_arrival + kLatchOpeningEpsilon >= *earliest_open) {
    return source_arrival;
  }

  // Only an actual seeded clock launch and an enabled, evaluated clock-to-Q arc
  // can replace this data path. Cell metadata alone does not establish either.
  bool seeded = false;
  if (hasPathState(point_it->second, analysis_type, PathSourceType::kRegister, open_local_trans)) {
    const auto& states = getPathStateMap(point_it->second, analysis_type, PathSourceType::kRegister, open_local_trans);
    for (const auto& [tag, state] : states) {
      const auto index = state.get_launch_clock_edge_index().value_or(state.get_launch_clock_trans_type() == TransType::kFall ? 1 : 0);
      if (state.get_clock_name() == source_clock && index == opening_index && state.get_predecessor().empty() && std::isfinite(state.get_arrival())) {
        seeded = true;
        break;
      }
    }
  }
  std::optional<double> clock_to_q_delay;
  const auto outgoing = _database.graph().outgoingArcs().find(enable);
  if (seeded && _database.graph().simValues().allowsTransition(enable, open_local_trans) && outgoing != _database.graph().outgoingArcs().end()) {
    for (const auto index : outgoing->second) {
      auto& clock_arc = _database.graph().arcs()[index];
      if (!clock_arc.get_is_clock_arc() || isDisableArc(clock_arc) || clock_arc.get_sink_pin(_database.strings()) != arc.get_sink_pin(_database.strings())) {
        continue;
      }
      const auto outputs = getOutputTransTypeList(clock_arc, analysis_type, open_local_trans);
      if (std::find(outputs.begin(), outputs.end(), output_trans_type) == outputs.end()) {
        continue;
      }
      const double delay = getDataArcDelay(clock_arc, analysis_type, open_local_trans, output_trans_type);
      if (std::isfinite(delay) && (!clock_to_q_delay || isBetterArrival(delay, *clock_to_q_delay, analysis_type))) {
        clock_to_q_delay = delay;
      }
    }
  }
  if (clock_to_q_delay) {
    // Negative borrowing: an early D can still produce the later Q candidate.
    if (source_arrival + data_arc_delay > *earliest_open + *clock_to_q_delay + kLatchOpeningEpsilon) {
      return source_arrival;
    }
    return std::nullopt;
  }
  return *earliest_open;
}

bool TimingStateQuery::isSequentialClockPin(const std::string& pin_name)
{
  Database& database = _database;
  const auto found = database.network().pins().find(pin_name);
  if (found == database.network().pins().end())
    return false;
  const Pin& pin = found->second;
  if (pin.get_is_port() || database.network().instances().count(pin.get_instance_name(database.strings())) == 0) {
    return false;
  }
  Instance& instance = database.network().instances()[pin.get_instance_name(database.strings())];
  return instance.get_is_sequential() && pin_name == instance.get_clock_pin_name();
}

double TimingStateQuery::getClockArrival(const std::string& pin_name, AnalysisType analysis_type)
{
  return getClockArrival(pin_name, analysis_type, TransType::kRise);
}

double TimingStateQuery::getClockArrival(const std::string& pin_name, AnalysisType analysis_type, TransType trans_type)
{
  Database& database = _database;
  if (database.graph().points().count(pin_name) == 0) {
    return 0.0;
  }
  TimingPoint& timing_point = database.graph().points()[pin_name];
  if (timing_point.findDefaultClockState() == nullptr)
    return 0.0;
  return getClockArrival(pin_name, timing_point.defaultClock(), analysis_type, trans_type);
}

double TimingStateQuery::getClockArrival(const std::string& pin_name, std::string_view clock_name, AnalysisType analysis_type, TransType trans_type,
                                         std::optional<TransType> source)
{
  const auto* point = clockPoint(_database, pin_name, clock_name);
  if (point && point->find_clock_state(clock_name)->is_structural) {
    const auto values = clockPinValues(_database, pin_name, clock_name, analysis_type, trans_type, AnalysisType::kNone, source, point);
    if (values.propagated)
      throw std::invalid_argument("structural timing preparation requires ideal clocks");
    return values.source_latency + values.network_latency;
  }
  const ClockWaveform* state = clockWaveform(_database, pin_name, clock_name, source);
  return state == nullptr ? 0.0 : state->arrival(analysis_type, trans_type).value_or(0.0);
}

double TimingStateQuery::getClockArrival(TimingPoint& timing_point, AnalysisType analysis_type, TransType trans_type)
{
  const auto* state = timing_point.findDefaultClockState();
  return state == nullptr ? 0.0 : state->arrival(analysis_type, trans_type).value_or(0.0);
}

double TimingStateQuery::getClockSlew(const std::string& pin_name, AnalysisType analysis_type, TransType trans_type)
{
  Database& database = _database;
  if (database.graph().points().count(pin_name) == 0) {
    return 0.0;
  }
  TimingPoint& timing_point = database.graph().points()[pin_name];
  if (timing_point.findDefaultClockState() == nullptr)
    return 0.0;
  return getClockSlew(pin_name, timing_point.defaultClock(), analysis_type, trans_type);
}

double TimingStateQuery::getClockSlew(const std::string& pin_name, std::string_view clock_name, AnalysisType analysis_type, TransType trans_type,
                                      std::optional<TransType> source)
{
  const auto* point = clockPoint(_database, pin_name, clock_name);
  if (point && point->find_clock_state(clock_name)->is_structural) {
    auto& clock = _database.sdc().get_clock_map().at(std::string(clock_name));
    const auto mode = clock.get_transition_map().find(analysis_type);
    const auto edge = source.value_or(trans_type);
    return mode != clock.get_transition_map().end() && mode->second.contains(edge) ? mode->second.at(edge) : 0.0;
  }
  const ClockWaveform* state = clockWaveform(_database, pin_name, clock_name, source);
  return state == nullptr ? 0.0 : state->slew(analysis_type, trans_type).value_or(0.0);
}

const TimingPoint* clockPoint(const Database& database, const std::string& pin, std::string_view clock)
{
  const auto receiver = database.graph().points().find(pin);
  if (receiver != database.graph().points().end() && receiver->second.find_clock_state(clock))
    return &receiver->second;
  const auto driver = database.graph().driverPoints().find(pin);
  return driver != database.graph().driverPoints().end() && driver->second.find_clock_state(clock) ? &driver->second : nullptr;
}

const ClockWaveform* clockWaveform(const Database& database, const std::string& pin, std::string_view clock, std::optional<TransType> source)
{
  const auto* point = clockPoint(database, pin, clock);
  return point ? point->find_clock_state(clock)->waveform(source) : nullptr;
}

std::vector<TransType> clockSourceTransitions(const Database& database, const std::string& pin, std::string_view clock, AnalysisType mode, TransType local_edge)
{
  const auto* point = clockPoint(database, pin, clock);
  if (!point)
    return {local_edge};  // Virtual or unconstrained clock.
  std::vector<TransType> result;
  const auto* clock_state = point->find_clock_state(clock);
  for (const auto& [source, wave] : clock_state->waveforms)
    if (wave.arrival(mode, local_edge))
      result.push_back(source);
  // Model preparation deliberately has no numeric clock propagation.  Keep
  // the logical capture edge usable by PathChecker without manufacturing an
  // arrival/slew value.  A complete STA with an unreachable clock still
  // follows the old empty-result behavior because is_structural is false.
  if (result.empty() && clock_state->is_structural)
    result.push_back(local_edge);
  return result;
}

bool isIdealClockPin(const Database& database, const std::string& pin)
{
  auto ideal = [&](const TimingPoint& point) {
    for (const auto& [clock, state] : point.get_clock_state_map()) {
      if (state.is_source_path_only || !database.sdc().get_clock_map().contains(clock))
        continue;
      for (const auto& [source, wave] : state.waveforms)
        for (const auto& [analysis, edges] : wave.physical_slew_map)
          for (const auto& [edge, slew] : edges)
            if (!clockPinValues(database, pin, clock, analysis, edge, AnalysisType::kNone, source, &point).propagated)
              return true;
    }
    return false;
  };
  const auto receiver = database.graph().points().find(pin);
  const auto driver = database.graph().driverPoints().find(pin);
  return (receiver != database.graph().points().end() && ideal(receiver->second)) || (driver != database.graph().driverPoints().end() && ideal(driver->second));
}

std::vector<TimingIoDelay> resolveIoDelays(const Database& database, const std::vector<const TimingIoDelay*>& definitions)
{
  std::vector<TimingIoDelay> result;
  for (const auto* delay : definitions) {
    if (delay->get_reference_pin().empty()) {
      result.push_back(*delay);
      continue;
    }
    std::set<std::string> clocks;
    for (const auto* points : {&database.graph().points(), &database.graph().driverPoints()}) {
      const auto point = points->find(delay->get_reference_pin());
      if (point == points->end())
        continue;
      for (const auto& [clock, state] : point->second.get_clock_state_map()) {
        if (state.is_source_path_only || (!delay->get_clock_name().empty() && clock != delay->get_clock_name()))
          continue;
        clocks.insert(clock);
      }
    }
    if (clocks.empty())
      throw std::invalid_argument("I/O reference pin '" + delay->get_reference_pin() + "' is not on the selected clock network '" + delay->get_clock_name()
                                  + "'");
    for (const auto& clock : clocks) {
      result.push_back(*delay);
      result.back().set_clock_name(clock);
    }
  }
  return result;
}

ClockPinValues clockPinValues(const Database& database, const std::string& pin, std::string_view clock_name, AnalysisType analysis, TransType transition,
                              AnalysisType check, std::optional<TransType> source_edge, const TimingPoint* point)
{
  ClockPinValues result;
  const auto definition = database.sdc().get_clock_map().find(std::string(clock_name));
  if (definition == database.sdc().get_clock_map().end())
    return result;
  const auto& clock = definition->second;
  result.propagated = clock.get_is_propagated();
  result.source_latency = clock.get_source_latency(analysis, clockVariation(analysis), source_edge.value_or(transition));
  result.network_latency = clock.get_network_latency(analysis, source_edge.value_or(transition));
  result.uncertainty = check == AnalysisType::kMin ? clock.get_hold_uncertainty() : clock.get_setup_uncertainty();
  const auto& annotations = database.sdc().clockPinConstraints();
  if (annotations.empty())
    return result;
  bool mode_found = false, source_found = false, network_found = false, uncertainty_found = false;
  auto trace_edge = transition;
  auto apply = [&](const ClockPinConstraint& annotation, const std::string& name) {
    if (!mode_found && annotation.propagated) {
      result.propagated = *annotation.propagated;
      mode_found = true;
      if (result.propagated)
        result.propagated_pin = name;
    }
    auto source = annotation.source_latency.find(analysis);
    if (!source_found && source != annotation.source_latency.end()) {
      auto variation = source->second.find(clockVariation(analysis));
      if (variation != source->second.end() && variation->second.contains(trace_edge)) {
        result.source_latency = variation->second.at(trace_edge);
        source_found = true;
      }
    }
    auto network = annotation.network_latency.find(analysis);
    if (!network_found && network != annotation.network_latency.end() && network->second.contains(trace_edge)) {
      result.network_latency = network->second.at(trace_edge);
      network_found = true;
    }
    const auto uncertainty = check == AnalysisType::kMin ? annotation.hold_uncertainty : annotation.setup_uncertainty;
    if (!uncertainty_found && uncertainty) {
      result.uncertainty = *uncertainty;
      uncertainty_found = true;
    }
  };
  std::string current = pin;
  if (!point)
    point = clockPoint(database, pin, clock_name);
  // A physical predecessor is unique for this clock, analysis and edge. Bound
  // traversal as a guard against malformed traces without allocating a set.
  for (size_t remaining = database.graph().vertices().size() + 1; remaining && !current.empty(); --remaining) {
    auto entry = annotations.find(current);
    if (entry != annotations.end()) {
      auto specific = entry->second.find(std::string(clock_name));
      if (specific != entry->second.end())
        apply(specific->second, current);
      auto generic = entry->second.find("");
      if (generic != entry->second.end())
        apply(generic->second, current);
    }
    const auto* clock_state = point ? point->find_clock_state(clock_name) : nullptr;
    const auto* state = clock_state ? clock_state->waveform(source_edge) : nullptr;
    if (!state)
      break;
    auto pred = state->physical_predecessor_map.find(analysis);
    if (pred == state->physical_predecessor_map.end() || !pred->second.contains(trace_edge))
      break;
    current = pred->second.at(trace_edge);
    const auto vertices = state->predecessor_vertex_map.find(analysis);
    if (vertices != state->predecessor_vertex_map.end() && vertices->second.contains(trace_edge)) {
      const auto index = vertices->second.at(trace_edge);
      point = index >= 0 && static_cast<size_t>(index) < database.graph().vertices().size() ? &database.graph().vertices()[index].get_timing_point() : nullptr;
    } else {
      point = clockPoint(database, current, clock_name);
    }
    if (source_edge)
      source_edge = state->predecessorSource(analysis, trace_edge, *source_edge);
    auto edges = state->physical_predecessor_trans_type_map.find(analysis);
    if (edges != state->physical_predecessor_trans_type_map.end() && edges->second.contains(trace_edge))
      trace_edge = edges->second.at(trace_edge);
  }
  return result;
}

const ClockPinValues& ClockPinValuesQuery::values(const std::string& pin, std::string_view clock, AnalysisType analysis, TransType transition,
                                                  AnalysisType check, std::optional<TransType> source)
{
  if (_mode == CacheMode::kNone) {
    _live = clockPinValues(_database, pin, clock, analysis, transition, check, source);
    return _live;
  }
  const auto key = std::tuple{std::string_view(pin), clock, analysis, transition, check, source};
  if (const auto found = _values.find(key); found != _values.end())
    return found->second;
  return _values.emplace(Key{pin, clock, analysis, transition, check, source}, clockPinValues(_database, pin, clock, analysis, transition, check, source))
      .first->second;
}

double TimingStateQuery::clockPathBound(const std::string& pin_name, std::string_view clock_name, TransType transition, std::optional<TransType> source) const
{
  double bound = 0.;
  // Equal arrival at a leaf does not imply equal arrivals on its common prefix.
  // Inspect both selected early/late traces; flat ideal clocks keep one tag.
  for (auto mode : {AnalysisType::kMin, AnalysisType::kMax}) {
    const auto* point = clockPoint(_database, pin_name, clock_name);
    auto edge = transition;
    auto origin = source;
    std::set<const TimingPoint*> visited;
    while (point && visited.insert(point).second) {
      const auto* clock = point->find_clock_state(clock_name);
      const auto* state = clock ? clock->waveform(origin) : nullptr;
      if (!state)
        break;
      const auto early = state->arrival(AnalysisType::kMin, edge);
      const auto late = state->arrival(AnalysisType::kMax, edge);
      if (early && late && std::isfinite(*early) && std::isfinite(*late) && *early != *late)
        bound = std::max(bound, std::abs(*late - *early));
      const auto predecessors = state->predecessor_vertex_map.find(mode);
      if (predecessors == state->predecessor_vertex_map.end() || !predecessors->second.contains(edge))
        break;
      const auto vertex = predecessors->second.at(edge);
      if (vertex < 0 || static_cast<std::size_t>(vertex) >= _database.graph().vertices().size())
        break;
      point = &_database.graph().vertices()[vertex].get_timing_point();
      if (origin)
        origin = state->predecessorSource(mode, edge, *origin);
      const auto edges = state->predecessor_trans_type_map.find(mode);
      if (edges != state->predecessor_trans_type_map.end() && edges->second.contains(edge))
        edge = edges->second.at(edge);
    }
  }
  return bound;
}

bool TimingStateQuery::clockPathHasVariation(const std::string& pin_name, std::string_view clock_name, TransType transition,
                                             std::optional<TransType> source) const
{
  return clockPathBound(pin_name, clock_name, transition, source) > 0.;
}

bool TimingStateQuery::canPrunePathStates() const
{
  const auto& sdc = _database.sdc();
  // Local clock annotations still require exhaustive state propagation.
  if (!sdc.clockPinConstraints().empty() || sdc.get_clock_map().empty() || _database.graph().endpoints().empty())
    return false;
  for (const auto& vertex : _database.graph().vertices())
    for (const auto& [clock, state] : vertex.get_timing_point().get_clock_state_map())
      for (auto mode : {AnalysisType::kMin, AnalysisType::kMax}) {
        // Keep the local launch transition unique within a source-edge tag.
        for (const auto& [source, wave] : state.waveforms)
          if (wave.arrival(mode, TransType::kRise) && wave.arrival(mode, TransType::kFall))
            return false;
        for (auto edge : {TransType::kRise, TransType::kFall}) {
          int count = 0;
          for (const auto& [source, wave] : state.waveforms)
            count += wave.arrival(mode, edge).has_value();
          if (count > 1)
            return false;
        }
      }
  return true;
}

TimingStateQuery::PathStateGroup TimingStateQuery::pathStateGroup(const TimingPathState& state, const std::vector<int32_t>* progress) const
{
  const bool exceptions = !_database.sdc().get_path_exception_list().empty();
  const auto start_class = exceptions ? state.exceptionStartClass() : 0;
  // Direct/synthetic callers without forward classification remain separate.
  return {state.group(), progress ? *progress : state.get_exception_state_list(), start_class,
          exceptions && start_class == 0 ? state.get_start_point() : std::string{}};
}

bool TimingStateQuery::prunePathStates(TimingPoint& point, std::size_t remaining_arcs, const std::vector<std::string_view>* allowed_clocks) const
{
  bool pruned = false;
  auto allowed = [&](const TimingPathState& state) {
    return !allowed_clocks || std::find(allowed_clocks->begin(), allowed_clocks->end(), state.get_clock_name()) != allowed_clocks->end();
  };
  // isBetterArrival can retain a same-tag predecessor up to one tolerance
  // behind the witness at every later merge. Cover the entire continuation,
  // plus endpoint comparison/rounding, before discarding another launch tag.
  const double margin = (static_cast<double>(remaining_arcs) + 4.) * kTimingTolerance;
  for (auto& [mode, sources] : point.get_path_state_map())
    for (auto& [source, edges] : sources)
      for (auto& [edge, states] : edges) {
        // A directly seeded state can carry a different slew. Its endpoint
        // check need not match the physical slew of arriving states.
        if (!states.empty()
            && std::any_of(states.begin(), states.end(), [&](const auto& item) { return item.second.get_slew() != states.begin()->second.get_slew(); }))
          continue;
        std::map<PathStateGroup, double> witnesses;
        for (const auto& [tag, state] : states) {
          if (!allowed(state))
            continue;
          const double witness = state.get_arrival() + (mode == AnalysisType::kMax ? -state.clockPathBound() : state.clockPathBound());
          if (!std::isfinite(witness))
            continue;
          auto [it, inserted] = witnesses.emplace(pathStateGroup(state), witness);
          if (!inserted)
            it->second = mode == AnalysisType::kMax ? std::max(it->second, witness) : std::min(it->second, witness);
        }
        for (auto it = states.begin(); it != states.end();) {
          if (!allowed(it->second)) {
            ++it;
            continue;
          }
          const auto found = witnesses.find(pathStateGroup(it->second));
          const double arrival = it->second.get_arrival();
          if (found != witnesses.end() && (mode == AnalysisType::kMax ? found->second > arrival + margin : found->second < arrival - margin)) {
            it = states.erase(it);
            pruned = true;
          } else
            ++it;
        }
      }
  return pruned;
}

double TimingStateQuery::roundTime(double time)
{
  return std::round(time * 1E15) / 1E15;
}

std::vector<TransType> TimingStateQuery::getOutputTransTypeList(Arc& arc, AnalysisType analysis_type, TransType input_trans_type)
{
  std::vector<TransType> output_trans_type_list;
  if (arc.get_input_output_delay_map().count(analysis_type) == 0 || arc.get_input_output_delay_map()[analysis_type].count(input_trans_type) == 0) {
    return output_trans_type_list;
  }
  for (std::pair<const TransType, double>& delay_pair : arc.get_input_output_delay_map()[analysis_type][input_trans_type]) {
    output_trans_type_list.push_back(delay_pair.first);
  }
  return output_trans_type_list;
}

double TimingStateQuery::getArcDelay(Arc& arc, AnalysisType analysis_type, TransType input_trans_type)
{
  if (arc.rcFailed(analysis_type, input_trans_type))
    return 0.;
  if (arc.get_trans_delay_map().count(analysis_type) > 0 && arc.get_trans_delay_map()[analysis_type].count(input_trans_type) > 0) {
    return arc.get_trans_delay_map()[analysis_type][input_trans_type];
  }
  if (analysis_type == AnalysisType::kMin) {
    return arc.get_delay_min();
  }
  return arc.get_delay_max();
}

double TimingStateQuery::getArcDelay(Arc& arc, AnalysisType analysis_type, TransType input_trans_type, TransType output_trans_type)
{
  if (arc.rcFailed(analysis_type, output_trans_type))
    return 0.;
  if (arc.get_graph_delay_map().count(analysis_type) > 0 && arc.get_graph_delay_map()[analysis_type].count(input_trans_type) > 0
      && arc.get_graph_delay_map()[analysis_type][input_trans_type].count(output_trans_type) > 0) {
    return arc.get_graph_delay_map()[analysis_type][input_trans_type][output_trans_type];
  }
  if (arc.get_input_output_delay_map().count(analysis_type) > 0 && arc.get_input_output_delay_map()[analysis_type].count(input_trans_type) > 0
      && arc.get_input_output_delay_map()[analysis_type][input_trans_type].count(output_trans_type) > 0) {
    return arc.get_input_output_delay_map()[analysis_type][input_trans_type][output_trans_type];
  }
  return getArcDelay(arc, analysis_type, input_trans_type);
}

double TimingStateQuery::getDataArcDelay(Arc& arc, AnalysisType analysis_type, TransType input_trans_type, TransType output_trans_type)
{
  return deratedDelay(getArcDelay(arc, analysis_type, input_trans_type, output_trans_type), analysis_type, false, output_trans_type,
                      arc.get_type() == ArcType::kNet ? DerateDelay::kNet : DerateDelay::kCell, arc.get_source_pin(_database.strings()));
}

DerateContext TimingStateQuery::derateContext(const std::string& pin_name) const
{
  DerateContext context;
  const auto& network = _database.network();
  const auto pin = network.pins().find(pin_name);
  if (pin == network.pins().end())
    return context;
  context.net = pin->second.get_net_name(network.strings());
  if (pin->second.get_is_port())
    return context;
  context.instance = pin->second.get_instance_name(network.strings());
  const auto instance = network.instances().find(std::string(context.instance));
  if (instance != network.instances().end()) {
    const auto& cells = _database.liberty().get_cell_map();
    const auto cell = cells.find(instance->second.get_cell_name());
    if (cell != cells.end())
      context.lib_cell = cell->second.get_library_name() + "/" + cell->first;
  }
  return context;
}

double TimingStateQuery::deratedDelay(double nominal, AnalysisType analysis, bool clock_path, TransType edge, DerateDelay kind,
                                      const std::string& pin_name) const
{
  return _database.sdc().timingDerates().apply(nominal, analysis, clock_path, edge, kind, derateContext(pin_name));
}

double TimingStateQuery::maxDataArcDelay(Arc& arc)
{
  const auto kind = arc.get_type() == ArcType::kNet ? DerateDelay::kNet : DerateDelay::kCell;
  const auto& derates = _database.sdc().timingDerates();
  const auto context = derateContext(arc.get_source_pin(_database.strings()));
  const bool rc_failed = arc.rcFailed(AnalysisType::kMax, TransType::kRise) || arc.rcFailed(AnalysisType::kMax, TransType::kFall);
  if (!rc_failed && derates.factor(AnalysisType::kMax, false, TransType::kRise, kind, context) == 1.
      && derates.factor(AnalysisType::kMax, false, TransType::kFall, kind, context) == 1.)
    return arc.get_delay();
  std::optional<double> worst;
  for (auto input : {TransType::kRise, TransType::kFall})
    for (auto output : getOutputTransTypeList(arc, AnalysisType::kMax, input)) {
      const double delay = getDataArcDelay(arc, AnalysisType::kMax, input, output);
      if (!worst || delay > *worst)
        worst = delay;
    }
  return worst.value_or(rc_failed ? 0. : arc.get_delay());
}

bool TimingStateQuery::hasPathState(TimingPoint& timing_point, AnalysisType analysis_type, PathSourceType source_type)
{
  return hasPathState(timing_point, analysis_type, source_type, TransType::kRise) || hasPathState(timing_point, analysis_type, source_type, TransType::kFall);
}

bool TimingStateQuery::hasPathState(TimingPoint& timing_point, AnalysisType analysis_type, PathSourceType source_type, TransType trans_type)
{
  const auto& modes = static_cast<const TimingPoint&>(timing_point).get_path_state_map();
  const auto mode = modes.find(analysis_type);
  if (mode == modes.end())
    return false;
  const auto source = mode->second.find(source_type);
  if (source == mode->second.end())
    return false;
  const auto edge = source->second.find(trans_type);
  return edge != source->second.end() && !edge->second.empty();
}

std::map<std::string, TimingPathState>& TimingStateQuery::getPathStateMap(TimingPoint& timing_point, AnalysisType analysis_type, PathSourceType source_type,
                                                                          TransType trans_type)
{
  return timing_point.get_path_state_map()[analysis_type][source_type][trans_type];
}

TimingPathState& TimingStateQuery::getPathState(TimingPoint& timing_point, AnalysisType analysis_type, PathSourceType source_type, TransType trans_type,
                                                const std::string& path_state_tag)
{
  return timing_point.get_path_state_map()[analysis_type][source_type][trans_type][path_state_tag];
}

TimingPathState* TimingStateQuery::getWorstPathState(TimingPoint& timing_point, AnalysisType analysis_type, PathSourceType source_type)
{
  TimingPathState* best_path_state = nullptr;
  for (TransType trans_type : {TransType::kRise, TransType::kFall}) {
    TimingPathState* path_state = getWorstPathState(timing_point, analysis_type, source_type, trans_type);
    if (path_state == nullptr) {
      continue;
    }
    if (best_path_state == nullptr || isBetterArrival(path_state->get_arrival(), best_path_state->get_arrival(), analysis_type)) {
      best_path_state = path_state;
    }
  }
  return best_path_state;
}

TimingPathState* TimingStateQuery::getWorstPathState(TimingPoint& timing_point, AnalysisType analysis_type, PathSourceType source_type, TransType trans_type)
{
  if (!hasPathState(timing_point, analysis_type, source_type, trans_type)) {
    return nullptr;
  }

  TimingPathState* best_path_state = nullptr;
  std::map<std::string, TimingPathState>& path_state_map = getPathStateMap(timing_point, analysis_type, source_type, trans_type);
  for (std::pair<const std::string, TimingPathState>& path_state_pair : path_state_map) {
    TimingPathState& path_state = path_state_pair.second;
    if (!isFinite(path_state.get_arrival())) {
      continue;
    }
    if (best_path_state == nullptr || isBetterArrival(path_state.get_arrival(), best_path_state->get_arrival(), analysis_type)) {
      best_path_state = &path_state;
    }
  }
  return best_path_state;
}

TransType TimingStateQuery::getEndPointTransType(TimingPoint& timing_point, AnalysisType analysis_type, PathSourceType source_type)
{
  TransType best_trans_type = TransType::kNone;
  for (TransType trans_type : {TransType::kRise, TransType::kFall}) {
    TimingPathState* path_state = getWorstPathState(timing_point, analysis_type, source_type, trans_type);
    if (path_state == nullptr) {
      continue;
    }
    if (best_trans_type == TransType::kNone
        || isBetterArrival(path_state->get_arrival(), getWorstPathState(timing_point, analysis_type, source_type, best_trans_type)->get_arrival(),
                           analysis_type)) {
      best_trans_type = trans_type;
    }
  }
  return best_trans_type;
}

bool TimingStateQuery::isBetterArrival(double candidate_arrival, double current_arrival, AnalysisType analysis_type)
{
  if (!isFinite(current_arrival)) {
    return true;
  }
  if (analysis_type == AnalysisType::kMin) {
    return candidate_arrival < current_arrival - ista::kTimingTolerance;
  }
  return candidate_arrival > current_arrival + ista::kTimingTolerance;
}

bool TimingStateQuery::isFinite(double value)
{
  return std::isfinite(value);
}

double TimingStateQuery::getDataSlew(TimingPoint& timing_point, AnalysisType analysis_type, TransType trans_type)
{
  const auto& slews = static_cast<const TimingPoint&>(timing_point).get_data_slew_map();
  const auto mode = slews.find(analysis_type);
  if (mode == slews.end() || !mode->second.contains(trans_type)) {
    return 0.0;
  }
  return mode->second.at(trans_type);
}

bool TimingStateQuery::isConstrainedEndPoint(const std::string& end_point)
{
  return isOutputEndPoint(end_point) || isRegisterEndPoint(end_point) || isTimingCheckEndPoint(end_point);
}

bool TimingStateQuery::isOutputEndPoint(const std::string& end_point)
{
  Database& database = _database;
  Pin& pin = database.network().pins()[end_point];
  if (pin.get_is_port() && getStartPointClock(end_point) != nullptr && database.graph().outgoingArcs()[end_point].empty()) {
    return false;
  }
  return pin.get_is_port() && (pin.get_direction() == PinDirection::kOutput || pin.get_direction() == PinDirection::kInout) && hasOutputDelay(end_point);
}

bool TimingStateQuery::hasOutputDelay(const std::string& end_point)
{
  Database& database = _database;
  std::map<std::string, TimingPortConstraint>& port_constraint_map = database.sdc().get_port_constraint_map();
  if (port_constraint_map.count(end_point) == 0) {
    return false;
  }
  TimingPortConstraint& port_constraint = port_constraint_map[end_point];
  return port_constraint.get_has_output_delay_max() || port_constraint.get_has_output_delay_min();
}

bool TimingStateQuery::isRegisterEndPoint(const std::string& end_point)
{
  Database& database = _database;
  Pin& pin = database.network().pins()[end_point];
  if (pin.get_is_port() || database.network().instances().count(pin.get_instance_name(database.strings())) == 0) {
    return false;
  }
  Instance& instance = database.network().instances()[pin.get_instance_name(database.strings())];
  return instance.get_is_sequential() && hasClockPoint(instance.get_clock_pin_name()) && end_point == instance.get_data_pin_name();
}

bool TimingStateQuery::isTimingCheckEndPoint(const std::string& end_point)
{
  if (_database.graph().clockGatingChecks().contains(end_point))
    return true;
  Database& database = _database;
  Pin& pin = database.network().pins()[end_point];
  if (pin.get_is_port() || database.network().instances().count(pin.get_instance_name(database.strings())) == 0) {
    return false;
  }
  Instance& instance = database.network().instances()[pin.get_instance_name(database.strings())];
  if (!instance.get_is_sequential() || !hasClockPoint(instance.get_clock_pin_name())) {
    return false;
  }
  for (TimingCheckArc& timing_check_arc : instance.get_check_arc_list()) {
    if (timing_check_arc.get_data_port() == end_point) {
      return true;
    }
  }
  return false;
}

TimingClock* TimingStateQuery::getStartPointClock(const std::string& start_point)
{
  Database& database = _database;
  for (std::pair<const std::string, TimingClock>& clock_pair : database.sdc().get_clock_map()) {
    for (std::string& clock_source : clock_pair.second.get_source_list()) {
      if (clock_source == start_point) {
        return &clock_pair.second;
      }
    }
  }
  return nullptr;
}

bool TimingStateQuery::hasClockPoint(const std::string& pin_name)
{
  Database& database = _database;
  return database.graph().points().count(pin_name) > 0 && database.graph().points()[pin_name].get_is_clock_point();
}

TimingPathState* TimingStateQuery::getWorstEndPointPathState(const std::string& end_point, AnalysisType analysis_type)
{
  Database& database = _database;
  TimingPathState* end_path_state = getWorstPathState(database.graph().points()[end_point], analysis_type, PathSourceType::kInput);
  if (end_path_state == nullptr) {
    end_path_state = getWorstPathState(database.graph().points()[end_point], analysis_type, PathSourceType::kRegister);
  }
  return end_path_state;
}

}  // namespace ista
