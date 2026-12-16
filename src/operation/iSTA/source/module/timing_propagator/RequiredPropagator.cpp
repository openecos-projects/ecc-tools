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
#include "RequiredPropagator.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <omp.h>
#include <cmath>
#include <cstddef>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "CaptureRequiredFrontier.hpp"
#include "ClockReconvergenceCalculator.hpp"
#include "PhaseProgress.hpp"
#include "TimingTolerance.hpp"
#include "data/TransitionFilter.hpp"

namespace ista {

void RequiredPropagator::propagate()
{
  auto measurement = _database.timingExecutionStats().measure(TimingPhase::kRequired);
  Database& database = _database;
  PhaseProgress required("required_propagation");
  _required.clear();
  _setup_checks.clear();
  _through_index.rebuild(database.sdc(), database.network());
  const double required_time = resolveRequiredTime();

  const bool capture_required = database.graph().pathStatesPruned();
  const bool exhaustive = !capture_required || database.graph().exhaustiveRequired();
  if (exhaustive) {
    seedEndPointRequired(required_time);

    PhaseProgress reverse("required_reverse", "vertices", database.graph().vertexOrder().size());
    for (auto iter = database.graph().vertexOrder().rbegin(); iter != database.graph().vertexOrder().rend(); ++iter) {
      reverse.visit();
      for (std::size_t arc_idx : database.graph().vertices()[*iter].get_outgoing_arc_list()) {
        if (_query.isDisableArc(database.graph().arcs()[arc_idx])) {
          continue;
        }
        if (_query.shouldStopDataPropagation(database.graph().arcs()[arc_idx])) {
          continue;
        }
        propagateRequiredArc(database.graph().arcs()[arc_idx]);
      }
    }
    reverse.finish();
  }
  if (capture_required)
    propagateCaptureRequired(required_time);
  required.finish();
  updateSlack();
}

void RequiredPropagator::propagateCaptureRequired(double required_time)
{
  using Candidates = detail::CaptureRequiredFrontier;
  using Groups = std::map<TimingStateQuery::PathStateGroup, Candidates>;
  using Sources = SparseEnumTable<Groups, PathSourceType, TransType>;
  // Capture metadata is invariant along the data cone. Own each endpoint
  // check once; deque insertion keeps references stable for the whole pass.
  std::deque<PathCheck> checks;
  std::unordered_map<TimingPoint*, Sources> frontiers;
  std::unordered_set<const TimingPoint*> endpoints;
  // Index the immutable clock paths, rather than storing every launch/capture
  // pair. The index dies with this pass so the next propagate sees new clocks.
  ClockReconvergenceCalculator reconvergence(_database, ClockReconvergenceCalculator::CacheMode::kSnapshot);
  std::string common;
  const ExceptionMatcher matcher(_database.sdc(), _database.network());
  // Only these endpoint cones have the single-capture guarantee. Other cones
  // retain every launch state and use ordinary required propagation above.
  PhaseProgress seed("required_capture_seed", "endpoints", _database.graph().endpoints().size());
  for (const auto& endpoint : _database.graph().endpoints()) {
    seed.visit();
    const auto& captures = _database.graph().captureRequiredClocks();
    if (!captures.empty() && !captures.contains(endpoint))
      continue;
    auto& point = _database.graph().points().at(endpoint);
    endpoints.insert(&point);
    const auto mode = point.get_path_state_map().find(AnalysisType::kMax);
    if (mode == point.get_path_state_map().end()) {
      point.set_required(required_time);
      continue;
    }
    for (const auto& [source, edges] : mode->second)
      for (const auto& [edge, states] : edges) {
        auto& groups = frontiers[&point][source][edge];
        for (const auto& [tag, state] : states) {
          if (!captures.empty() && !captures.at(endpoint).contains(state.get_clock_name()))
            continue;
          const auto group = _query.pathStateGroup(state);
          if (groups.contains(group))
            continue;
          auto& candidates = groups[group];
          if (const auto end = _check.checkPath(state, endpoint, AnalysisType::kMax, false)) {
            const auto& check = end->check();
            const double bound = _query.clockPathBound(check.capture_pin, check.capture_clock, check.capture_pin_transition, check.capture_transition);
            checks.push_back(check);
            candidates.insert({&checks.back(), end->required(), bound});
          } else if (!_query.isConstrainedEndPoint(endpoint)) {
            PathCheck check;
            check.required_before_round = required_time;
            checks.push_back(std::move(check));
            candidates.insert({&checks.back(), required_time, 0.});
          }
        }
      }
  }
  seed.finish();
  PhaseProgress consumers("required_capture_consumers", "vertices", _database.graph().vertexOrder().size());
  std::unordered_map<TimingPoint*, std::size_t> remaining_consumers;
  for (const auto vertex_idx : _database.graph().vertexOrder()) {
    consumers.visit();
    auto& vertex_obj = _database.graph().vertices()[vertex_idx];
    const auto& point = vertex_obj.get_timing_point();
    if (point.get_path_state_map().find(AnalysisType::kMax) == point.get_path_state_map().end())
      continue;
    for (const auto index : vertex_obj.get_outgoing_arc_list()) {
      auto& arc = _database.graph().arcs()[index];
      if (_query.isDisableArc(arc) || _query.shouldStopDataPropagation(arc))
        continue;
      ++remaining_consumers[&_database.graph().sinkPoint(arc)];
    }
  }
  consumers.finish();
  PhaseProgress reverse("required_capture_reverse", "vertices", _database.graph().vertexOrder().size());
  for (auto vertex = _database.graph().vertexOrder().rbegin(); vertex != _database.graph().vertexOrder().rend(); ++vertex) {
    reverse.visit();
    auto& point = _database.graph().vertices()[*vertex].get_timing_point();
    const auto mode = point.get_path_state_map().find(AnalysisType::kMax);
    if (mode == point.get_path_state_map().end())
      continue;
    auto& target = frontiers[&point];
    for (auto index : _database.graph().vertices()[*vertex].get_outgoing_arc_list()) {
      auto& arc = _database.graph().arcs()[index];
      if (_query.isDisableArc(arc) || _query.shouldStopDataPropagation(arc))
        continue;
      auto& sink = _database.graph().sinkPoint(arc);
      auto found = frontiers.find(&sink);
      if (found != frontiers.end()) {
        for (auto input : {TransType::kRise, TransType::kFall}) {
          if (!allowsTransition(_database.network(), _database.graph().simValues(), arc.get_source_pin(_database.strings()), input, arc.get_type() == ArcType::kNet))
            continue;
          for (auto output : _query.getOutputTransTypeList(arc, AnalysisType::kMax, input)) {
            if (!allowsTransition(_database.network(), _database.graph().simValues(), arc.get_sink_pin(_database.strings()), output, arc.get_type() == ArcType::kCell))
              continue;
            const double delay = _query.getDataArcDelay(arc, AnalysisType::kMax, input, output);
            for (const auto& [source, edges] : mode->second) {
              const auto source_edge = edges.find(input);
              const auto sink_source = found->second.find(source);
              if (source_edge == edges.end() || sink_source == found->second.end())
                continue;
              const auto sink_edge = sink_source->second.find(output);
              if (sink_edge == sink_source->second.end())
                continue;
              std::set<TimingStateQuery::PathStateGroup> visited;
              for (const auto& [tag, state] : source_edge->second) {
                const auto group = _query.pathStateGroup(state);
                if (!visited.insert(group).second)
                  continue;
                if (state.get_is_clock_source_path() && arc.get_type() == ArcType::kNet
                    && !_database.sdc().clockAllowsNetArc(_database.network(), state.get_clock_name(), arc.get_source_pin(_database.strings()), arc.get_sink_pin(_database.strings())))
                  continue;
                const auto progress = matcher.advanceState(_through_index, state.get_exception_state_list(), arc.get_sink_pin(_database.strings()), output,
                                                           arc.get_type() == ArcType::kNet ? arc.get_source_pin(_database.strings()) : "");
                const auto candidates = sink_edge->second.find(_query.pathStateGroup(state, &progress));
                if (candidates == sink_edge->second.end())
                  continue;
                auto& values = target[source][input][group];
                for (auto candidate : candidates->second) {
                  candidate.required -= delay;
                  candidate.downstream_delay += delay;
                  values.insert(std::move(candidate));
                }
              }
            }
          }
        }
      }
      if (const auto count = remaining_consumers.find(&sink); count != remaining_consumers.end() && --count->second == 0) {
        remaining_consumers.erase(count);
        if (&sink != &point)
          frontiers.erase(&sink);
      }
    }
    for (auto& [source, edges] : target)
      for (auto& [edge, groups] : edges)
        for (auto& [group, candidates] : groups)
          candidates.releaseIndexes();
    for (auto& [source, edges] : mode->second)
      for (auto& [edge, states] : edges)
        for (auto& [tag, state] : states) {
          const auto group = target[source][edge].find(_query.pathStateGroup(state));
          if (group == target[source][edge].end())
            continue;
          for (const auto& candidate : group->second) {
            const auto& check = *candidate.check;
            const double cppr = reconvergence.correction(state.get_crpr_clock_pin(), state.get_crpr_clock_trans_type(), state.get_clock_name(),
                                                         check.capture_pin, check.capture_pin_transition, check.capture_clock, AnalysisType::kMax, common,
                                                         state.get_launch_clock_trans_type(), check.capture_transition);
            double required = _query.roundTime(check.required_before_round + cppr);
            if (check.has_required_adjustment)
              required = _query.roundTime(required + check.required_adjustment);
            required -= candidate.downstream_delay;
            const auto previous = _required.find(&state);
            if (previous == _required.end() || required < previous->second) {
              _required[&state] = required;
              if (endpoints.contains(&point))
                _setup_checks[&state] = check.type == TimingCheckType::kSetup ? check.check_time : 0.;
            }
          }
        }
    if (!remaining_consumers.contains(&point) || target.empty())
      frontiers.erase(&point);
  }
  reverse.finish();
}

double RequiredPropagator::resolveRequiredTime()
{
  Database& database = _database;
  double worst_arrival = 0.0;
  PhaseProgress progress("required_resolve", "endpoints", database.graph().endpoints().size());
  for (const std::string& end_point : database.graph().endpoints()) {
    progress.visit();
    TimingPoint& timing_point = database.graph().points()[end_point];
    if (_query.isFinite(timing_point.get_arrival())) {
      worst_arrival = std::max(worst_arrival, timing_point.get_arrival());
    }
  }
  progress.finish();
  return worst_arrival;
}

void RequiredPropagator::seedEndPointRequired(double required_time)
{
  Database& database = _database;
  PhaseProgress progress("required_seed", "endpoints", database.graph().endpoints().size());
  for (const std::string& end_point : database.graph().endpoints()) {
    progress.visit();
    TimingPoint& point = database.graph().points()[end_point];
    auto mode = point.get_path_state_map().find(AnalysisType::kMax);
    if (mode == point.get_path_state_map().end()) {
      point.set_required(required_time);
      continue;
    }
    for (auto& [source, edges] : mode->second)
      for (auto& [edge, states] : edges)
        for (auto& [tag, state] : states) {
          if (auto end = _check.checkPath(state, end_point, AnalysisType::kMax)) {
            _required[&state] = end->required();
            _setup_checks[&state] = end->check().type == TimingCheckType::kSetup ? end->check().check_time : 0.0;
          } else if (!_query.isConstrainedEndPoint(end_point))
            _required[&state] = required_time;
        }
  }
  progress.finish();
}

void RequiredPropagator::propagateRequiredArc(Arc& arc)
{
  Database& database = _database;
  if (_query.isDisableArc(arc)) {
    return;
  }
  if (_query.shouldStopDataPropagation(arc)) {
    return;
  }
  TimingPoint& source_point = database.graph().sourcePoint(arc);
  TimingPoint& sink_point = database.graph().sinkPoint(arc);
  const auto source_mode = source_point.get_path_state_map().find(AnalysisType::kMax);
  const auto sink_mode = sink_point.get_path_state_map().find(AnalysisType::kMax);
  if (source_mode == source_point.get_path_state_map().end() || sink_mode == sink_point.get_path_state_map().end())
    return;
  ExceptionMatcher matcher(database.sdc(), database.network());
  for (auto& [source, edges] : source_mode->second) {
    const auto sink_source = sink_mode->second.find(source);
    if (sink_source == sink_mode->second.end())
      continue;
    for (auto& [input_edge, states] : edges)
      for (auto output_edge : _query.getOutputTransTypeList(arc, AnalysisType::kMax, input_edge)) {
        const auto sink_edge = sink_source->second.find(output_edge);
        if (sink_edge == sink_source->second.end())
          continue;
        const double delay = _query.getDataArcDelay(arc, AnalysisType::kMax, input_edge, output_edge);
        for (auto& [tag, state] : states) {
          if (state.get_is_clock_source_path() && arc.get_type() == ArcType::kNet
              && !database.sdc().clockAllowsNetArc(database.network(), state.get_clock_name(), arc.get_source_pin(_database.strings()), arc.get_sink_pin(_database.strings())))
            continue;
          const auto progress = matcher.advanceState(_through_index, state.get_exception_state_list(), arc.get_sink_pin(_database.strings()), output_edge,
                                                     arc.get_type() == ArcType::kNet ? arc.get_source_pin(_database.strings()) : "");
          const auto target_tag = matcher.makePathStateTag(state.get_clock_name(), state.get_launch_clock_trans_type(), progress,
                                                           state.get_is_clock_source_path(), state.crprPathTag(), state.get_launch_clock_edge_index());
          const auto target = sink_edge->second.find(target_tag);
          if (target == sink_edge->second.end())
            continue;
          const auto required = _required.find(&target->second);
          if (required == _required.end())
            continue;
          const double candidate = required->second - delay;
          const auto current = _required.find(&state);
          if (current == _required.end() || candidate < current->second)
            _required[&state] = candidate;
        }
      }
  }
}

void RequiredPropagator::updateSlack()
{
  Database& database = _database;
  const auto& required_values = _required;
  const auto& setup_checks = _setup_checks;
  const auto update = [&](GraphVertex& vertex) {
    TimingPoint& timing_point = vertex.get_timing_point();
    const TimingPathState* worst = nullptr;
    double slack = std::numeric_limits<double>::infinity(), required = 0.0;
    const auto mode = timing_point.get_path_state_map().find(AnalysisType::kMax);
    if (mode != timing_point.get_path_state_map().end())
      for (const auto& [source, edges] : mode->second)
        for (const auto& [edge, states] : edges)
          for (const auto& [tag, state] : states) {
            const auto value = required_values.find(&state);
            if (value != required_values.end() && value->second - state.get_arrival() < slack) {
              slack = value->second - state.get_arrival();
              required = value->second;
              worst = &state;
            }
          }
    if (worst) {
      timing_point.set_arrival(worst->get_arrival());
      timing_point.set_required(required);
      timing_point.set_slack(slack);
      timing_point.set_launch_time(worst->get_launch_time());
      timing_point.setLaunchClockId(database.strings(), worst->clockNameId());
      if (auto check = setup_checks.find(worst); check != setup_checks.end())
        timing_point.set_setup_check_time(check->second);
    }
  };
  auto& vertices = database.graph().vertices();
  const int workers = omp_in_parallel() ? 1 : std::max(1, std::min({_threads, static_cast<int>(vertices.size() / 128), omp_get_thread_limit()}));
  PhaseProgress progress("slack", "vertices", vertices.size());
  if (workers == 1) {
    for (auto& vertex : vertices) {
      progress.visit();
      update(vertex);
    }
    progress.finish();
    return;
  }
  std::vector<std::exception_ptr> errors(workers);
  std::atomic<bool> failed{false};
#pragma omp parallel num_threads(workers)
  {
    std::size_t pending = 0;
#pragma omp for schedule(static) nowait
    for (std::size_t index = 0; index < vertices.size(); ++index) {
      if (failed.load(std::memory_order_relaxed))
        continue;
      try {
        update(vertices[index]);
        if (++pending == 256) {
          progress.completeBatch(pending);
          pending = 0;
        }
      } catch (...) {
        errors[omp_get_thread_num()] = std::current_exception();
        failed.store(true, std::memory_order_relaxed);
      }
    }
    try {
      progress.completeBatch(pending);
    } catch (...) {
      errors[omp_get_thread_num()] = std::current_exception();
    }
  }
  for (const auto& error : errors)
    if (error)
      std::rethrow_exception(error);
  progress.finish();
}

}  // namespace ista
