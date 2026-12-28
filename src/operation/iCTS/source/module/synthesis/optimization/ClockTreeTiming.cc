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
/** @file ClockTreeTiming.cc @brief Four-state arrival windows and local FLUTE/NLDM propagation. */
#include <omp.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <numeric>
#include <ranges>
#include <utility>

#include "ClockEvalState.hh"
#include "ClockTreeModel.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "timing/FastSTADmpCeff.hh"

namespace icts::optimization {
namespace {

auto hasState(unsigned mask, std::size_t index) -> bool
{
  return (mask & (1U << index)) != 0U;
}

struct DriverWaveforms
{
  icts::DriverTiming electrical;
  // Source states with the electrical input slew reuse the same evaluation.
  std::array<std::optional<icts::DriverTiming>, 2> nominal;
  unsigned output_valid = 0U;
};

auto priceDriver(const FastStaLibertyCell* cell, const Signal& input, const ElectricalSlew& electrical, double cap_pf, std::size_t analysis)
    -> std::optional<DriverWaveforms>
{
  const auto kind = analysis == 0U ? FastStaAnalysisKind::kEarly : FastStaAnalysisKind::kLate;
  const auto base = 2U * analysis;
  const auto inverted = static_cast<std::size_t>(cell != nullptr && cell->timing_arc.negative_unate);
  const auto evaluate = [&](const icts::EdgeValues& slew) -> std::optional<icts::DriverTiming> {
    return cell == nullptr ? std::optional<icts::DriverTiming>{{.slew_ns = slew, .worst_slew_ns = slew}}
                           : icts::StageTimingModel::evaluateDriver(*cell, slew, cap_pf, kind);
  };
  const icts::EdgeValues slew{electrical.values[base], electrical.values[base + 1U]};
  const auto timing = evaluate(slew);
  if (!timing) {
    return std::nullopt;
  }
  DriverWaveforms result{.electrical = *timing, .nominal = {}};
  for (std::size_t edge = 0; edge < 2U; ++edge) {
    if (hasState(electrical.valid, base + edge)) {
      result.output_valid |= 1U << (base + (edge ^ inverted));
    }
    const auto state = base + edge;
    const auto local = static_cast<std::size_t>(input.falling[state]);
    if (hasState(input.valid, state) && input.slew[state] != slew[local]) {
      auto nominal_slew = slew;
      nominal_slew[local] = input.slew[state];
      auto& nominal = result.nominal[edge];
      nominal = evaluate(nominal_slew);
      if (!nominal) {
        return std::nullopt;
      }
      const auto output = local ^ inverted;
      auto& worst = result.electrical.worst_slew_ns[output];
      worst = std::max(worst, nominal->worst_slew_ns[output]);
    }
  }
  return result;
}

}  // namespace

auto DetailedOutputSlew(const Branch& driver, double nominal_load_pf, double projected_load_pf, const ElectricalSlew& nominal_slew)
    -> std::optional<ElectricalSlew>
{
  ElectricalSlew result;
  const auto* cell = driver.driverData().cell;
  const auto input = driver.signal.electricalSlew();
  for (std::size_t analysis = 0; analysis < 2U; ++analysis) {
    const auto reference = priceDriver(cell, driver.signal, input, nominal_load_pf, analysis);
    const auto projected = priceDriver(cell, driver.signal, input, projected_load_pf, analysis);
    if (!reference || !projected) {
      return std::nullopt;
    }
    for (std::size_t edge = 0; edge < 2U; ++edge) {
      const auto bin = 2U * analysis + edge;
      if (hasState(nominal_slew.valid & projected->output_valid, bin)) {
        result.include(bin, StageTimingModel::projectedTransition(nominal_slew.values[bin], reference->electrical.worst_slew_ns[edge],
                                                                  projected->electrical.worst_slew_ns[edge]));
      }
    }
  }
  return result;
}

auto PreservesCheckpointTiming(Checkpoint checkpoint, const TimingWindow& before, const TimingWindow& after, std::optional<double> skew_target_ns) -> bool
{
  if (before.valid != after.valid || before.endpoints != after.endpoints) {
    return false;
  }
  if (checkpoint < Checkpoint::kDelayReduction) {
    return true;
  }
  if (after.generated_depth > before.generated_depth) {
    return false;
  }
  for (std::size_t edge = 2U; edge < before.max.size(); ++edge) {
    if (hasState(before.valid, edge) && after.max[edge] > before.max[edge] + kTimingEpsilonNs) {
      return false;
    }
  }
  return (checkpoint < Checkpoint::kSkewBalance && !(skew_target_ns && checkpoint == Checkpoint::kPowerAreaRecovery))
         || after.skew() <= std::max(before.skew(), skew_target_ns.value_or(0.0)) + kTimingEpsilonNs;
}

auto ClockSkewGroups(std::span<const ClockPathBudget> paths, std::size_t nodes) -> std::vector<NodeId>
{
  std::vector<NodeId> parents(nodes, kNoNode);
  std::vector<std::size_t> size(nodes, 1U);
  const auto find = [&](NodeId id) {
    if (parents[id] == kNoNode) {
      parents[id] = id;
    }
    while (id != parents[id]) {
      id = parents[id] = parents[parents[id]];
    }
    return id;
  };
  for (const auto& path : paths) {
    if (!path.connectsSinks()) {
      continue;
    }
    auto first = find(path.late);
    auto second = find(path.early);
    if (first != second) {
      if (size[first] < size[second]) {
        std::swap(first, second);
      }
      parents[second] = first;
      size[first] += size[second];
    }
  }
  for (NodeId id = 0U; id < parents.size(); ++id) {
    if (parents[id] != kNoNode) {
      parents[id] = find(id);
    }
  }
  return parents;
}

static auto improvesPathGroups(std::span<const ClockPathBudget> before, std::span<const NodeId> groups, std::optional<double> improving_domain_target_ns,
                               const auto& measure) -> bool
{
  if (groups.empty()) {
    return false;
  }
  const double target_ns = improving_domain_target_ns.value_or(0.0);
  std::vector<double> previous(groups.size(), target_ns);
  std::vector<double> next(groups.size(), target_ns);
  double removed_excess = 0.0;
  for (std::size_t i = 0; i < before.size(); ++i) {
    if (!before[i].connectsSinks()) {
      continue;
    }
    const double skew = measure(i);
    if (!std::isfinite(skew)) {
      return false;
    }
    const auto group = groups[before[i].late];
    previous[group] = std::max(previous[group], before[i].timing.skew_ns);
    next[group] = std::max(next[group], skew);
    removed_excess += std::max(0.0, before[i].timing.skew_ns - target_ns) - std::max(0.0, skew - target_ns);
  }
  // Several directed paths can share the limiting skew. When the measured
  // domain also improves, reductions on a subset justify keeping the edits.
  return (std::ranges::max(next) < std::ranges::max(previous) - kTimingEpsilonNs || (improving_domain_target_ns && removed_excess > kTimingEpsilonNs))
         && std::ranges::equal(previous, next, [](double old, double candidate) { return candidate <= old + kTimingEpsilonNs; });
}

auto ImprovesConnectedClockPathSkew(std::span<const ClockPathBudget> before, std::span<const ClockPathBudget> after, std::span<const NodeId> groups,
                                    std::optional<double> improving_domain_target_ns) -> bool
{
  return before.size() == after.size() && improvesPathGroups(before, groups, improving_domain_target_ns, [&](std::size_t i) {
           return after[i].connectsSinks() ? after[i].timing.skew_ns : std::numeric_limits<double>::infinity();
         });
}

auto ClockTreeModel::hasDirectedSkewProgress(const ClockEvalState& before) const -> bool
{
  if (!hasConnectedClockPaths() || before.independent_routes) {
    return true;
  }
  const auto& index = *_clock_paths;
  const auto arrival
      = [&](NodeId id) -> const TimingValues& { return (_changed_path_arrivals[id] ? _retained_path_arrivals[id] : index.initial_arrivals[id]).values; };
  // The editable index drops inactive checks and recalculates its baseline.
  // Compare to the measured checkpoint in its original check order. A
  // common prefix affects slack, but cancels in both same-analysis skews.
  return improvesPathGroups(before.clock_paths, index.sink_groups, std::nullopt, [&](std::size_t i) {
    const auto& path = before.clock_paths[i];
    return path.measure(arrival(path.late), arrival(path.early)).skew_ns;
  });
}

auto TimingWindow::include(const TimingWindow& other, const TimingValues& offset) -> void
{
  for (std::size_t state = 0; state < min.size(); ++state) {
    if (!hasState(other.valid, state)) {
      continue;
    }
    const double early = other.min[state] + offset[state];
    const double late = other.max[state] + offset[state];
    min[state] = hasState(valid, state) ? std::min(min[state], early) : early;
    max[state] = hasState(valid, state) ? std::max(max[state], late) : late;
  }
  for (std::size_t edge = 0U; edge < late_samples.size(); ++edge) {
    if (!hasState(other.valid, edge + 2U)) {
      continue;
    }
    const auto samples = other.late_samples[edge];
    late_samples[edge] += samples;
    late_arrival_sum[edge] += other.late_arrival_sum[edge] + static_cast<double>(samples) * offset[edge + 2U];
  }
  valid |= other.valid;
  endpoints += other.endpoints;
  leaf_stages += other.leaf_stages;
  generated_depth = std::max(generated_depth, other.generated_depth);
}

auto TimingWindow::latest() const -> double
{
  double latest = -std::numeric_limits<double>::infinity();
  for (std::size_t state = 2; state < max.size(); ++state) {
    if (hasState(valid, state)) {
      latest = std::max(latest, max[state]);
    }
  }
  return latest;
}

auto TimingWindow::skew() const -> double
{
  double spread = 0.0;
  for (std::size_t state = 2; state < max.size(); ++state) {
    if (hasState(valid, state)) {
      spread = std::max(spread, max[state] - min[state]);
    }
  }
  return spread;
}

auto TimingWindow::preservesEarlyEdges(const TimingWindow& next) const -> bool
{
  for (std::size_t edge = 2U; edge < min.size(); ++edge) {
    if (hasState(valid, edge) && (!hasState(next.valid, edge) || next.min[edge] < min[edge] - kTimingEpsilonNs)) {
      return false;
    }
  }
  return true;
}

auto TimingWindow::firstDelaySkewBudgetViolation(const TimingWindow& next, bool allow_delay_gain) const -> std::optional<std::size_t>
{
  // A late edge can spend only its own arrival improvement on added skew.
  for (std::size_t state = 2U; state < max.size(); ++state) {
    if (hasState(valid, state)) {
      const double skew_growth = (next.max[state] - next.min[state]) - (max[state] - min[state]);
      const double delay_gain = std::max(0.0, max[state] - next.max[state]);
      const double allowed_growth = (allow_delay_gain ? delay_gain : 0.0) + kTimingEpsilonNs;
      if (skew_growth > allowed_growth) {
        return state;
      }
    }
  }
  return std::nullopt;
}

auto TimingWindow::preservesDelaySkewBudget(const TimingWindow& next, bool allow_delay_gain) const -> bool
{
  return valid == next.valid && !firstDelaySkewBudgetViolation(next, allow_delay_gain);
}

auto TimingWindow::acceptsFinalAreaRecovery(const TimingWindow& next, double target_ns, bool require_per_edge) const -> bool
{
  if (valid != next.valid || endpoints != next.endpoints) {
    return false;
  }
  const double late_delta = next.latest() - latest();
  if ((late_delta > kTimingEpsilonNs && (require_per_edge || skew() - next.skew() <= late_delta + kTimingEpsilonNs))
      || next.skew() > std::max(skew(), target_ns) + kTimingEpsilonNs) {
    return false;
  }
  if (require_per_edge) {
    for (std::size_t state = 2U; state < max.size(); ++state) {
      if (hasState(valid, state)
          && (next.max[state] > max[state] + kTimingEpsilonNs
              || next.max[state] - next.min[state] > std::max(max[state] - min[state], target_ns) + kTimingEpsilonNs)) {
        return false;
      }
    }
  }
  return true;
}

ClockTreeModel::ClockTreeModel(const ClockOptEnv& environment, std::vector<Branch> nodes, double area_ceiling)
    : _environment(&environment), _nodes(std::move(nodes)), _area_ceiling(area_ceiling)
{
  std::vector<NodeId> order;
  order.reserve(_nodes.size());
  std::vector<std::pair<NodeId, NetPrices*>> jobs;
  const bool price_coupling = environment.checkpoint == Checkpoint::kDelayReduction && !environment.independent_routes && environment.routing
                              && !environment.routing->hasSpatialCoupling()
                              && environment.routing->rc().timing_capacitance_per_um_pf > environment.routing->rc().capacitance_per_um_pf;
  for (NodeId id = 0; id < _nodes.size(); ++id) {
    auto& node = _nodes[id];
    if (node.parent == kNoNode) {
      order.push_back(id);
    }
    if (node.generated && node.driverData().cell != nullptr) {
      _area += node.driverData().cell->area_um2;
    }
    const bool spatial_driver
        = (node.generated || RequiresFullTrackCap(node, _nodes)) && environment.routing != nullptr && environment.routing->hasSpatialCoupling();
    if (node.active && node.driver() && (node.driverData().timing_cap_pf <= 0.0 || spatial_driver || (price_coupling && node.generated))) {
      jobs.emplace_back(id, &(*_net_prices)[id]);
    }
  }
  const auto workers = environment.wrapper == nullptr ? 1 : static_cast<int>(Wrapper::queryParallelWorkerCount());
  struct Loads
  {
    double timing_cap_pf;
    double cap_pf;
    double route_load_reserve_pf;
    double full_track_load_pf;
  };
  std::vector<std::optional<Loads>> priced(jobs.size());
  std::exception_ptr error;
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && jobs.size() >= 128U)
  for (std::ptrdiff_t index = 0; index < std::ssize(jobs); ++index) {
    const auto [id, prices] = jobs[index];
    try {
      if (const auto timing = price(id, *prices, nullptr)) {
        priced[index] = Loads{timing->timing_cap_pf, timing->cap_pf, timing->route_load_reserve_pf,
                              environment.checkpoint == Checkpoint::kInitial ? timing->full_track_load_pf : timing->projected_load_pf};
      }
    } catch (...) {
#pragma omp critical(icts_clock_model_pricing_failure)
      if (!error) {
        error = std::current_exception();
      }
    }
  }
  if (error) {
    std::rethrow_exception(error);
  }
  // Price against immutable driver geometry. Publishing a load can detach
  // the driver's shared record, so wait for every worker to finish reading.
  for (std::size_t index = 0U; index < jobs.size(); ++index) {
    const auto& timing = priced[index];
    auto& node = _nodes[jobs[index].first];
    auto& driver = node.editDriver();
    if (driver.timing_cap_pf <= 0.0 || (price_coupling && node.generated && driver.timing_cap_pf <= driver.cap_pf)) {
      const double coupled_delta = timing ? std::max(0.0, timing->timing_cap_pf - timing->cap_pf) : 0.0;
      driver.timing_cap_pf = timing && timing->timing_cap_pf > 0.0 ? std::max(timing->timing_cap_pf, driver.cap_pf + coupled_delta) : driver.cap_pf;
    }
    if (environment.routing != nullptr && environment.routing->hasSpatialCoupling() && timing) {
      if (node.generated) {
        driver.route_load_reserve_pf = timing->route_load_reserve_pf;
      }
      if (RequiresFullTrackCap(node, _nodes) || environment.checkpoint != Checkpoint::kInitial) {
        driver.full_track_trunk_load_pf = timing->full_track_load_pf;
      }
    }
  }
  decltype(priced){}.swap(priced);
  for (std::size_t index = 0; index < order.size(); ++index) {
    const auto& children = _nodes[order[index]].driverData().children;
    order.insert(order.end(), children.begin(), children.end());
  }
  for (const auto id : order | std::views::reverse) {
    _nodes[id].setLocalWindow(recalculate(id));
    _nodes[id].timing_revision = _timing_revision;
    if (_nodes[id].parent == kNoNode) {
      indexRoot(id, true);
    }
  }
}

