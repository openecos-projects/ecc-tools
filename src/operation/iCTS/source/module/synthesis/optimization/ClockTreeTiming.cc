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
#include <algorithm>
#include <cmath>
#include <numeric>
#include <ranges>
#include <utility>

#include "ClockTreeModel.hh"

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
  valid |= other.valid;
  endpoints += other.endpoints;
  leaf_stages += other.leaf_stages;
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
  for (NodeId id = 0; id < _nodes.size(); ++id) {
    auto& node = _nodes[id];
    if (node.parent == kNoNode) {
      order.push_back(id);
    }
    if (node.generated && node.cell != nullptr) {
      _area += node.cell->area_um2;
    }
    const bool spatial_driver = node.generated && environment.routing != nullptr && environment.routing->hasSpatialCoupling();
    if (node.active && node.driver() && (node.timing_cap_pf <= 0.0 || spatial_driver)) {
      const auto timing = price(id);
      if (node.timing_cap_pf <= 0.0) {
        const double coupled_delta = timing ? std::max(0.0, timing->timing_cap_pf - timing->cap_pf) : 0.0;
        node.timing_cap_pf = timing && timing->timing_cap_pf > 0.0 ? std::max(timing->timing_cap_pf, node.cap_pf + coupled_delta) : node.cap_pf;
      }
      if (spatial_driver && timing) {
        node.route_load_reserve_pf = timing->route_load_reserve_pf;
        if (std::ranges::any_of(node.children, [&](auto child) -> bool { return _nodes[child].generated; })) {
          node.full_track_trunk_load_pf = timing->full_track_load_pf;
        }
      }
    }
  }
  for (std::size_t index = 0; index < order.size(); ++index) {
    const auto& children = _nodes[order[index]].children;
    order.insert(order.end(), children.begin(), children.end());
  }
  for (const auto id : order | std::views::reverse) {
    _nodes[id].window = recalculate(id);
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
    result = {.valid = node.signal.valid, .endpoints = 1U};
  }
  for (const auto child : node.children) {
    const auto& receiver = _nodes[child];
    auto downstream = receiver.window;
    downstream.valid &= receiver.signal.valid;
    result.include(downstream, receiver.signal.arrival);
  }
  result.leaf_stages += static_cast<std::size_t>(node.generated && leaf(id));
  return result;
}

auto ClockTreeModel::indexRoot(NodeId id, bool add) -> void
{
  const auto& branch = _nodes[id];
  const auto mask = branch.window.valid & branch.signal.valid;
  for (std::size_t state = 0; state < 4; ++state) {
    if (!hasState(mask, state)) {
      continue;
    }
    const double low = branch.window.min[state] + branch.signal.arrival[state];
    const double high = branch.window.max[state] + branch.signal.arrival[state];
    if (add) {
      _minima[state].insert(low);
      _maxima[state].insert(high);
    } else {
      _minima[state].erase(_minima[state].find(low));
      _maxima[state].erase(_maxima[state].find(high));
    }
  }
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
  return result;
}

auto ClockTreeModel::window(NodeId id) const -> TimingWindow
{
  auto result = _nodes[id].window;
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
  for (std::size_t edge = 2U; edge < node.output_slew.values.size(); ++edge) {
    if (hasState(node.output_slew.valid, edge)) {
      slew = std::max(slew, node.output_slew.values[edge]);
    }
  }
  return slew;
}

auto ClockTreeModel::couplingResponse(NodeId id, const FastStaLibertyCell& cell) const -> std::optional<CouplingResponse>
{
  return loadResponse(id, cell, _nodes[id].cap_pf, _nodes[id].timing_cap_pf);
}

auto ClockTreeModel::routeLoadResponse(NodeId id, const FastStaLibertyCell& cell) const -> std::optional<CouplingResponse>
{
  const auto& stage = _nodes[id];
  if (_environment->routing != nullptr && _environment->routing->hasSpatialCoupling()) {
    // The measured late load already includes the modeled neighbors. Only the
    // remaining possible load can add delay on an independently routed branch.
    return loadResponse(id, cell, stage.timing_cap_pf, stage.timing_cap_pf + stage.route_load_reserve_pf);
  }
  return couplingResponse(id, cell);
}

