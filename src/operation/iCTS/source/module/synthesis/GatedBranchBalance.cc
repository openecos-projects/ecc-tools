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
#include "synthesis/GatedBranchBalance.hh"

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "Logger.hh"
#include "data_manager/DataManager.hh"
#include "design/ClockLeafTiming.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "synthesis/realization/ClockTreeRealization.hh"
#include "synthesis/topology/layout/ClockLayoutBuilder.hh"

namespace icts {
namespace {
using Names = std::set<std::string>;

auto directSink(const Pin* pin) -> bool
{
  return pin && pin->get_inst() && pin->get_inst()->is_flipflop();
}

// Keep the original gate connection on its driver. Delay only the direct register loads.
auto insertStages(DataManager& dm, Design& design, ClockLayout& layout, const Names& branches, int stages) -> bool
{
  auto& clock = *design.get_clocks().front();
  int branch = 0;
  for (const auto& name : branches) {
    auto* parent = design.findNet(name);
    if (!parent || !parent->get_driver()) {
      return false;
    }
    const auto start = parent->get_driver()->get_location();
    std::vector<Pin*> direct;
    std::vector<Pin*> retained;
    for (auto* load : parent->get_loads()) {
      (directSink(load) ? direct : retained).push_back(load);
    }
    if (direct.empty() || retained.empty() || direct.size() > dm.getConfig().get_max_fanout() || start.get_x() < 0 || start.get_y() < 0) {
      return false;
    }
    ++branch;
    for (int i = 1; i <= stages; ++i) {
      const auto prefix = "cts_balance_" + std::to_string(branch) + "_" + std::to_string(i);
      const auto buffer = ClockTreeRealization::addRootBufferForSinkDomain(SinkDomainRootBufferSelectionInput{.design = &design,
                                                                                                              .clock = &clock,
                                                                                                              .wrapper = &dm.getWrapper(),
                                                                                                              .domain_prefix = prefix,
                                                                                                              .buffer_types = dm.getConfig().get_buffer_types(),
                                                                                                              .sinks = direct});
      if (!buffer.root_buffer || !buffer.root_input || !buffer.root_output) {
        return false;
      }
      const auto center = buffer.root_buffer->get_location();
      if (center.get_x() < 0 || center.get_y() < 0) {
        return false;
      }
      const double fraction = static_cast<double>(i) / (stages + 1);
      const Point<int> point(static_cast<int>(std::lerp(start.get_x(), center.get_x(), fraction)),
                             static_cast<int>(std::lerp(start.get_y(), center.get_y(), fraction)));
      buffer.root_buffer->set_location(point);
      buffer.root_input->set_location(point);
      buffer.root_output->set_location(point);
      retained.push_back(buffer.root_input);
      ClockTreeRealization::reconnectNet({.net = parent, .driver = parent->get_driver(), .loads = retained});
      retained.clear();
      auto* child = ClockTreeRealization::connectSinkDomainDownstreamNet(
          {.design = &design, .clock = &clock, .domain_prefix = prefix, .root_output = buffer.root_output, .sinks = direct});
      if (!child || !ClockLayoutBuilder::appendBalanceStage(layout, clock, 0, *parent, *buffer.root_buffer, *child)) {
        return false;
      }
      parent = child;
    }
  }
  return design.rebuildClockDAG();
}

auto sinkNames(const DataManager::ClockPreview& preview) -> Names
{
  Names names;
  for (const auto& sink : preview.arrivals) {
    names.insert(sink.sink_name);
  }
  return names;
}
}  // namespace

GatedBranchSearch::GatedBranchSearch(int limit, double initial, double target)
    : _upper(std::min(limit, 10) + 1), _lower_skew(initial), _best(initial), _target(target)
{
  if (limit < 1) {
    _depth = 0;
  }
}

auto GatedBranchSearch::observe(double skew, bool safe, bool overshot) -> bool
{
  // Do not buy another level of buffers for sub-picosecond extraction noise.
  constexpr double kMinGainNs = 0.001;
  const bool accept = safe && (skew <= _target || _best - skew >= kMinGainNs);
  if (accept) {
    _best = skew;
    if (skew <= _target) {
      _depth = 0;
      return true;
    }
  }
  if (!safe || overshot || _lower_skew - skew < kMinGainNs) {
    _upper = _depth;
    _depth = (_lower + _upper) / 2;
  } else {
    // An early midpoint may be worse than an accepted overshoot. It is still
    // a lower bound. Estimate incremental delay from two early measurements.
    const double gain = (_lower_skew - skew) / (_depth - _lower);
    _lower_skew = skew;
    _lower = _depth;
    if (_upper > _lower + 1) {
      const double estimate = std::ceil((skew - _target) / gain);
      _depth = _lower + static_cast<int>(std::clamp(estimate, 1.0, static_cast<double>(_upper - _lower - 1)));
    }
  }
  if (_depth <= _lower || _depth >= _upper) {
    _depth = 0;
  }
  return accept;
}

auto balanceGatedBranches(DataManager& dm, std::unique_ptr<Design>& design, ClockLayout& layout) -> void
{
  const auto clocks = design->get_clocks();
  if (clocks.size() != 1 || !clocks.front()) {
    return;
  }
  const auto& clock = *clocks.front();
  const auto gates = gateInputs(clock);
  Names branches;
  Names direct;
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.kind != ClockPropagationKind::kClockGate || !arc.input_pin || !arc.input_pin->get_net()) {
      continue;
    }
    const auto* net = arc.input_pin->get_net();
    if (design->protectsConnections(*net)) {
      continue;
    }
    for (const auto* pin : net->get_loads()) {
      if (directSink(pin)) {
        direct.insert(Design::getPinFullName(pin));
        branches.insert(net->get_name());
      }
    }
  }
  if (branches.empty()) {
    return;
  }
  const auto baseline = dm.previewClockTiming(*design, layout, clock);
  if (!baseline || !baseline->gating_checks) {
    return;
  }
  const auto names = sinkNames(*baseline);
  const auto leaves = measureLeafTiming(baseline->arrivals, gates);
  const double target = dm.getConfig().get_skew_bound();
  if (!std::isfinite(target) || target < 0 || leaves.skew() <= target || leaves.count <= direct.size() || names.size() != baseline->arrivals.size()
      || !std::ranges::includes(names, direct) || !std::ranges::includes(names, gates)) {
    return;
  }
  double latest_direct = leaves.earliest;
  double earliest_other = leaves.latest;
  for (const auto& sink : baseline->arrivals) {
    if (direct.contains(sink.sink_name)) {
      latest_direct = std::max(latest_direct, sink.arrival_ns);
    } else if (sink.is_leaf) {
      earliest_other = std::min(earliest_other, sink.arrival_ns);
    }
  }
  if (earliest_other <= latest_direct) {
    return;
  }
  // One measured stage estimates delay. Bound both the search and the extra cell budget.
  constexpr int kMaxTrials = 5;
  GatedBranchSearch search(static_cast<int>(leaves.count / (2 * branches.size())), leaves.skew(), target);
  std::unique_ptr<Design> selected;
  ClockLayout selected_layout;
  for (int trial = 0; trial < kMaxTrials && search.nextDepth() > 0; ++trial) {
    const int depth = search.nextDepth();
    auto candidate = design->clone();
    auto routing = layout;
    if (!candidate || !insertStages(dm, *candidate, routing, branches, depth)) {
      break;
    }
    const auto preview = dm.previewClockTiming(*candidate, routing, *candidate->get_clocks().front());
    if (!preview || preview->arrivals.size() != names.size() || sinkNames(*preview) != names) {
      break;
    }
    const auto measured = measureLeafTiming(preview->arrivals, gates);
    const bool safe = measured.count == leaves.count && preview->preservesTiming(*baseline);
    CTSLOG.info(Loc::current(), "CTS mixed gate trial branches=", branches.size(), " stages=", depth, " leaf_skew_ns=", measured.skew(),
                " initial_ns=", leaves.skew(), " safe=", safe, " gating_checks=", preview->gating_checks, " setup_ns=", preview->timing.setup_wns_ns,
                " hold_ns=", preview->timing.hold_wns_ns, ".");
    const bool overshot = std::ranges::all_of(preview->arrivals,
                                              [&](const auto& sink) { return !direct.contains(sink.sink_name) || sink.arrival_ns > earliest_other + target; });
    if (search.observe(measured.skew(), safe, overshot)) {
      selected = std::move(candidate);
      selected_layout = std::move(routing);
    }
  }
  if (selected) {
    design = std::move(selected);
    layout = std::move(selected_layout);
  }
}
}  // namespace icts