auto ClockTreeModel::depth(NodeId id) const -> std::size_t
{
  std::size_t result = 0U;
  for (auto parent = _nodes[id].parent; parent != kNoNode; parent = _nodes[parent].parent) {
    ++result;
  }
  return result;
}

auto ClockTreeModel::generatedDepth(NodeId id) const -> std::size_t
{
  std::size_t result = 0U;
  for (auto parent = _nodes[id].parent; parent != kNoNode; parent = _nodes[parent].parent) {
    result += static_cast<std::size_t>(_nodes[parent].generated);
  }
  return result;
}

auto ClockTreeModel::canPadToDepth(NodeId child, std::size_t late_leg_depth) const -> bool
{
  return generatedDepth(child) + _nodes[child].localWindow().generated_depth < late_leg_depth;
}

auto ClockTreeModel::lateLegDepth(NodeId subtree) const -> std::size_t
{
  const auto& node = _nodes[subtree];
  const auto latest = window(subtree).latest();
  auto result = std::numeric_limits<std::size_t>::max();
  if (node.endpoint) {
    const auto arrival = pathArrival(subtree);
    for (const auto edge : {2U, 3U}) {
      if (hasState(node.signal.valid, edge) && arrival.values[edge] >= latest - kTimingEpsilonNs) {
        result = generatedDepth(subtree);
      }
    }
  }
  for (const auto child : node.driverData().children) {
    if (window(child).latest() >= latest - kTimingEpsilonNs) {
      result = std::min(result, lateLegDepth(child));
    }
  }
  return result == std::numeric_limits<std::size_t>::max() ? generatedDepth(subtree) : result;
}