auto ClockTreeModel::loadResponse(NodeId id, const FastStaLibertyCell& cell, double from_pf, double to_pf) const -> std::optional<CouplingResponse>
{
  const auto& stage = _nodes[id];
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
      const double delay = (nominal_coupled ? *nominal_coupled : coupled->electrical).delay_ns[edge]
                           - (nominal_physical ? *nominal_physical : physical->electrical).delay_ns[edge];
      response.delay_by_state_ns[state] = delay;
      response.delay_penalty_ns = std::max(response.delay_penalty_ns, delay);
    }
  }
  return response;
}

auto ClockTreeModel::addRouteDelay(NodeId id, TimingWindow& timing) const -> void
{
  const auto& node = _nodes[id];
  if (node.generated && node.cell != nullptr && timing.valid != 0U && node.route_load_reserve_pf > 0.0) {
    if (const auto response = routeLoadResponse(id, *node.cell)) {
      for (std::size_t edge = 2; edge < timing.max.size(); ++edge) {
        timing.max[edge] += std::max(0.0, response->delay_by_state_ns[edge]);
      }
    }
  }
}

auto ClockTreeModel::exposedLateWindow(NodeId id) const -> TimingWindow
{
  auto result = window(id);
  addRouteDelay(id, result);
  return result;
}

auto ClockTreeModel::independentRouteSkew() const -> double
{
  double skew = window().skew();
  if (_environment->routing == nullptr || !_environment->routing->hasSpatialCoupling()) {
    return skew;
  }
  std::vector<NodeId> order;
  for (NodeId id = 0; id < _nodes.size(); ++id) {
    if (_nodes[id].active && _nodes[id].parent == kNoNode) {
      order.push_back(id);
    }
  }
  const auto roots = order.size();
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto& children = _nodes[order[i]].children;
    order.insert(order.end(), children.begin(), children.end());
  }
  // Only loads after a fork can separate the arrivals of its sinks. Keep the
  // common driver's delay out of that comparison and carry it to ancestors.
  const auto merge = [&](TimingWindow& aggregate, const TimingWindow& branch, const TimingValues& offset) -> void {
    for (std::size_t edge = 2; edge < offset.size(); ++edge) {
      if (hasState(aggregate.valid & branch.valid, edge)) {
        skew = std::max({skew, branch.max[edge] + offset[edge] - aggregate.min[edge], aggregate.max[edge] - branch.min[edge] - offset[edge]});
      }
    }
    aggregate.include(branch, offset);
  };
  std::vector<TimingWindow> bounds(_nodes.size());
  for (const auto id : order | std::views::reverse) {
    const auto& node = _nodes[id];
    auto& branch = bounds[id];
    for (const auto child : node.children) {
      merge(branch, bounds[child], _nodes[child].signal.arrival);
    }
    addRouteDelay(id, branch);
    if (node.endpoint) {
      merge(branch, {.valid = node.signal.valid, .endpoints = 1U}, {});
    }
    branch.valid &= node.signal.valid;
  }
  TimingWindow forest;
  for (const auto id : std::span<const NodeId>(order).first(roots)) {
    merge(forest, bounds[id], _nodes[id].signal.arrival);
  }
  return skew;
}

auto ClockTreeModel::stageCouplingDelay(NodeId id) const -> TimingValues
{
  const auto& stage = _nodes[id];
  if (!stage.generated || !stage.driver() || stage.timing_cap_pf <= stage.cap_pf) {
    return {};
  }
  const auto response = stage.cell != nullptr ? couplingResponse(id, *stage.cell) : std::nullopt;
  if (response) {
    return response->delay_by_state_ns;
  }
  TimingValues unknown{};
  unknown.fill(std::numeric_limits<double>::infinity());
  return unknown;
}

