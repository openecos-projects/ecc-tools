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
#include "DelayCalculator.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>
#include <omp.h>

#include "DataManager.hpp"

namespace ista {
DelayCalculator* DelayCalculator::shardForPin(const std::string& pin)
{
  const auto found = _database.network().pins().find(pin);
  const auto& net = found == _database.network().pins().end() ? pin : found->second.get_net_name(_database.strings());
  if (_shards.empty()) { activateNet(net.empty() ? pin : net); return nullptr; }
  return _shards[std::hash<std::string>{}(net.empty() ? pin : net) % _shards.size()].get();
}

DelayCalculator* DelayCalculator::shardForArc(Arc& arc)
{
  if (_shards.empty()) {
    if (arc.get_type() == ArcType::kNet) activateNet(arc.get_owner_name(_database.strings()));
    else shardForPin(arc.get_sink_pin(_database.strings()));
    return nullptr;
  }
  if (arc.get_type() == ArcType::kNet)
    return _shards[std::hash<std::string>{}(arc.get_owner_name(_database.strings())) % _shards.size()].get();
  return shardForPin(arc.get_sink_pin(_database.strings()));
}

void DelayCalculator::initialize(Arc& arc)
{
  arc.resetDelays();
  auto* family = arc.get_type() == ArcType::kCell ? _selection.cellArc(arc) : nullptr;
  for (auto mode : {AnalysisType::kMax, AnalysisType::kMin}) {
    if (family && !family->supportsAnalysis(mode))
      continue;
    for (auto input : {TransType::kRise, TransType::kFall}) {
      if (!family || family->get_timing_arc_list().empty()) {
        arc.supportLane(mode, input, input);
        continue;
      }
      if (!_selection.isClockArcTriggerTrans(*family, input))
        continue;
      for (auto output : _selection.getOutputTransTypeList(*family, input))
        if (!_selection.cellCandidates(*family, input, output, arc.get_sink_pin(_database.strings()), mode).empty())
          arc.supportLane(mode, input, output);
    }
  }
}

double DelayCalculator::pinLoad(std::string pin, AnalysisType analysis, TransType edge)
{
  if (auto* shard = shardForPin(pin)) {
    const std::lock_guard lock(shard->_shard_mutex);
    return shard->pinLoad(pin, analysis, edge);
  }
  return _load.pinLoad(pin, analysis, edge);
}

bool DelayCalculator::calculateDrivingCell(const std::string& pin, TimingCellArc& arc, AnalysisType analysis, TransType output,
                                          double rise_slew, double fall_slew, DelayResult& result)
{
  if (auto* shard = shardForPin(pin)) {
    const std::lock_guard lock(shard->_shard_mutex);
    return shard->calculateDrivingCell(pin, arc, analysis, output, rise_slew, fall_slew, result);
  }
  return _cell.calculateDrivingCell(pin, arc, analysis, output, rise_slew, fall_slew, result);
}

double DelayCalculator::inputPortSlew(std::string pin, AnalysisType analysis, TransType edge)
{
  const auto found = _database.sdc().get_port_constraint_map().find(pin);
  if (found == _database.sdc().get_port_constraint_map().end())
    return 0.;
  const auto& constraint = found->second;
  // Explicit transition overrides driving-cell slew, including zero on an
  // unspecified lane. Driving-cell delay is queried separately.
  if (constraint.get_has_input_transition())
    return constraint.get_input_transition(analysis, edge);
  const auto driver = inputPortTiming(pin, analysis, edge);
  return driver ? driver->get_slew() : 0.;
}

std::optional<DelayResult> DelayCalculator::inputPortTiming(const std::string& start_point, AnalysisType analysis_type, TransType trans_type)
{
  if (auto* shard = shardForPin(start_point)) {
    const std::lock_guard lock(shard->_shard_mutex);
    return shard->inputPortTiming(start_point, analysis_type, trans_type);
  }
  Database& database = _database;
  std::map<std::string, TimingPortConstraint>& port_constraint_map = database.sdc().get_port_constraint_map();
  if (!port_constraint_map.contains(start_point)) {
    return std::nullopt;
  }
  TimingDrivingCell* driving_cell = port_constraint_map.at(start_point).get_driving_cell(analysis_type, trans_type);
  if (driving_cell == nullptr) {
    return std::nullopt;
  }
  std::map<std::string, LibertyCell>& timing_cell_map = database.liberty().get_cell_map();
  if (!timing_cell_map.contains(driving_cell->get_cell_name())) {
    return std::nullopt;
  }
  LibertyCell& timing_cell = timing_cell_map.at(driving_cell->get_cell_name());
  if (timing_cell.get_library_name() != driving_cell->get_library_name()) {
    return std::nullopt;
  }
  for (TimingCellArc& timing_cell_arc : timing_cell.get_cell_arc_list()) {
    if (timing_cell_arc.isThreeStateArc() || timing_cell_arc.get_is_clear_preset_arc())
      continue;
    if (timing_cell_arc.get_source_port() != driving_cell->get_from_pin() || timing_cell_arc.get_sink_port() != driving_cell->get_to_pin()) {
      continue;
    }
    DelayResult timing_result;
    if (calculateDrivingCell(start_point, timing_cell_arc, analysis_type, trans_type, driving_cell->get_input_transition_rise(),
                             driving_cell->get_input_transition_fall(), timing_result)) {
      return timing_result;
    }
  }
  return std::nullopt;
}

void DelayCalculator::initialize(Graph& graph)
{
  auto measurement = _execution_stats.measure(TimingPhase::kDelayGraphInitialization);
  clear();
  const auto started = std::chrono::steady_clock::now();
  auto last_report = started;
  const auto total = graph.arcs().size();
  std::uint64_t completed = 0, cell_arcs = 0, net_arcs = 0;
  for (Arc& arc : graph.arcs()) {
    initialize(arc);
    ++completed;
    if (arc.get_type() == ArcType::kCell) ++cell_arcs;
    if (arc.get_type() == ArcType::kNet) net_arcs++;
    const auto now = std::chrono::steady_clock::now();
    if (now - last_report >= std::chrono::seconds(30)) {
      const double elapsed = std::chrono::duration<double>(now - started).count();
      const double rate = elapsed > 0. ? completed / elapsed : 0.;
      const double eta = rate > 0. ? (total - completed) / rate : 0.;
      STALOG.info(Loc::current(), "STA_PROGRESS phase=arc_transitions completed_arcs=", completed, '/', total,
                  " percent=", total ? (100.0 * completed / total) : 100.0, " cell_arcs=", cell_arcs, " net_arcs=", net_arcs,
                  " elapsed_s=", elapsed, " arcs_per_s=", rate,
                  " eta_s=", eta);
      last_report = now;
    }
  }
  reportWork("arc_transitions");
  const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  STALOG.info(Loc::current(), "STA_PROGRESS_DONE phase=arc_transitions completed_arcs=", completed, '/', total,
              " cell_arcs=", cell_arcs, " net_arcs=", net_arcs,
              " elapsed_s=", elapsed);
}

void DelayCalculator::releaseDriver(const std::string& pin)
{
  if (auto* shard = shardForPin(pin)) {
    const std::lock_guard lock(shard->_shard_mutex);
    return shard->releaseDriver(pin);
  }
  const auto start = std::chrono::steady_clock::now();
  const auto count = responseCount();
  _work.peak = std::max<std::uint64_t>(_work.peak, count);
  _arnoldi.releaseDriver(pin);
  _dmp.releaseDriver(pin);
  _input_port.releaseDriver(pin);
  _work.released += count - responseCount();
  _rc.clear();
  _models.clear();
  _work.release_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
}

void DelayCalculator::reportWork(const char* phase)
{
  auto arnoldi = _arnoldi.takeSolveCount(), dmp = _dmp.takeSolveCount(), port = _input_port.takeSolveCount();
  Work total = _work;
  _work = {};
  for (auto& shard : _shards) {
    arnoldi += shard->_arnoldi.takeSolveCount();
    dmp += shard->_dmp.takeSolveCount();
    port += shard->_input_port.takeSolveCount();
    auto& work = shard->_work;
    total.propagated += work.propagated;
    total.candidates += work.candidates;
    total.released += work.released;
    total.peak = std::max(total.peak, work.peak);
    total.release_ns += work.release_ns;
    work = {};
  }
  STALOG.info(Loc::current(), "STA_DELAY_WORK phase=", phase, " propagated_lanes=", total.propagated, " propagated_candidates=", total.candidates,
              " released_responses=", total.released, " peak_shard_before_release=", total.peak,
              " release_worker_s=", total.release_ns * 1.e-9, " arnoldi_attempts=", arnoldi, " dmp_attempts=", dmp, " port_attempts=", port);
}

void DelayCalculator::completeCellArcDelays(Graph& graph)
{
  // Group unevaluated conditional cell arcs by driver output pin so each net's
  // RC/Arnoldi/DMP caches are built once per driver and independent drivers
  // execute in parallel across shards.
  const auto& strings = _database.strings();
  struct DriverGroup
  {
    std::string driver_pin;
    std::vector<std::size_t> arc_indices;
  };
  std::unordered_map<std::string, std::size_t> group_index;
  std::vector<DriverGroup> groups;
  for (std::size_t idx = 0; idx < graph.arcs().size(); ++idx) {
    auto& arc = graph.arcs()[idx];
    if (arc.get_type() != ArcType::kCell)
      continue;
    auto* family = _selection.cellArc(arc);
    if (!family)
      continue;
    bool has_missing = false;
    for (auto& variant : family->get_timing_arc_list()) {
      if (!variant.get_sdf_cond().empty() && !arc.get_timing_arc_delay_map().contains(variant.get_arc_idx())) {
        has_missing = true;
        break;
      }
    }
    if (!has_missing)
      continue;
    const std::string& driver_pin = arc.get_sink_pin(strings);
    auto [it, inserted] = group_index.try_emplace(driver_pin, groups.size());
    if (inserted)
      groups.push_back(DriverGroup{driver_pin, {}});
    groups[it->second].arc_indices.push_back(idx);
  }

  const auto process_group = [&](const DriverGroup& group) {
    withDriver(group.driver_pin, [&](DelayCalculator& workspace) {
      for (const std::size_t arc_idx : group.arc_indices)
        workspace.completeCellArcDelay(graph, graph.arcs()[arc_idx]);
    });
  };

  const int workers = !_shards.empty() && !omp_in_parallel()
                          ? std::min({std::max(1, _thread_number), static_cast<int>(groups.size()), omp_get_thread_limit()})
                          : 1;
  if (workers >= 2) {
    std::vector<std::exception_ptr> errors(static_cast<std::size_t>(workers));
    std::atomic<bool> failed{false};
#pragma omp parallel for num_threads(workers) schedule(dynamic, 4)
    for (std::size_t g = 0; g < groups.size(); ++g) {
      if (failed.load(std::memory_order_relaxed))
        continue;
      try {
        process_group(groups[g]);
      } catch (...) {
        errors[static_cast<std::size_t>(omp_get_thread_num())] = std::current_exception();
        failed.store(true, std::memory_order_relaxed);
      }
    }
    for (const auto& error : errors)
      if (error)
        std::rethrow_exception(error);
  } else {
    for (const auto& group : groups)
      process_group(group);
  }
  reportWork("sdf");
}

void DelayCalculator::completeCellArcDelay(Graph& graph, Arc& arc)
{
  if (arc.get_type() != ArcType::kCell)
    return;
  auto* family = _selection.cellArc(arc);
  if (!family)
    return;
  std::set<int32_t> missing;
  for (auto& variant : family->get_timing_arc_list())
    if (!variant.get_sdf_cond().empty() && !arc.get_timing_arc_delay_map().contains(variant.get_arc_idx()))
      missing.insert(variant.get_arc_idx());
  if (missing.empty())
    return;

  const auto source = graph.points().find(arc.get_source_pin(_database.strings()));
  for (auto mode : {AnalysisType::kMin, AnalysisType::kMax}) {
    for (auto input : {TransType::kRise, TransType::kFall}) {
      if (!_selection.isClockArcTriggerTrans(*family, input))
        continue;
      std::set<double> slews;
      if (source != graph.points().end()) {
        const auto& data = source->second.get_data_slew_map();
        const auto lane = data.find(mode);
        if (lane != data.end() && lane->second.contains(input))
          slews.insert(lane->second.at(input));
        for (const auto& [clock, state] : source->second.get_clock_state_map())
          for (const auto& [edge, wave] : state.waveforms)
            if (const auto slew = wave.physicalSlew(mode, input))
              slews.insert(*slew);
      }
      if (slews.empty())
        slews.insert(0.);
      for (auto output : _selection.getOutputTransTypeList(*family, input)) {
        // No instance name: evaluate the variant itself without case pruning.
        // This pass runs after analysis; only the per-variant export cache is filled.
        for (auto* variant : _selection.cellCandidates(*family, input, output, "", mode)) {
          if (!missing.contains(variant->get_arc_idx()) || !variant->get_delay_table_map().contains(output))
            continue;
          const double load = _load.arcLoad(arc, mode, output);
          for (double slew : slews) {
            const double delay = _cell.calcTimingArcDelay(arc.get_sink_pin(_database.strings()), *variant, mode, output, slew, load);
            arc.update_timing_arc_delay(variant->get_arc_idx(), mode, input, output, delay, false);
          }
        }
      }
    }
  }
}

double DelayCalculator::calcArcSlew(Arc& arc, AnalysisType analysis_type, TransType input_trans_type, TransType output_trans_type, double input_slew)
{
  if (arc.get_type() == ArcType::kNet) {
    return _wire.calcNetArcSlew(arc, analysis_type, output_trans_type, input_slew);
  }
  TimingCellArc* timing_cell_arc = _selection.cellArc(arc);
  if (timing_cell_arc != nullptr) {
    return _cell.calcTimingCellArcSlew(arc, *timing_cell_arc, analysis_type, input_trans_type, output_trans_type, input_slew);
  }
  return input_slew;
}

double DelayCalculator::calcArcDelay(Arc& arc, AnalysisType analysis_type, TransType input_trans_type, TransType output_trans_type, double input_slew)
{
  if (arc.get_type() == ArcType::kNet) {
    return _wire.calcNetArcDelay(arc, analysis_type, output_trans_type, input_slew);
  }
  TimingCellArc* timing_cell_arc = _selection.cellArc(arc);
  if (timing_cell_arc != nullptr) {
    return _cell.calcTimingCellArcDelay(arc, *timing_cell_arc, analysis_type, input_trans_type, output_trans_type, input_slew);
  }
  if (arc.get_input_output_delay_map().count(analysis_type) > 0 && arc.get_input_output_delay_map()[analysis_type].count(input_trans_type) > 0
      && arc.get_input_output_delay_map()[analysis_type][input_trans_type].count(output_trans_type) > 0) {
    return arc.get_input_output_delay_map()[analysis_type][input_trans_type][output_trans_type];
  }
  if (arc.get_trans_delay_map().count(analysis_type) > 0 && arc.get_trans_delay_map()[analysis_type].count(input_trans_type) > 0) {
    return arc.get_trans_delay_map()[analysis_type][input_trans_type];
  }
  if (analysis_type == AnalysisType::kMin) {
    return arc.get_delay_min();
  }
  return arc.get_delay_max();
}

namespace {
std::unique_ptr<DelayCalculator> calculator;
}

void DelayCalculator::initInst()
{
  if (!calculator)
    calculator = std::make_unique<DelayCalculator>(STADM.getDatabase(), STADM.getConfig());
}
DelayCalculator& DelayCalculator::getInst()
{
  if (!calculator)
    throw std::logic_error("ArcDelayCalculator is not initialized");
  return *calculator;
}
void DelayCalculator::destroyInst()
{
  calculator.reset();
}

std::optional<DelayResult> DelayCalculator::arcDelay(Arc& arc, AnalysisType analysis, TransType input, TransType output, double slew,
                                                     std::optional<double> output_slew_input)
{
  if (auto* shard = shardForArc(arc)) {
    const std::lock_guard lock(shard->_shard_mutex);
    return shard->arcDelay(arc, analysis, input, output, slew, output_slew_input);
  }
  TimingCellArc* cell_arc = _selection.cellArc(arc);
  if (cell_arc && !cell_arc->supportsAnalysis(analysis))
    return std::nullopt;
  if (cell_arc && !_selection.isClockArcTriggerTrans(*cell_arc, input))
    return std::nullopt;
  if (cell_arc && !cell_arc->get_timing_arc_list().empty()) {
    auto candidates = _selection.cellCandidates(*cell_arc, input, output, arc.get_sink_pin(_database.strings()), analysis);
    if (candidates.empty())
      return std::nullopt;
    ++_work.propagated;
    _work.candidates += candidates.size();
    if ((!output_slew_input || *output_slew_input == slew) && !arc.rcFailed(analysis, output) && _selection.isMatchTimingType(*cell_arc, output))
      return _cell.evaluate(arc, *cell_arc, candidates, analysis, input, output, slew);
  }
  DelayResult result;
  result.set_output_trans_type(output);
  result.set_delay(calcArcDelay(arc, analysis, input, output, slew));
  result.set_slew(calcArcSlew(arc, analysis, input, output, output_slew_input.value_or(slew)));
  if (arc.rcFailed(analysis, output)) {
    // Keep the path, with the failed RC state still attached to the arc.
    // The zero delay is a placeholder, not a successful RC solution.
    result.set_delay(0.);
    result.set_slew(output_slew_input.value_or(slew));
  }
  return result;
}

std::optional<DelayResult> DelayCalculator::cellDelay(const std::string& pin, TimingCellArc& arc, AnalysisType analysis, TransType input, TransType output,
                                                      double slew)
{
  if (auto* shard = shardForPin(pin)) {
    const std::lock_guard lock(shard->_shard_mutex);
    return shard->cellDelay(pin, arc, analysis, input, output, slew);
  }
  if (!arc.supportsAnalysis(analysis))
    return std::nullopt;
  if (!_selection.isClockArcTriggerTrans(arc, input))
    return std::nullopt;
  if (!arc.get_timing_arc_list().empty() && _selection.cellCandidates(arc, input, output, pin, analysis).empty())
    return std::nullopt;
  DelayResult result;
  result.set_output_trans_type(output);
  result.set_delay(_cell.calcTimingCellArcDelay(pin, arc, analysis, input, output, slew));
  result.set_slew(_cell.calcTimingCellArcSlew(pin, arc, analysis, input, output, slew));
  return result;
}

double DelayCalculator::checkDelay(TimingCheckArc& arc, AnalysisType analysis, TransType clock, TransType data, double clock_slew, double data_slew)
{
  return _check.calculate(arc, analysis, clock, data, clock_slew, data_slew);
}

}  // namespace ista