auto ClockTreeModel::root(NodeId id) const -> NodeId
{
  while (_nodes[id].parent != kNoNode) {
    id = _nodes[id].parent;
  }
  return id;
}

auto ClockTreeModel::recalculate(NodeId id) const -> TimingWindow
{
  const auto& node = _nodes[id];
  TimingWindow result;
  if (node.active && node.endpoint && node.signal.valid != 0U) {
    TimingValues v{};
    v.fill(node.virtual_delay_ns);
    result = {.min = v,
              .max = v,
              .valid = node.signal.valid,
              .endpoints = 1U,
              .late_arrival_sum = {hasState(node.signal.valid, 2U) ? node.virtual_delay_ns : 0.0,
                                   hasState(node.signal.valid, 3U) ? node.virtual_delay_ns : 0.0},
              .late_samples = {hasState(node.signal.valid, 2U), hasState(node.signal.valid, 3U)}};
  }
  for (const auto child : node.driverData().children) {
    const auto& receiver = _nodes[child];
    auto downstream = receiver.localWindow();
    downstream.valid &= receiver.signal.valid;
    result.include(downstream, receiver.signal.arrival);
  }
  result.leaf_stages += static_cast<std::size_t>(node.generated && leaf(id));
  result.generated_depth += static_cast<std::size_t>(node.generated && !node.driverData().children.empty());
  return result;
}

auto ClockTreeModel::indexRoot(NodeId id, bool add) -> void
{
  const auto& branch = _nodes[id];
  if (add && branch.active && branch.parent == kNoNode) {
    _active_roots.insert(id);
  } else if (!add) {
    _active_roots.erase(id);
  }
  const auto local = branch.localWindow();
  const auto mask = local.valid & branch.signal.valid;
  for (std::size_t state = 0; state < 4; ++state) {
    if (!hasState(mask, state)) {
      continue;
    }
    const double low = local.min[state] + branch.signal.arrival[state];
    const double high = local.max[state] + branch.signal.arrival[state];
    if (add) {
      _minima[state].insert(low);
      _maxima[state].insert(high);
    } else {
      _minima[state].erase(_minima[state].find(low));
      _maxima[state].erase(_maxima[state].find(high));
    }
  }
}

auto ClockTreeModel::totalLateArrival() const -> double
{
  TimingWindow total;
  for (const auto id : _active_roots) {
    const auto& root = _nodes[id];
    total.include(root.localWindow(), root.signal.arrival);
  }
  const auto samples = total.late_samples[0] + total.late_samples[1];
  // Express the sum in sinks, even when timing propagates both source edges.
  return samples == 0U ? 0.0 : (total.late_arrival_sum[0] + total.late_arrival_sum[1]) * total.endpoints / samples;
}

auto ClockTreeModel::window() const -> TimingWindow
{
  TimingWindow result;
  for (std::size_t state = 0; state < 4; ++state) {
    if (!_minima[state].empty()) {
      result.min[state] = *_minima[state].begin();
      result.max[state] = *_maxima[state].rbegin();
      result.valid |= 1U << state;
    }
  }
  for (const auto id : _active_roots) {
    const auto& root_window = _nodes[id].localWindow();
    result.generated_depth = std::max(result.generated_depth, root_window.generated_depth);
    result.endpoints += root_window.endpoints;
  }
  return result;
}

auto ClockTreeModel::window(NodeId id) const -> TimingWindow
{
  auto result = _nodes[id].localWindow();
  for (auto node = id; node != kNoNode; node = _nodes[node].parent) {
    const auto& signal = _nodes[node].signal;
    for (std::size_t state = 0; state < 4; ++state) {
      result.min[state] += signal.arrival[state];
      result.max[state] += signal.arrival[state];
    }
    result.valid &= signal.valid;
  }
  return result;
}

auto ClockTreeModel::lateOutputSlew(NodeId id) const -> double
{
  const auto& node = _nodes[id];
  double slew = 0.0;
  for (std::size_t edge = 2U; edge < node.driverData().output_slew.values.size(); ++edge) {
    if (hasState(node.driverData().output_slew.valid, edge)) {
      slew = std::max(slew, node.driverData().output_slew.values[edge]);
    }
  }
  return slew;
}

auto ClockTreeModel::couplingResponse(NodeId id, const FastStaLibertyCell& cell) const -> std::optional<CouplingResponse>
{
  return loadResponse(_nodes[id], cell, _nodes[id].driverData().cap_pf, _nodes[id].driverData().timing_cap_pf);
}

auto ClockTreeModel::routeLoadResponse(NodeId id, const FastStaLibertyCell& cell) const -> std::optional<CouplingResponse>
{
  const auto& stage = _nodes[id];
  if (_environment->timing && _environment->timing->reservesAccess()) {
    const auto* model = masterTiming(stage);
    if (model && model->reservesAccess()) {
      const auto& driver = stage.driverData();
      const auto reserve = model->accessReservePf(DrivesOnlyTerminals(stage, _nodes) ? driver.children.size() : 0U);
      return loadResponse(stage, cell, driver.timing_cap_pf,
                          std::max({driver.full_track_trunk_load_pf, driver.timing_cap_pf + driver.route_load_reserve_pf,
                                    std::max(driver.cap_pf, driver.timing_cap_pf) + reserve}));
    }
  }
  if (_environment->routing != nullptr && _environment->routing->hasSpatialCoupling()) {
    // The measured late load already includes the modeled neighbors. Only the
    // remaining possible load can add delay on an independently routed branch.
    return loadResponse(stage, cell, stage.driverData().timing_cap_pf, stage.driverData().timing_cap_pf + stage.driverData().route_load_reserve_pf);
  }
  return couplingResponse(id, cell);
}