auto ClockTreeModel::coupledTimingWindows() const -> CoupledTimingWindows
{
  struct Arrival
  {
    TimingValues values;
    TimingValues exposure;
    unsigned valid;
  };
  const bool spatial = _environment->routing != nullptr && _environment->routing->hasSpatialCoupling();
  CoupledTimingWindows result{.clock = {}, .branch_windows = std::vector<TimingWindow>(_nodes.size()), .padding_limits = {}};
  std::vector<TimingWindow> nominal(spatial ? _nodes.size() : 0U);
  std::vector<Arrival> arrivals(_nodes.size());
  std::vector<NodeId> order;
  order.reserve(_nodes.size());
  for (NodeId id = 0; id < _nodes.size(); ++id) {
    const auto& node = _nodes[id];
    if (node.active && node.parent == kNoNode && node.window.endpoints != 0U) {
      arrivals[id] = {node.signal.arrival, {}, node.signal.valid};
      order.push_back(id);
    }
  }
  // Spatial late arrivals already include the opposing-switch increment.
  // Retain it on the candidate and remove it only on independent reference legs.
  for (std::size_t index = 0; index < order.size(); ++index) {
    const auto id = order[index];
    const auto& node = _nodes[id];
    const auto& arrival = arrivals[id];
    if (node.endpoint) {
      result.branch_windows[id] = {.min = arrival.values, .max = arrival.values, .valid = arrival.valid, .endpoints = 1U};
      if (spatial) {
        auto& quiet = nominal[id];
        quiet = result.branch_windows[id];
        for (std::size_t state = 2U; state < arrival.values.size(); ++state) {
          if (std::isfinite(arrival.exposure[state])) {
            quiet.min[state] -= arrival.exposure[state];
            quiet.max[state] -= arrival.exposure[state];
          } else {
            quiet.valid &= ~(1U << state);
          }
        }
      }
    }
    const auto exposure = stageCouplingDelay(id);
    for (const auto child : node.children) {
      const auto& receiver = _nodes[child];
      if (receiver.window.endpoints == 0U) {
        continue;
      }
      auto& next = arrivals[child];
      next.valid = arrival.valid & receiver.signal.valid;
      for (std::size_t state = 0U; state < next.values.size(); ++state) {
        next.values[state] = arrival.values[state] + receiver.signal.arrival[state] + (spatial ? 0.0 : exposure[state]);
        next.exposure[state] = arrival.exposure[state] + exposure[state];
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
      limit.include({.min = anchor.values, .max = anchor.values, .valid = anchor.valid, .endpoints = 1U}, {});
    }
    for (const auto sibling : _nodes[parent].children) {
      if (sibling != id) {
        limit.include(nominal[sibling], arrivals[id].exposure);
      }
    }
  }
  return result;
}

auto ClockTreeModel::wireDominates(NodeId id, double cap_pf) const -> bool
{
  const auto& children = _nodes[id].children;
  const double pin_cap
      = std::accumulate(children.begin(), children.end(), 0.0, [&](double cap, NodeId child) -> double { return cap + _nodes[child].pin_cap_pf; });
  return cap_pf - pin_cap > pin_cap;
}

auto ClockTreeModel::loadedSlewLimit(double late_slack_ns) const -> double
{
  // Near the late frontier, retain nominal transition margin on wire-dominated nets.
  return std::min(_environment->robust_slew_limit_ns, _environment->nominal_slew_ns + std::max(0.0, late_slack_ns));
}

auto ClockTreeModel::utilization(NodeId id, bool include_robust_slew) const -> double
{
  const auto& node = _nodes[id];
  if (node.cap_limit_pf <= 0.0 || !node.hasOutputLimit() || node.fanout_limit == 0U) {
    return 0.0;
  }
  const bool spatial = _environment->routing != nullptr && _environment->routing->hasSpatialCoupling();
  const double load_cap = spatial ? std::max(node.cap_pf, node.timing_cap_pf) : node.cap_pf;
  double ratio = load_cap / node.cap_limit_pf;
  for (std::size_t edge = 0U; edge < node.output_slew.values.size(); ++edge) {
    const double limit_ns = node.outputLimitNs((edge & 1U) != 0U);
    if (hasState(node.output_slew.valid, edge) && limit_ns > 0.0) {
      ratio = std::max(ratio, node.output_slew.values[edge] / limit_ns);
    }
  }
  if (include_robust_slew) {
    ratio = std::max(ratio, lateOutputSlew(id) / _environment->robust_slew_limit_ns);
  }
  if (node.children.size() > node.fanout_limit) {
    ratio = std::max(ratio, static_cast<double>(node.children.size()) / static_cast<double>(node.fanout_limit));
  }
  for (const auto child : node.children) {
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
  return std::ranges::any_of(_nodes[id].children, [&](NodeId child) -> bool { return _nodes[child].endpoint && !_nodes[child].driver(); });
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
  if (_nodes[id].cell != nullptr && _nodes[id].cell->timing_arc.negative_unate) {
    for (auto& falling : phase) {
      falling = !falling;
    }
  }
  return phase;
}

auto ClockTreeModel::price(NodeId id, SizingCache* cache) const -> std::optional<NetTiming>
{
  const auto& driver = _nodes[id];
  std::vector<icts::ClockLoad> loads;
  loads.reserve(driver.children.size());
  double pin_cap_pf = 0.0;
  for (const auto child : driver.children) {
    const auto& load = _nodes[child];
    pin_cap_pf += load.pin_cap_pf;
    auto kind = load.endpoint && !load.driver() ? icts::LoadKind::kSinkFF : icts::LoadKind::kBuiltBuffer;
    if (load.macro) {
      kind = icts::LoadKind::kSinkMacro;
    }
    loads.push_back({.kind = kind,
                     .access_geom = {.point = load.input, .pin_layers = load.input_layers},
                     .pin_cap_pf = load.pin_cap_pf,
                     .receiver_cell = load.receiver_cell != nullptr ? load.receiver_cell : load.cell});
  }
  auto* prices = cache == nullptr ? nullptr : &cache->nets[id];
  if (prices != nullptr) {
    const auto load_key = [](const icts::ClockLoad& load) -> decltype(auto) {
      return std::tie(load.kind, load.access_geom.point, load.access_geom.pin_layers, load.pin_cap_pf, load.receiver_cell);
    };
    for (auto& entry : *prices) {
      if (entry && entry->cell == driver.cell && entry->signal == driver.signal && entry->output == driver.output
          && entry->output_layers == driver.output_layers && std::ranges::equal(entry->loads, loads, std::ranges::equal_to{}, load_key, load_key)) {
        if (&entry != &prices->front()) {
          std::swap(entry, prices->front());
        }
        return prices->front()->timing;
      }
    }
  }
  const auto route = _environment->routing->measure(driver.output, loads, driver.output_layers);
  if (!route) {
    return std::nullopt;
  }
  NetTiming result{.cap_pf = route->physical_load_pf,
                   .timing_cap_pf = route->timing_load_pf,
                   .full_track_load_pf = route->fullTrackLoadPf(),
                   .route_load_reserve_pf = std::max(0.0, route->remaining_coupling.physicalPf() + route->remaining_coupling.coplanar_pf),
                   .wire_cap_pf = route->physical_load_pf - pin_cap_pf,
                   .wirelength_um = route->wirelength_um,
                   .pin_access_detours = _environment->routing->pinAccessDetours(driver.output, loads),
                   .output_slew = {},
                   .children = std::vector<Signal>(loads.size())};
  const auto phase = newInputPhase(id);
  const auto electrical = driver.signal.electricalSlew();
  for (std::size_t analysis = 0; analysis < 2; ++analysis) {
    const auto timing = priceDriver(driver.cell, driver.signal, electrical, route->timing_load_pf, analysis);
    if (!timing) {
      return std::nullopt;
    }
    for (std::size_t edge = 0; edge < 2; ++edge) {
      const auto bin = 2U * analysis + edge;
      if (hasState(timing->output_valid, bin)) {
        result.output_slew.include(bin, timing->electrical.worst_slew_ns[edge]);
      }
    }
    for (std::size_t k = 0; k < loads.size(); ++k) {
      const auto* receiver_cell = loads[k].receiver_cell;
      const auto child = icts::StageTimingModel::evaluateChild(timing->electrical, route->elmore_ns[k], receiver_cell);
      for (std::size_t edge = 0; edge < 2; ++edge) {
        const auto state = 2U * analysis + edge;
        if (hasState(timing->output_valid, state)) {
          result.children[k].worst_slew.include(state, child.worst_slew_ns[edge]);
        }
        if (!hasState(driver.signal.valid, state)) {
          continue;
        }
        const auto local = phase[state] ? 1U : 0U;
        const auto nominal = timing->nominal[edge] ? icts::StageTimingModel::evaluateChild(*timing->nominal[edge], route->elmore_ns[k], receiver_cell) : child;
        result.children[k].arrival[state] = nominal.delay_ns[local];
        result.children[k].slew[state] = nominal.slew_ns[local];
      }
    }
  }
  for (auto& child : result.children) {
    child.falling = phase;
    child.valid = driver.signal.valid;
  }
  if (prices != nullptr) {
    prices->back() = std::move(prices->front());
    prices->front() = CachedNet{driver.cell, driver.signal, driver.output, driver.output_layers, std::move(loads), result};
  }
  return result;
}

auto ClockTreeModel::pose(const icts::DriverMaster& master, const Point<int>& output, std::optional<CellOrientation> orientation) const
    -> std::optional<LocalLegalization::CellPlacement>
{
  const auto placed = LocalLegalization::planCellAnchors({
      .environment = {},
      .cells = {{.name = master.liberty.cell_master, .desired_output = output, .geometry = master.geometry, .required_orientation = orientation}},
      .prepared_environment = _environment->placement,
      .additional_reserved_rects = {},
  });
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