auto ClockTreeModel::loadResponse(const Branch& stage, const FastStaLibertyCell& cell, double from_pf, double to_pf) -> std::optional<CouplingResponse>
{
  if ((stage.signal.valid & 0b1100U) == 0U) {
    return std::nullopt;
  }
  const auto electrical = stage.signal.electricalSlew();
  const auto physical = priceDriver(&cell, stage.signal, electrical, from_pf, 1U);
  const auto coupled = priceDriver(&cell, stage.signal, electrical, to_pf, 1U);
  if (!physical || !coupled) {
    return std::nullopt;
  }
  CouplingResponse response{.delay_penalty_ns = -std::numeric_limits<double>::infinity(), .output_slew_ns = 0.0};
  for (std::size_t state = 2U; state < stage.signal.slew.size(); ++state) {
    if (hasState(coupled->output_valid, state)) {
      response.output_slew_ns = std::max(response.output_slew_ns, coupled->electrical.worst_slew_ns[state - 2U]);
    }
    if (hasState(stage.signal.valid, state)) {
      const auto edge = stage.signal.falling[state] != cell.timing_arc.negative_unate ? 1U : 0U;
      const auto& nominal_coupled = coupled->nominal[state - 2U];
      const auto& nominal_physical = physical->nominal[state - 2U];
      const double projected = (nominal_coupled ? *nominal_coupled : coupled->electrical).delay_ns[edge];
      const double delay = projected - (nominal_physical ? *nominal_physical : physical->electrical).delay_ns[edge];
      response.projected_delay_ns = std::max(response.projected_delay_ns, projected);
      response.delay_by_state_ns[state] = delay;
      response.delay_penalty_ns = std::max(response.delay_penalty_ns, delay);
    }
  }
  return response;
}

auto DetailedRouteDelay(const Branch& branch, double reserve_pf) -> TimingValues
{
  const auto& driver = branch.driverData();
  TimingValues delay{};
  if (branch.generated && driver.cell != nullptr && reserve_pf > 0.0) {
    if (const auto response = ClockTreeModel::loadResponse(branch, *driver.cell, driver.timing_cap_pf, driver.timing_cap_pf + reserve_pf)) {
      for (std::size_t edge = 2U; edge < delay.size(); ++edge) {
        delay[edge] = std::max(0.0, response->delay_by_state_ns[edge]);
      }
    }
  }
  return delay;
}

auto DetailedRouteWireDelay(const ClockRouteSegmentRc& rc, const Branch& driver, const Branch& receiver, double reserve_pf) -> double
{
  if (rc.dbu_per_um <= 0 || reserve_pf <= 0.0) {
    return 0.0;
  }
  // Price the first moment of the additional distributed load out to this
  // receiver. The driver's Liberty delay separately prices its load.
  const auto span_um = ManhattanDbu(driver.driverData().output, receiver.input) / rc.dbu_per_um;
  return rc.resistance_per_um_ohm * span_um * reserve_pf * kOhmPfToNs / 2.0;
}

auto ClockTreeModel::stageRouteDelay(NodeId id) const -> TimingValues
{
  const auto& node = _nodes[id];
  if (!node.generated || node.driverData().cell == nullptr || node.driverData().route_load_reserve_pf <= 0.0) {
    return {};
  }
  auto& cached = _route_exposure[id];
  if (cached.revision != node.timing_revision) {
    cached = {node.timing_revision, DetailedRouteDelay(node, node.driverData().route_load_reserve_pf)};
  }
  return cached.delay;
}

auto ClockTreeModel::addRouteDelay(NodeId id, TimingWindow& timing) const -> void
{
  if (timing.valid != 0U) {
    const auto delay = stageRouteDelay(id);
    for (std::size_t edge = 2U; edge < delay.size(); ++edge) {
      timing.max[edge] += delay[edge];
    }
  }
}

auto ClockTreeModel::exposedLateWindow(NodeId id) const -> TimingWindow
{
  auto result = window(id);
  addRouteDelay(id, result);
  return result;
}

auto ClockTreeModel::routeExposedSubtree(NodeId id) const -> TimingWindow
{
  // Independent skew uses exactly this route-exposed window, with
  // the same child order and a separate sibling-skew accumulator.
  return independentSubtree(id).window;
}

auto ClockTreeModel::routeExposedBranchWindow(NodeId id) const -> TimingWindow
{
  auto result = routeExposedSubtree(id);
  for (auto node = id; node != kNoNode; node = _nodes[node].parent) {
    const auto& signal = _nodes[node].signal;
    for (std::size_t state = 0U; state < signal.arrival.size(); ++state) {
      result.min[state] += signal.arrival[state];
      result.max[state] += signal.arrival[state];
    }
    result.valid &= signal.valid;
    if (_nodes[node].parent != kNoNode) {
      addRouteDelay(_nodes[node].parent, result);
    }
  }
  return result;
}

namespace {

auto mergeIndependentWindow(TimingWindow& aggregate, const TimingWindow& branch, const TimingValues& offset, double& skew) -> void
{
  for (std::size_t edge = 2U; edge < offset.size(); ++edge) {
    if (hasState(aggregate.valid & branch.valid, edge)) {
      skew = std::max({skew, branch.max[edge] + offset[edge] - aggregate.min[edge], aggregate.max[edge] - branch.min[edge] - offset[edge]});
    }
  }
  aggregate.include(branch, offset);
}

}  // namespace

auto ClockTreeModel::independentSubtree(NodeId id) const -> const RouteWindowCache&
{
  // Revisions are per subtree. They also distinguish a speculative
  // edit and its rollback, which have the same retained edit count.
  _route_windows.resize(_nodes.size());
  if (_route_windows[id].revision == _nodes[id].timing_revision) {
    return _route_windows[id];
  }
  std::vector<NodeId> order{id};
  for (std::size_t i = 0U; i < order.size(); ++i) {
    for (auto child : _nodes[order[i]].driverData().children) {
      if (_route_windows[child].revision != _nodes[child].timing_revision) {
        order.push_back(child);
      }
    }
  }
  for (auto current : order | std::views::reverse) {
    const auto& node = _nodes[current];
    RouteWindowCache result{.revision = node.timing_revision, .window = {}, .skew = 0.0};
    for (auto child : node.driverData().children) {
      if (_nodes[child].localWindow().endpoints == 0U) {
        continue;
      }
      const auto& branch = _route_windows[child];
      result.skew = std::max(result.skew, branch.skew);
      mergeIndependentWindow(result.window, branch.window, _nodes[child].signal.arrival, result.skew);
    }
    addRouteDelay(current, result.window);
    if (node.endpoint) {
      TimingValues v{};
      v.fill(node.virtual_delay_ns);
      mergeIndependentWindow(result.window, {.min = v, .max = v, .valid = node.signal.valid, .endpoints = 1U}, {}, result.skew);
    }
    result.window.valid &= node.signal.valid;
    _route_windows[current] = result;
  }
  return _route_windows[id];
}

auto ClockTreeModel::independentRouteSkew() const -> double
{
  double skew = window().skew();
  if (_environment->routing == nullptr || !_environment->routing->hasSpatialCoupling()) {
    return skew;
  }
  TimingWindow forest;
  for (const auto id : _active_roots) {
    const auto& branch = independentSubtree(id);
    skew = std::max(skew, branch.skew);
    mergeIndependentWindow(forest, branch.window, _nodes[id].signal.arrival, skew);
  }
  return skew;
}

auto ClockTreeModel::stageCouplingDelay(NodeId id) const -> TimingValues
{
  const auto& stage = _nodes[id];
  if (!stage.generated || !stage.driver() || stage.driverData().timing_cap_pf <= stage.driverData().cap_pf) {
    return {};
  }
  auto& cached = _coupling_exposure[id];
  if (cached.revision != stage.timing_revision) {
    const auto response = stage.driverData().cell != nullptr ? couplingResponse(id, *stage.driverData().cell) : std::nullopt;
    cached.revision = stage.timing_revision;
    if (response) {
      cached.delay = response->delay_by_state_ns;
    } else {
      cached.delay.fill(std::numeric_limits<double>::infinity());
    }
  }
  return cached.delay;
}

auto ClockTreeModel::coupledSubtree(NodeId id, const CoupledArrival& arrival, bool spatial) const -> TimingWindow
{
  const auto& node = _nodes[id];
  auto& cached = _coupled_windows[id];
  // Keep the incoming prefix in the cache key so sums retain the original
  // root-to-leaf operation order, including across trial rollback.
  if (cached.revision == node.timing_revision && cached.arrival == arrival) {
    return cached.window;
  }
  TimingWindow result;
  if (node.endpoint) {
    auto shifted = arrival.values;
    if (node.virtual_delay_ns != 0.0) {
      for (auto& t : shifted) {
        t += node.virtual_delay_ns;
      }
    }
    result = {.min = shifted, .max = shifted, .valid = arrival.valid, .endpoints = 1U};
    if (spatial) {
      for (std::size_t state = 2U; state < shifted.size(); ++state) {
        result.max[state] += arrival.route_delay[state];
      }
    }
  }
  const auto exposure = spatial ? TimingValues{} : stageCouplingDelay(id);
  const auto route_delay = spatial ? stageRouteDelay(id) : TimingValues{};
  // The full window reduction combines siblings in reverse insertion order.
  for (const auto child : node.driverData().children | std::views::reverse) {
    const auto& receiver = _nodes[child];
    if (receiver.localWindow().endpoints == 0U) {
      continue;
    }
    CoupledArrival next{.values = {}, .route_delay = {}, .valid = arrival.valid & receiver.signal.valid};
    for (std::size_t state = 0U; state < next.values.size(); ++state) {
      next.values[state] = arrival.values[state] + receiver.signal.arrival[state] + exposure[state];
      next.route_delay[state] = arrival.route_delay[state] + route_delay[state];
    }
    result.include(coupledSubtree(child, next, spatial), {});
  }
  cached = {.revision = node.timing_revision, .arrival = arrival, .window = result};
  return result;
}

auto ClockTreeModel::coupledClockWindow() const -> TimingWindow
{
  const bool spatial = _environment->routing != nullptr && _environment->routing->hasSpatialCoupling();
  _coupled_windows.resize(_nodes.size());
  TimingWindow result;
  for (const auto id : _active_roots | std::views::reverse) {
    const auto& node = _nodes[id];
    if (node.localWindow().endpoints != 0U) {
      result.include(coupledSubtree(id, {node.signal.arrival, {}, node.signal.valid}, spatial), {});
    }
  }
  return result;
}

auto ClockTreeModel::paddingArrival(NodeId parent, NodeId child, const PaddingArrival& arrival, bool spatial) const -> PaddingArrival
{
  const auto exposure = stageCouplingDelay(parent);
  const auto route_delay = spatial ? stageRouteDelay(parent) : TimingValues{};
  const auto& receiver = _nodes[child];
  PaddingArrival next{.valid = arrival.valid & receiver.signal.valid};
  for (std::size_t state = 0U; state < next.values.size(); ++state) {
    next.values[state] = arrival.values[state] + receiver.signal.arrival[state] + (spatial ? 0.0 : exposure[state]);
    next.exposure[state] = arrival.exposure[state] + exposure[state] + route_delay[state];
    next.route_delay[state] = arrival.route_delay[state] + route_delay[state];
  }
  return next;
}

auto ClockTreeModel::paddingSubtree(NodeId id, const PaddingArrival& arrival, bool spatial) const -> const PaddingWindowCache&
{
  const auto& node = _nodes[id];
  auto& cached = _padding_windows[id];
  if (cached.revision == node.timing_revision && cached.arrival == arrival) {
    return cached;
  }
  PaddingWindowCache next{.revision = node.timing_revision, .arrival = arrival, .exposed = {}, .quiet = {}};
  if (node.endpoint) {
    auto shifted = arrival.values;
    if (node.virtual_delay_ns != 0.0) {
      for (auto& t : shifted) {
        t += node.virtual_delay_ns;
      }
    }
    next.exposed = {.min = shifted, .max = shifted, .valid = arrival.valid, .endpoints = 1U};
    if (spatial) {
      next.quiet = next.exposed;
      for (std::size_t state = 2U; state < shifted.size(); ++state) {
        next.exposed.max[state] += arrival.route_delay[state];
        if (std::isfinite(arrival.exposure[state])) {
          next.quiet.max[state] = next.exposed.max[state] - arrival.exposure[state];
          next.quiet.min[state] = next.quiet.max[state];
        } else {
          next.quiet.valid &= ~(1U << state);
        }
      }
    }
  }
  for (const auto child : node.driverData().children | std::views::reverse) {
    if (_nodes[child].localWindow().endpoints != 0U) {
      const auto& windows = paddingSubtree(child, paddingArrival(id, child, arrival, spatial), spatial);
      next.exposed.include(windows.exposed, {});
      if (spatial) {
        next.quiet.include(windows.quiet, {});
      }
    }
  }
  return cached = next;
}

auto ClockTreeModel::coupledPaddingWindows(std::span<const NodeId> ids, std::vector<TimingWindow>& limits) const -> std::vector<TimingWindow>
{
  const bool spatial = _environment->routing != nullptr && _environment->routing->hasSpatialCoupling();
  _padding_windows.resize(_nodes.size());
  if (spatial) {
    limits.resize(_nodes.size());
  }
  const auto rootArrival = [&](NodeId id) { return PaddingArrival{.values = _nodes[id].signal.arrival, .valid = _nodes[id].signal.valid}; };
  std::vector<TimingWindow> result;
  result.reserve(ids.size());
  std::vector<NodeId> ancestry;
  for (const auto id : ids) {
    ancestry.clear();
    for (auto cursor = id; cursor != kNoNode; cursor = _nodes[cursor].parent) {
      ancestry.push_back(cursor);
    }
    auto parent = ancestry.back();
    auto arrival = rootArrival(parent);
    TimingWindow limit;
    if (spatial) {
      for (const auto other_root : _active_roots) {
        if (other_root != parent && _nodes[other_root].localWindow().endpoints != 0U) {
          limit.include(paddingSubtree(other_root, rootArrival(other_root), spatial).quiet, {});
        }
      }
    }
    for (const auto child : ancestry | std::views::reverse | std::views::drop(1U)) {
      const auto next = paddingArrival(parent, child, arrival, spatial);
      if (spatial) {
        if (_nodes[parent].endpoint) {
          auto shifted = arrival.values;
          if (_nodes[parent].virtual_delay_ns != 0.0) {
            for (auto& t : shifted) {
              t += _nodes[parent].virtual_delay_ns;
            }
          }
          limit.include({.min = shifted, .max = shifted, .valid = arrival.valid, .endpoints = 1U}, arrival.route_delay);
        }
        for (const auto sibling : _nodes[parent].driverData().children) {
          if (sibling != child && _nodes[sibling].localWindow().endpoints != 0U) {
            limit.include(paddingSubtree(sibling, paddingArrival(parent, sibling, arrival, spatial), spatial).quiet, next.exposure);
          }
        }
      }
      parent = child;
      arrival = next;
    }
    if (spatial) {
      limits[id] = limit;
    }
    result.push_back(_nodes[id].localWindow().endpoints == 0U ? TimingWindow{} : paddingSubtree(id, arrival, spatial).exposed);
  }
  return result;
}

auto ClockTreeModel::coupledTimingWindows() const -> const CoupledTimingWindows&
{
  // An observer can query a speculative tree before the edit count
  // changes. Dirty timing revisions propagate to every affected root.
  const auto revision = [&](NodeId id) { return std::pair{id, _nodes[id].timing_revision}; };
  if (!_coupled_snapshot || _coupled_snapshot->edits != edits() || !std::ranges::equal(_active_roots, _coupled_snapshot->roots, {}, revision)) {
    auto next = std::make_shared<CoupledSnapshot>();
    next->edits = edits();
    for (auto root : _active_roots) {
      next->roots.push_back(revision(root));
    }
    next->windows = buildCoupledTimingWindows();
    _coupled_snapshot = std::move(next);
  }
  return _coupled_snapshot->windows;
}

auto ClockTreeModel::buildCoupledTimingWindows() const -> CoupledTimingWindows
{
  struct Arrival
  {
    TimingValues values;
    TimingValues exposure;
    TimingValues route_delay;
    unsigned valid;
  };
  const bool spatial = _environment->routing != nullptr && _environment->routing->hasSpatialCoupling();
  CoupledTimingWindows result{.clock = {}, .branch_windows = std::vector<TimingWindow>(_nodes.size()), .padding_limits = {}};
  std::vector<TimingWindow> nominal(spatial ? _nodes.size() : 0U);
  std::vector<Arrival> arrivals(_nodes.size());
  std::vector<NodeId> order;
  order.reserve(_nodes.size());
  for (const auto id : _active_roots) {
    const auto& node = _nodes[id];
    if (node.localWindow().endpoints != 0U) {
      arrivals[id] = {node.signal.arrival, {}, {}, node.signal.valid};
      order.push_back(id);
    }
  }
  // Spatial late arrivals already include the modeled opposing-switch delay.
  // Add the route reserve only to the late bound. Remove both exposures when
  // pricing an independent reference leg.
  for (std::size_t index = 0; index < order.size(); ++index) {
    const auto id = order[index];
    const auto& node = _nodes[id];
    const auto& arrival = arrivals[id];
    if (node.endpoint) {
      result.branch_windows[id] = {.min = arrival.values, .max = arrival.values, .valid = arrival.valid, .endpoints = 1U};
      if (spatial) {
        auto& exposed = result.branch_windows[id];
        auto& quiet = nominal[id];
        quiet = exposed;
        for (std::size_t state = 2U; state < arrival.values.size(); ++state) {
          exposed.max[state] += arrival.route_delay[state];
          if (std::isfinite(arrival.exposure[state])) {
            quiet.max[state] = exposed.max[state] - arrival.exposure[state];
            quiet.min[state] = quiet.max[state];
          } else {
            quiet.valid &= ~(1U << state);
          }
        }
      }
    }
    const auto exposure = stageCouplingDelay(id);
    const auto route_delay = spatial ? stageRouteDelay(id) : TimingValues{};
    for (const auto child : node.driverData().children) {
      const auto& receiver = _nodes[child];
      if (receiver.localWindow().endpoints == 0U) {
        continue;
      }
      auto& next = arrivals[child];
      next.valid = arrival.valid & receiver.signal.valid;
      for (std::size_t state = 0U; state < next.values.size(); ++state) {
        next.values[state] = arrival.values[state] + receiver.signal.arrival[state] + (spatial ? 0.0 : exposure[state]);
        next.exposure[state] = arrival.exposure[state] + exposure[state] + route_delay[state];
        next.route_delay[state] = arrival.route_delay[state] + route_delay[state];
      }
      order.push_back(child);
    }
  }
  for (const auto id : order | std::views::reverse) {
    const auto parent = _nodes[id].parent;
    auto& window = parent == kNoNode ? result.clock : result.branch_windows[parent];
    window.include(result.branch_windows[id], {});
    if (spatial && parent != kNoNode) {
      nominal[parent].include(nominal[id], {});
    }
  }
  if (!spatial) {
    return result;
  }

  result.padding_limits.resize(_nodes.size());
  // Compare against the latest competing endpoint. Both legs see the same
  // shared prefix, so common-path exposure cancels before the fork.
  for (const auto id : order) {
    const auto parent = _nodes[id].parent;
    auto& limit = result.padding_limits[id];
    if (parent == kNoNode) {
      for (const auto other_root : order | std::views::take_while([&](NodeId root_id) -> bool { return _nodes[root_id].parent == kNoNode; })) {
        if (other_root != id) {
          limit.include(nominal[other_root], {});
        }
      }
      continue;
    }
    limit = result.padding_limits[parent];
    if (_nodes[parent].endpoint) {
      const auto& anchor = arrivals[parent];
      limit.include({.min = anchor.values, .max = anchor.values, .valid = anchor.valid, .endpoints = 1U}, anchor.route_delay);
    }
    for (const auto sibling : _nodes[parent].driverData().children) {
      if (sibling != id) {
        limit.include(nominal[sibling], arrivals[id].exposure);
      }
    }
  }
  return result;
}

auto ClockTreeModel::wireDominates(NodeId id, double cap_pf) const -> bool
{
  const auto& children = _nodes[id].driverData().children;
  const double pin_cap
      = std::accumulate(children.begin(), children.end(), 0.0, [&](double cap, NodeId child) -> double { return cap + _nodes[child].inputData().pin_cap_pf; });
  return cap_pf - pin_cap > pin_cap;
}

auto ClockTreeModel::masterTiming(const Branch& branch) const -> const MasterTiming*
{
  if (branch.driverData().cell == nullptr || _environment->timing == nullptr) {
    return nullptr;
  }
  const auto& masters = _environment->timing->masters();
  const auto found
      = std::ranges::find_if(masters, [&](const auto& master) -> bool { return master.driver.liberty.cell_master == branch.driverData().cell->cell_master; });
  return found == masters.end() ? nullptr : &*found;
}

auto ClockTreeModel::stageSlewLimit(NodeId id) const -> double
{
  const auto* master = masterTiming(_nodes[id]);
  return master == nullptr ? _environment->robust_slew_limit_ns : master->slewLimitNs(DrivesOnlyTerminals(_nodes[id], _nodes));
}

auto ClockTreeModel::loadedSlewLimit(double late_slack_ns) const -> double
{
  // Near the late frontier, retain nominal transition margin on wire-dominated nets.
  return std::min(_environment->robust_slew_limit_ns, _environment->nominal_slew_ns + std::max(0.0, late_slack_ns));
}

auto ClockTreeModel::utilization(NodeId id, bool include_robust_slew) const -> double
{
  const auto& node = _nodes[id];
  if (node.driverData().cap_limit_pf <= 0.0 || !node.hasOutputLimit() || node.driverData().fanout_limit == 0U) {
    return 0.0;
  }
  const bool spatial = _environment->routing != nullptr && _environment->routing->hasSpatialCoupling();
  const double load_cap = spatial ? std::max(node.driverData().cap_pf, node.driverData().timing_cap_pf) : node.driverData().cap_pf;
  double ratio = std::max(load_cap, node.driverData().full_track_trunk_load_pf) / node.driverData().cap_limit_pf;
  for (std::size_t edge = 0U; edge < node.driverData().output_slew.values.size(); ++edge) {
    const double limit_ns = node.outputLimitNs((edge & 1U) != 0U);
    if (hasState(node.driverData().output_slew.valid, edge) && limit_ns > 0.0) {
      ratio = std::max(ratio, node.driverData().output_slew.values[edge] / limit_ns);
    }
  }
  if (include_robust_slew) {
    const double slew = lateOutputSlew(id);
    const double limit = stageSlewLimit(id);
    if (slew > 0.0) {
      ratio = std::max(ratio, limit > 0.0 ? slew / limit : std::numeric_limits<double>::infinity());
    }
  }
  if (node.driverData().children.size() > node.driverData().fanout_limit) {
    ratio = std::max(ratio, static_cast<double>(node.driverData().children.size()) / static_cast<double>(node.driverData().fanout_limit));
  }
  for (const auto child : node.driverData().children) {
    const auto& pin = _nodes[child];
    if (!pin.hasInputLimit()) {
      continue;
    }
    const auto electrical = pin.signal.electricalSlew();
    for (std::size_t edge = 0U; edge < electrical.values.size(); ++edge) {
      const double limit_ns = pin.inputLimitNs((edge & 1U) != 0U);
      if (hasState(electrical.valid, edge) && limit_ns > 0.0) {
        ratio = std::max(ratio, electrical.values[edge] / limit_ns);
      }
    }
  }
  return ratio;
}

auto ClockTreeModel::leaf(NodeId id) const -> bool
{
  return std::ranges::any_of(_nodes[id].driverData().children, [&](NodeId child) -> bool { return _nodes[child].endpoint && !_nodes[child].driver(); });
}

auto ClockTreeModel::stageIds() const -> std::vector<NodeId>
{
  std::vector<NodeId> stages;
  for (NodeId id = 0; id < _nodes.size(); ++id) {
    if (_nodes[id].active && _nodes[id].driver()) {
      stages.push_back(id);
    }
  }
  return stages;
}

auto ClockTreeModel::newInputPhase(NodeId id) const -> std::array<bool, 4>
{
  auto phase = _nodes[id].signal.falling;
  if (_nodes[id].driverData().cell != nullptr && _nodes[id].driverData().cell->timing_arc.negative_unate) {
    for (auto& falling : phase) {
      falling = !falling;
    }
  }
  return phase;
}

auto ClockTreeModel::price(NodeId id, SizingCache* cache) const -> std::shared_ptr<const NetTiming>
{
  return price(id, (*_net_prices)[id], cache);
}

auto ClockTreeModel::price(NodeId id, NetPrices& prices, SizingCache* cache) const -> std::shared_ptr<const NetTiming>
{
  const auto& driver = _nodes[id];
  const auto load_kind = [](const Branch& load) -> LoadKind {
    if (load.macro) {
      return LoadKind::kSinkMacro;
    }
    return load.endpoint && !load.driver() ? LoadKind::kSinkFF : load.generated ? LoadKind::kBuiltBuffer : LoadKind::kExistingClockBranch;
  };
  const auto receiver_cell = [](const Branch& load) -> const FastStaLibertyCell* {
    return load.inputData().receiver_cell != nullptr ? load.inputData().receiver_cell : load.driverData().cell;
  };
  // Compare the live branches directly. Cache hits need no temporary load
  // roster, and placement/layer mutations invalidate the same keys as misses.
  const auto matches_loads = [&](const std::vector<ClockLoad>& cached, bool compare_receivers) -> bool {
    return std::ranges::equal(cached, driver.driverData().children, [&](const ClockLoad& old, NodeId child) -> bool {
      const auto& load = _nodes[child];
      return old.kind == load_kind(load) && old.access_geom.point == load.input && old.access_geom.pin_layers == load.inputData().input_layers.value()
             && old.pin_cap_pf == load.inputData().pin_cap_pf && (!compare_receivers || old.receiver_cell == receiver_cell(load));
    });
  };
  if (cache != nullptr) {
    ++cache->price_queries;
  }
  auto& waveforms = prices.waveforms;
  for (auto& entry : waveforms) {
    // Stage response stores relative delays. The upstream arrival increment
    // does not affect its electrical waveform or the extracted RC.
    if (entry && entry->cell == driver.driverData().cell && entry->signal.slew == driver.signal.slew && entry->signal.falling == driver.signal.falling
        && entry->signal.valid == driver.signal.valid && entry->signal.worst_slew == driver.signal.worst_slew && entry->output == driver.driverData().output
        && entry->output_layers == driver.driverData().output_layers.value() && matches_loads(entry->loads, true)) {
      if (cache != nullptr) {
        ++cache->price_hits;
      }
      auto timing = entry->timing;
      if (&entry != &waveforms.front()) {
        std::swap(entry, waveforms.front());
      }
      return timing;
    }
  }
  std::vector<ClockLoad> loads;
  loads.reserve(driver.driverData().children.size());
  double pin_cap_pf = 0.0;
  double longest_span_dbu = 0.0;
  for (const auto child : driver.driverData().children) {
    const auto& load = _nodes[child];
    pin_cap_pf += load.inputData().pin_cap_pf;
    longest_span_dbu = std::max(longest_span_dbu, ManhattanDbu(driver.driverData().output, load.input));
    loads.push_back({.kind = load_kind(load),
                     .access_geom = {.point = load.input, .pin_layers = load.inputData().input_layers.value()},
                     .pin_cap_pf = load.inputData().pin_cap_pf,
                     .receiver_cell = receiver_cell(load)});
  }
  const bool detailed_trunk = RequiresDetailedTrunkCap(driver, _nodes);
  const auto* operating_master = driver.generated && _environment->timing && _environment->timing->reservesAccess() ? masterTiming(driver) : nullptr;
  const bool operating = operating_master && operating_master->reservesAccess();
  const bool check_waveform = operating
                              || (detailed_trunk && driver.driverData().cell && driver.hasOutputLimit()
                                  && (_environment->checkpoint == Checkpoint::kDelayReduction || _environment->checkpoint == Checkpoint::kPowerAreaRecovery
                                      || (_environment->checkpoint == Checkpoint::kElectricalClosure && _environment->independent_routes
                                          && _environment->routing->hasTrackPromotion())));
  const auto& route_price = [&]() -> const RoutePrice& {
    // This geometry and RC calculation does not depend on the input
    // waveform. The timing evaluation below still prices each waveform.
    auto& routes = prices.routes;
    for (auto& entry : routes) {
      if (entry && entry->output == driver.driverData().output && entry->output_layers == driver.driverData().output_layers.value()
          && matches_loads(entry->loads, false)) {
        if (cache != nullptr) {
          ++cache->route_hits;
        }
        if (&entry != &routes.front()) {
          std::swap(entry, routes.front());
        }
        return routes.front().value().price;
      }
    }
    const auto route_started = cache == nullptr ? std::chrono::steady_clock::time_point{} : std::chrono::steady_clock::now();
    FastStaPiModel pi;
    auto parasitics
        = _environment->routing->measure(driver.driverData().output, loads, driver.driverData().output_layers.value(), check_waveform ? &pi : nullptr);
    const auto detours = parasitics ? _environment->routing->pinAccessDetours(driver.driverData().output, loads, PinAccessLoads::kAll) : 0U;
    if (cache != nullptr) {
      cache->route_time += std::chrono::steady_clock::now() - route_started;
    }
    routes.back() = std::move(routes.front());
    return routes.front()
        .emplace(CachedRoute{driver.driverData().output, driver.driverData().output_layers.value(), loads, {std::move(parasitics), pi, detours}})
        .price;
  }();
  const auto& route = route_price.parasitics;
  if (!route) {
    return nullptr;
  }
  const double longest_span_um = longest_span_dbu / _environment->routing->rc().dbu_per_um;
  const double projected_load = ProjectedRouteLoad(driver, _nodes, *route, _environment->independent_routes);
  NetTiming result{.cap_pf = route->physical_load_pf,
                   .timing_cap_pf = route->timing_load_pf,
                   .full_track_load_pf = route->fullTrackLoadPf(),
                   .exposed_trunk_load_pf = route->projectedTrunkLoadPf(pin_cap_pf, longest_span_um, 0.0),
                   .projected_load_pf = projected_load,
                   .full_track_wire_cap_pf = route->fullTrackLoadPf() - pin_cap_pf,
                   .route_load_reserve_pf = _environment->checkpoint == Checkpoint::kInitial
                                                ? route->remaining_coupling.physicalPf() + route->remaining_coupling.coplanar_pf
                                                : std::max(0.0, projected_load - route->timing_load_pf),
                   .wire_cap_pf = route->physical_load_pf - pin_cap_pf,
                   .wirelength_um = route->wirelength_um,
                   .pin_access_detours = route_price.pin_access_detours,
                   .output_slew = {},
                   .projected_output_slew = {},
                   .children = std::vector<Signal>(loads.size())};
  const auto phase = newInputPhase(id);
  const auto electrical = driver.signal.electricalSlew();
  for (std::size_t analysis = 0; analysis < 2; ++analysis) {
    const auto timing = priceDriver(driver.driverData().cell, driver.signal, electrical, route->timing_load_pf, analysis);
    if (!timing) {
      return nullptr;
    }
    for (std::size_t edge = 0; edge < 2; ++edge) {
      const auto bin = 2U * analysis + edge;
      if (hasState(timing->output_valid, bin)) {
        result.output_slew.include(bin, timing->electrical.worst_slew_ns[edge]);
      }
    }
    for (std::size_t k = 0; k < loads.size(); ++k) {
      const auto* receiver = loads[k].receiver_cell;
      const auto child = icts::StageTimingModel::evaluateChild(timing->electrical, route->elmore_ns[k], receiver);
      for (std::size_t edge = 0; edge < 2; ++edge) {
        const auto state = 2U * analysis + edge;
        if (hasState(timing->output_valid, state)) {
          result.children[k].worst_slew.include(state, child.worst_slew_ns[edge]);
        }
        if (!hasState(driver.signal.valid, state)) {
          continue;
        }
        const auto local = phase[state] ? 1U : 0U;
        const auto& nominal_timing = timing->nominal[edge];
        if (nominal_timing) {
          const auto transition = local == 0U ? FastStaTransition::kRise : FastStaTransition::kFall;
          const auto nominal = FastStaDmpCeff::calcInputPortDelaySlew(nominal_timing->slew_ns[local], route->elmore_ns[k], transition, receiver);
          result.children[k].arrival[state] = nominal_timing->delay_ns[local] + nominal.wire_delay_ns;
          result.children[k].slew[state] = nominal.load_slew_ns;
        } else {
          result.children[k].arrival[state] = child.delay_ns[local];
          result.children[k].slew[state] = child.slew_ns[local];
        }
      }
    }
  }
  if (detailed_trunk && result.projected_load_pf > route->timing_load_pf && _environment->checkpoint != Checkpoint::kInitial) {
    const auto projected = DetailedOutputSlew(driver, route->timing_load_pf, result.projected_load_pf, result.output_slew);
    if (!projected) {
      return nullptr;
    }
    result.projected_output_slew = *projected;
    // A resize or a new route can change the distributed waveform even
    // at equal lumped capacitance. Use the same Pi response as the site
    // certificate, separately from the checkpoint-anchored Liberty delta.
    if (check_waveform) {
      for (const auto mode : {FastStaAnalysisKind::kEarly, FastStaAnalysisKind::kLate}) {
        const auto base = mode == FastStaAnalysisKind::kEarly ? 0U : 2U;
        const EdgeValues input{electrical.values[base], electrical.values[base + 1U]};
        const auto response
            = StageTimingModel::projectedDriverSlew(*driver.driverData().cell, input, route_price.pi, route->timing_load_pf, projected_load, mode);
        if (!response) {
          return nullptr;
        }
        for (std::size_t edge = 0U; edge < response->size(); ++edge) {
          if (hasState(projected->valid, base + edge)) {
            result.distributed_projected_slew.include(base + edge, (*response)[edge]);
          }
        }
      }
    }
  }
  // The operating scenario must not alter FastSTA capacitances or
  // native/projected DRV counters. Price it on the same distributed Pi.
  if (operating) {
    result.operating_load_pf = operating_master->operatingLoadPf(*route, projected_load, DrivesOnlyTerminals(driver, _nodes) ? loads.size() : 0U);
    const EdgeValues input{electrical.values[2], electrical.values[3]};
    const auto wave = StageTimingModel::projectedDriverSlew(*driver.driverData().cell, input, route_price.pi, route->timing_load_pf, result.operating_load_pf,
                                                            FastStaAnalysisKind::kLate);
    if (!wave)
      return nullptr;
    result.operating_slew_ns = std::max((*wave)[0], (*wave)[1]);
  }
  for (auto& child : result.children) {
    child.falling = phase;
    child.valid = driver.signal.valid;
  }
  waveforms.back() = std::move(waveforms.front());
  auto timing = std::make_shared<const NetTiming>(std::move(result));
  waveforms.front()
      = CachedNet{driver.driverData().cell, driver.signal, driver.driverData().output, driver.driverData().output_layers.value(), std::move(loads), timing};
  return timing;
}

auto ClockTreeModel::occupied() const -> const LocalLegalization::OccupiedRows&
{
  if (!_occupied) {
    auto& rows = _occupied.emplace();
    for (NodeId id = 0; id < _nodes.size(); ++id) {
      const auto& branch = _nodes[id];
      if (branch.active && branch.generated && branch.driverData().placement) {
        rows.insert(id, *branch.driverData().placement);
      }
    }
  }
  return *_occupied;
}

auto ClockTreeModel::generatedOverlaps(NodeId excluded, const LocalLegalization::CellPlacement& pose) const -> std::size_t
{
  return occupied().overlaps(pose, std::span(&excluded, 1U));
}

auto ClockTreeModel::placeEdit(LocalLegalization::CellProblem problem, std::span<const NodeId> moving) const -> LocalLegalization::CellOutput
{
  if (_environment->row_repair) {
    return _environment->row_repair->plan(occupied(), std::move(problem), moving);
  }
  return occupied().plan(std::move(problem), moving);
}

auto ClockTreeModel::pose(const icts::DriverMaster& master, const Point<int>& output, std::optional<CellOrientation> orientation,
                          std::span<const NodeId> moving) const -> std::optional<LocalLegalization::CellPlacement>
{
  const auto placed = placeEdit(
      {
          .environment = {},
          .cells = {{.name = master.liberty.cell_master, .desired_output = output, .geometry = master.geometry, .required_orientation = orientation}},
          .prepared_environment = _environment->placement,
          .additional_reserved_rects = {},
      },
      moving);
  return placed.success && !placed.placements.empty() ? std::optional{placed.placements.front()} : std::nullopt;
}

auto ClockTreeModel::canReconnect(NodeId child, NodeId parent) const -> bool
{
  const auto& load = _nodes[child];
  if (!load.reconnect || load.signal.valid == 0U || !_nodes[parent].edit_net || newInputPhase(parent) != load.signal.falling) {
    return false;
  }
  // Equal edge polarity does not make the upstream clock interchangeable
  // with a gated or muxed clock. Keep loads on their original side.
  const auto clock_boundary = [&](NodeId driver) -> NodeId {
    for (auto id = driver; id != kNoNode; id = _nodes[id].parent) {
      if (_nodes[id].mux_output || _nodes[id].clock_gate) {
        return id;
      }
    }
    return kNoNode;
  };
  return load.parent == parent || clock_boundary(load.parent) == clock_boundary(parent);
}

auto ClockTreeModel::balancingAncestors(NodeId id) const -> std::size_t
{
  std::size_t stages = 0U;
  for (auto node = id; node != kNoNode; node = _nodes[node].parent) {
    stages += static_cast<std::size_t>(_nodes[node].balancing);
  }
  return stages;
}

}  // namespace icts::optimization
