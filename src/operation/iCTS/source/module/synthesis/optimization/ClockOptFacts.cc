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
/** @file ClockOptimizer.cc @brief Optimize the clock tree and evaluate timing at each checkpoint. */
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ClockEvalState.hh"
#include "ClockOptSession.hh"
#include "ClockOptimizer.hh"
#include "FastSTALiberty.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "Utility.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "data_manager/policy/ClockCellPolicyTiming.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/conditioning/ClockGateResize.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "utility/Utility.hh"

namespace icts::optimization {
namespace {
constexpr std::size_t kCheckpointLogPrecision = 17U;
}

auto ClockSlewLimitByEdge(const Config& config, const SdcClockData& constraints, const std::string& clock_name) -> std::array<double, 2>
{
  const auto fallback = UsableElectricalLimit(config.get_clock_buf_tran(clock_name));
  const auto design = config.has_sdc_max_transition() ? UsableElectricalLimit(config.get_sdc_max_transition_ns()) : std::nullopt;
  const auto limits = ScopedElectricalLimits(constraints).clockPin({}, {}, clock_name, fallback, std::nullopt, design);
  return {limits.slew_ns[0].value_or(0.0), limits.slew_ns[1].value_or(0.0)};
}

auto extractClockPathLimits(const Clock& clock, FastStaClockPathLimits&& limits, decltype(ClockOptContext::path_limits)& path_limits) -> void
{
  CTSLOG.info(Loc::current(), "Clock path constraints: clock=", clock.get_clock_name(), ", timed_pins=", limits.pins.size(),
              ", directed_checks=", limits.checks.size(), ", windows=", limits.windows.size(), ", merges=", limits.window_merges.size());
  path_limits.emplace(std::pair{clock.get_clock_name(), clock.get_clock_net_name()}, std::move(limits));
}

auto captureClockPaths(DataManager& manager, const Design& design, const ClockLayout& layout, decltype(ClockOptContext::path_limits)& path_limits,
                       ScopedFastStaContext& routes, FastStaGateBatch* batch, ScopedFastStaContext* captured_timing) -> void
{
  auto& sta = manager.getFastSTA();
  std::vector<FastStaClockPathCapture> captures;
  std::vector<FastStaContextId> sources;
  std::vector<const Clock*> owners;
  for (const auto* clock : design.get_clocks()) {
    if (const auto id = manager.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name())) {
      captures.push_back({.clock_name = clock->get_clock_name(), .limits = {}});
      sources.push_back(*id);
      owners.push_back(clock);
    }
  }
  const auto input = [&](const Clock* clock) {
    return FastStaBuildInput{.clock = clock,
                             .constraints = &manager.getTimingConstraints(),
                             .require_power = false,
                             .committed_design = &design,
                             .committed_layout = &layout,
                             .propagate_all_clocks = true,
                             .use_design_clock_order = true,
                             .collect_clock_scopes = true,
                             .optional_power = captured_timing != nullptr && !captures.front().retain_gate_timing};
  };
  if (!captures.empty()) {
    captures.front().batch = batch;
    captures.front().retain_gate_timing = captured_timing != nullptr && batch != nullptr && batch->phase != FastStaGateBatch::Phase::kFinal;
    const auto measured = sta.captureAllClockPathLimits(
        sources.front(), input(owners.front()), routes.id(), captures,
        routes.id().has_value() || (batch != nullptr && batch->phase == FastStaGateBatch::Phase::kFinal) ? nullptr : &routes, captured_timing);
    for (std::size_t i = 0; i < captures.size(); ++i) {
      const auto* clock = owners[i];
      if (measured.ok()) {
        extractClockPathLimits(*clock, std::move(captures[i].limits), path_limits);
      } else {
        CTSLOG.warn(Loc::current(), "Clock path timing unavailable: clock=", clock->get_clock_name(), ", reason=", measured.failure_reason);
      }
    }
  }
  const auto memory = Utility::releaseMemory();
  CTSLOG.info(Loc::current(), "Clock path capture memory: rss_before_trim_mib=", memory.rss_before_mb, ", rss_after_trim_mib=", memory.rss_after_mb);
}

auto collect(DataManager& manager, const Design& design, const ClockLayout& layout, ClockOptContext& facts, ScopedFastStaContext& out_context,
             std::optional<FastStaContextId> prepared_context, const std::unordered_set<std::string>* dirty_nets, const std::vector<ClockEvalState>* previous,
             const RouteLoads* unchanged_routed, std::vector<bool>* rechecked) -> std::optional<std::vector<ClockEvalState>>
{
  auto& sta = manager.getFastSTA();
  const auto clocks = design.get_clocks();
  Monitor checkpoint_monitor;
  // The preceding edit trials have already released their scratch. Return
  // those pages before building the independently verified clock proposal.
  if (prepared_context && dirty_nets == nullptr) {
    sta.retainClockProposalRoutes(*prepared_context);
  }
  (void) Utility::releaseMemory();
  const auto batch = manager.buildClockProposalBatch(design, layout, prepared_context, false, dirty_nets);
  if (!batch.ok()) {
    const auto clock_name = clocks.empty() || clocks.front() == nullptr ? std::string{"<none>"} : clocks.front()->get_clock_name();
    CTSLOG.warn(Loc::current(), "Unified optimization checkpoint timing unavailable: clock=", clock_name, ", reason=", batch.failure_reason);
    return std::nullopt;
  }
  const auto proposal_s = checkpoint_monitor.getElapsedSeconds();
  (void) Utility::releaseMemory();
  const auto ownership = BuildDesignNetOwnership(design);
  const auto ownership_s = checkpoint_monitor.getElapsedSeconds() - proposal_s;
  std::size_t evaluated = clocks.size();
  if (rechecked && rechecked->empty()) {
    rechecked->resize(clocks.size());
  }
  const auto report_collection = [&] {
    CTSLOG.info(Loc::current(), "Clock checkpoint collection: proposal_s=", proposal_s, ", evaluated_clocks=", evaluated, ", clocks=", clocks.size(),
                ", ownership_s=", ownership_s, ", evaluation_s=", checkpoint_monitor.getElapsedSeconds() - proposal_s - ownership_s,
                ", rss_mib=", Utility::currentRssMb().value_or(0.0));
  };
  std::vector<ClockEvalState> result;
  result.reserve(clocks.size());
  if (batch.shared_context_id.has_value()) {
    ScopedFastStaContext local(&sta, *batch.shared_context_id);
    const bool reuse_evaluation = previous != nullptr && previous->size() == clocks.size() && batch.updated_scopes.size() == clocks.size()
                                  && dirty_nets != nullptr && std::ranges::none_of(*dirty_nets, [&](const auto& name) {
                                       const auto found = ownership.net_owners.find(design.findNet(name));
                                       return found != ownership.net_owners.end() && found->second > 1U;
                                     });
    for (std::size_t i = 0; i < clocks.size(); ++i) {
      if (reuse_evaluation && !batch.updated_scopes[i]) {
        --evaluated;
        result.push_back((*previous)[i]);
        continue;
      }
      if (rechecked) {
        (*rechecked)[i] = true;
      }
      if (!sta.selectClockScope(*batch.shared_context_id, i)) {
        CTSLOG.warn(Loc::current(), "Unified optimization checkpoint timing unavailable: clock=", clocks[i]->get_clock_name(),
                    ", reason=clock_scope_selection_failed");
        return std::nullopt;
      }
      const auto clock_slew_limits = ClockSlewLimitByEdge(manager.getConfig(), manager.getTimingConstraints(), clocks[i]->get_clock_name());
      auto eval_state = EvaluateClockState(design, *clocks[i], manager.getWrapper(), facts, sta, *batch.shared_context_id,
                                           manager.getConfig().get_clock_buf_tran(clocks[i]->get_clock_name()), clock_slew_limits, &ownership, unchanged_routed,
                                           dirty_nets);
      if (!eval_state) {
        CTSLOG.warn(Loc::current(), "Unified optimization checkpoint facts unavailable: clock=", clocks[i]->get_clock_name());
        return std::nullopt;
      }
      result.push_back(std::move(*eval_state));
    }
    sta.compactClockProposalTiming(*batch.shared_context_id);
    out_context = std::move(local);
    report_collection();
    return result;
  }
  if (rechecked) {
    rechecked->assign(clocks.size(), true);
  }
  std::vector<ScopedFastStaContext> clock_contexts;
  clock_contexts.reserve(batch.clock_context_ids.size());
  for (const auto id : batch.clock_context_ids) {
    clock_contexts.emplace_back(&sta, id);
  }
  if (batch.clock_context_ids.size() != clocks.size()) {
    CTSLOG.warn(Loc::current(), "Unified optimization checkpoint timing unavailable: reason=clock_proposal_batch_size_mismatch");
    return std::nullopt;
  }
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    const auto clock_slew_limits = ClockSlewLimitByEdge(manager.getConfig(), manager.getTimingConstraints(), clocks[i]->get_clock_name());
    auto eval_state = EvaluateClockState(design, *clocks[i], manager.getWrapper(), facts, sta, batch.clock_context_ids[i],
                                         manager.getConfig().get_clock_buf_tran(clocks[i]->get_clock_name()), clock_slew_limits, &ownership);
    if (!eval_state) {
      CTSLOG.warn(Loc::current(), "Unified optimization checkpoint facts unavailable: clock=", clocks[i]->get_clock_name());
      return std::nullopt;
    }
    result.push_back(std::move(*eval_state));
    clock_contexts[i].reset();
  }
  (void) Utility::releaseMemory();
  out_context.reset();
  report_collection();
  return result;
}

auto leafWindow(const ClockEvalState& state) -> TimingWindow
{
  TimingWindow leaves;
  for (const auto& branch : state.branches) {
    if (!branch.active || !branch.endpoint || branch.parent == kNoNode || branch.clock_gate || branch.mux_output || branch.driver())
      continue;
    auto point = branch.signal;
    for (auto parent = branch.parent; parent != kNoNode; parent = state.branches[parent].parent) {
      const auto& prefix = state.branches[parent].signal;
      point.valid &= prefix.valid;
      for (std::size_t j = 0; j < point.arrival.size(); ++j)
        point.arrival[j] += prefix.arrival[j];
    }
    leaves.include({.min = point.arrival, .max = point.arrival, .valid = point.valid, .endpoints = 1U}, {});
  }
  return state.branches.empty() ? state.endpoints : leaves;
}

auto report(const Design& design, const std::vector<ClockEvalState>& clocks, Checkpoint checkpoint, double wall, double cpu, std::size_t edits, bool retained)
    -> void
{
  const auto index = static_cast<unsigned>(checkpoint);
  Electrical total;
  std::size_t buffers = 0;
  std::size_t route_cap_violations = 0U;
  std::size_t projected_slew_violations = 0U;
  std::size_t balancing_stages = 0U;
  double area = 0.0;
  std::array<std::size_t, 3> native{};
  const auto owners = design.get_clocks();
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    const auto& timing = clocks[i].endpoints;
    const auto& state = clocks[i];
    const auto wns = MeasureClockWns(std::span(&state, 1U));
    const auto& branches = state.branches;
    const auto leaves = leafWindow(state);
    std::size_t gated = 0, supplied = 0, shared = 0;
    for (const auto& branch : branches) {
      if (branch.clock_gate) {
        ++gated;
        supplied += branch.parent < branches.size() && branches[branch.parent].driver();
      }
      if (branch.balancing && branch.driverData().children.size() > 1U)
        ++shared;
    }
    CTSLOG.info(Loc::current(), "Clock checkpoint leaves: pass=", kCheckpoints.at(index), ", clock=", state.clock_name, ", leaves=", leaves.endpoints,
                ", span_ns=", std::setprecision(kCheckpointLogPrecision), leaves.max[2] - leaves.min[2], "/", leaves.max[3] - leaves.min[3],
                ", wns_ns=", wns.setup, "/", wns.hold, ", supplied=", supplied, "/", gated, ", shared_pads=", shared);

    const auto& drv = clocks[i].violations;
    const auto& native_drv = clocks[i].native_violations;
    for (std::size_t check = 0; check < native.size(); ++check) {
      native[check] += native_drv[check];
    }
    const auto padding = static_cast<std::size_t>(std::ranges::count_if(clocks[i].branches, [](const Branch& branch) { return branch.balancing; }));
    const double padding_area = std::accumulate(clocks[i].branches.begin(), clocks[i].branches.end(), 0.0, [](double sum, const Branch& branch) -> double {
      return branch.balancing && branch.driverData().cell != nullptr ? sum + branch.driverData().cell->area_um2 : sum;
    });
    const bool rise = (timing.valid & (1U << 2U)) != 0U;
    const auto low = rise ? std::to_string(timing.min[2] * 1000.0) : "n/a";
    const auto high = rise ? std::to_string(timing.max[2] * 1000.0) : "n/a";
    const auto skew = rise ? std::to_string((timing.max[2] - timing.min[2]) * 1000.0) : "n/a";
    CTSLOG.info(Loc::current(), "Unified optimization checkpoint=", index + 1U, ", pass=", kCheckpoints.at(index), ", retained=", retained,
                ", clock=", owners[i]->get_clock_name(), ", min_ps=", low, ", max_ps=", high, ", skew_ps=", skew, ", buffer_count=", clocks[i].buffers,
                ", area_um2=", clocks[i].area_um2, ", balancing_stages=", padding, ", balancing_area_um2=", padding_area, ", DRVs=", drv.cap, "/", drv.slew,
                "/", drv.fanout, ", route_cap_violations=", clocks[i].route_cap_violations, ", projected_slew_violations=", clocks[i].projected_slew_violations,
                ", cpu_s=", cpu);
    if (drv.cap > 0U) {
      for (const auto& branch : clocks[i].branches) {
        const double load_cap = std::max(branch.driverData().cap_pf, branch.driverData().timing_cap_pf);
        if (branch.driverData().cap_limit_pf > 0.0 && load_cap > branch.driverData().cap_limit_pf) {
          CTSLOG.warn(Loc::current(), "Unified optimization cap violation: checkpoint=", index + 1U, ", net=", branch.driverData().net.value(),
                      ", master=", branch.driverData().cell == nullptr ? "<unavailable>" : branch.driverData().cell->cell_master,
                      ", fanout=", branch.driverData().children.size(), ", edit_net=", branch.edit_net, ", cap_pf=", load_cap,
                      ", limit_pf=", branch.driverData().cap_limit_pf);
        }
      }
    }
    total.cap += drv.cap;
    total.slew += drv.slew;
    total.fanout += drv.fanout;
    route_cap_violations += clocks[i].route_cap_violations;
    projected_slew_violations += clocks[i].projected_slew_violations;
    buffers += clocks[i].buffers;
    balancing_stages += padding;
    area += clocks[i].area_um2;
  }
  CTSLOG.info(Loc::current(), "Unified optimization total checkpoint=", index + 1U, ", pass=", kCheckpoints.at(index), ", retained=", retained,
              ", buffer_count=", buffers, ", area_um2=", area, ", balancing_stages=", balancing_stages, ", DRVs=", total.cap, "/", total.slew, "/",
              total.fanout, ", route_cap_violations=", route_cap_violations, ", projected_slew_violations=", projected_slew_violations,
              ", native_DRVs=", native[0], "/", native[1], "/", native[2], ", edits=", edits, ", wall_s=", wall, ", cpu_s=", cpu);
}

auto reportPreservedClockBoundaryTiming(const Design& design, const ClockEvalState& clock) -> void
{
  const auto& branches = clock.branches;
  if (std::ranges::none_of(branches, [](const Branch& branch) { return branch.driver() && !branch.generated; })) {
    return;
  }
  struct EndpointTiming
  {
    std::size_t count = 0U;
    std::size_t depth_min = std::numeric_limits<std::size_t>::max();
    std::size_t depth_max = 0U;
    double earliest = std::numeric_limits<double>::infinity();
    double latest = -std::numeric_limits<double>::infinity();

    auto skewPs() const -> double { return (latest - earliest) * 1000.0; }
  };
  struct GateTiming
  {
    NodeId id;
    const Inst* instance;
    EndpointTiming endpoints;
  };
  std::vector<NodeId> order;
  order.reserve(branches.size());
  for (NodeId id = 0; id < branches.size(); ++id) {
    if (branches[id].parent == kNoNode) {
      order.push_back(id);
    }
  }
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto& children = branches[order[i]].driverData().children;
    order.insert(order.end(), children.begin(), children.end());
  }

  // Accumulate each subtree once. A child contributes only when the
  // incoming late-rise edge has timing, matching the path validity test.
  std::vector<EndpointTiming> timing(branches.size());
  std::vector<GateTiming> gates;
  for (const auto id : order | std::views::reverse) {
    const auto& branch = branches[id];
    auto& result = timing[id];
    for (const auto child : branch.driverData().children) {
      const auto& signal = branches[child].signal;
      const auto& subtree = timing[child];
      if (subtree.count == 0U || (signal.valid & (1U << 2U)) == 0U) {
        continue;
      }
      const auto added_depth = static_cast<std::size_t>(branch.generated);
      result.count += subtree.count;
      result.depth_min = std::min(result.depth_min, subtree.depth_min + added_depth);
      result.depth_max = std::max(result.depth_max, subtree.depth_max + added_depth);
      result.earliest = std::min(result.earliest, subtree.earliest + signal.arrival[2]);
      result.latest = std::max(result.latest, subtree.latest + signal.arrival[2]);
    }
    if (result.count != 0U && branch.driver() && !branch.generated) {
      const auto* net = design.findNet(branch.driverData().net.value());
      const auto* driver = net == nullptr ? nullptr : net->get_driver();
      if (driver != nullptr && driver->get_inst() != nullptr) {
        gates.push_back({id, driver->get_inst(), result});
      }
    }
    const auto* pin = branch.endpoint && !branch.macro ? design.findPin(branch.input_pin.value()) : nullptr;
    if (pin != nullptr && pin->get_inst() != nullptr && pin->get_inst()->is_flipflop()) {
      ++result.count;
      result.depth_min = 0U;
      result.earliest = std::min(result.earliest, 0.0);
      result.latest = std::max(result.latest, 0.0);
    }
  }
  constexpr std::size_t max_detail_rows = 64U;
  const auto displayed = std::min(max_detail_rows, gates.size());
  const auto by_skew = [](const GateTiming& gate) { return std::pair{-gate.endpoints.skewPs(), gate.id}; };
  if (gates.size() > displayed) {
    std::ranges::partial_sort(gates, gates.begin() + static_cast<std::ptrdiff_t>(displayed), {}, by_skew);
  } else {
    std::ranges::sort(gates, {}, &GateTiming::id);
  }
  for (const auto& gate : std::span(gates).first(displayed)) {
    const auto& branch = branches[gate.id];
    CTSLOG.info(Loc::current(), "Unified optimization fixed gate timing: clock=", clock.clock_name, ", gate_instance=", gate.instance->get_name(),
                ", gate_input=", branch.input_pin.value(), ", gate_output_net=", branch.driverData().net.value(), ", ff_sinks=", gate.endpoints.count,
                ", depth_min=", gate.endpoints.depth_min, ", depth_max=", gate.endpoints.depth_max,
                ", late_rise_skew_ps=", std::setprecision(std::numeric_limits<double>::max_digits10), gate.endpoints.skewPs());
  }
  if (!gates.empty()) {
    const auto worst = std::ranges::min_element(gates, {}, by_skew);
    CTSLOG.info(Loc::current(), "Unified optimization fixed gate timing summary: clock=", clock.clock_name, ", gates=", gates.size(), ", logged=", displayed,
                ", worst_late_rise_skew_ps=", worst->endpoints.skewPs());
  }
}

auto reportCheckpointDepth(const Design& design, const ClockEvalState& clock, std::string_view phase) -> void
{
  const auto& branches = clock.branches;
  std::vector<std::pair<NodeId, std::size_t>> order;
  order.reserve(branches.size());
  for (NodeId id = 0; id < branches.size(); ++id) {
    if (branches[id].parent == kNoNode) {
      order.emplace_back(id, 0U);
    }
  }
  std::vector<std::size_t> sink_depths;
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto [id, depth] = order[i];
    const auto& branch = branches[id];
    if (branch.endpoint) {
      sink_depths.push_back(depth);
    }
    for (const auto child : branch.driverData().children) {
      order.emplace_back(child, depth + static_cast<std::size_t>(branch.generated));
    }
  }
  std::ranges::sort(sink_depths);
  const auto count = sink_depths.size();
  if (count != 0U && clock.late_rise_sinks != 0U) {
    CTSLOG.info(Loc::current(), phase, " sink metrics: clock=", clock.clock_name, ", sink_depth_count=", count, ", depth_min=", sink_depths.front(),
                ", depth_p50=", sink_depths[count - count / 2U - 1U], ", depth_p90=", sink_depths[count - count / 10U - 1U], ", depth_max=", sink_depths.back(),
                ", late_rise_sinks=", clock.late_rise_sinks, ", late_rise_mean_ns=", std::setprecision(std::numeric_limits<double>::max_digits10),
                clock.late_rise_sum_ns / static_cast<double>(clock.late_rise_sinks));
  }
  reportPreservedClockBoundaryTiming(design, clock);
}

auto writeCapacitance(const std::filesystem::path& path, const Design& design, const ClockLayout& layout, const std::vector<ClockEvalState>& clocks) -> bool
{
  std::ofstream output(path);
  output << "clock\tnet\tload_cap_pf\tlimit_pf\tdriver_master\tsynthesized_driver\ttrunk\thpwl_um\tlayout_wirelength_um"
            "\tlate_output_slew_ns\troute_load_pf\tphysical_load_pf\ttiming_load_pf\tpull_ext_um\n"
         << std::setprecision(std::numeric_limits<double>::max_digits10);
  const auto owners = design.get_clocks();
  const auto dbu = layout.get_design_dbu_per_um();
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    reportCheckpointDepth(design, clocks[i]);
    std::unordered_map<std::string_view, const ClockLayoutNet*> layout_nets;
    if (const auto* clock_layout = layout.findClock(i); clock_layout != nullptr) {
      layout_nets.reserve(clock_layout->nets.size());
      for (const auto& net : clock_layout->nets) {
        layout_nets.try_emplace(net.net_name, &net);
      }
    }
    const auto& branches = clocks[i].branches;
    for (const auto& branch : branches) {
      if (!branch.driver()) {
        continue;
      }
      auto lower = branch.driverData().children.empty() ? branch.driverData().output : branches[branch.driverData().children.front()].input;
      auto upper = lower;
      bool trunk = false;
      for (const auto child : branch.driverData().children) {
        const auto& load = branches[child];
        lower = {std::min(lower.get_x(), load.input.get_x()), std::min(lower.get_y(), load.input.get_y())};
        upper = {std::max(upper.get_x(), load.input.get_x()), std::max(upper.get_y(), load.input.get_y())};
        trunk |= load.driver();
      }
      const Rect<int> child_bounds{lower, upper};
      const double extension = icts::ManhattanDbu(branch.driverData().output, child_bounds.clamp(branch.driverData().output)) / dbu;
      output << owners[i]->get_clock_name() << '\t' << branch.driverData().net.value() << '\t'
             << std::max(branch.driverData().cap_pf, branch.driverData().timing_cap_pf) << '\t' << branch.driverData().cap_limit_pf << '\t'
             << (branch.driverData().cell == nullptr ? "" : branch.driverData().cell->cell_master) << '\t' << branch.generated << '\t' << trunk << '\t'
             << icts::ManhattanDbu(lower, upper) / dbu + extension << '\t';
      if (const auto found = layout_nets.find(branch.driverData().net.value()); found != layout_nets.end()) {
        const auto* net = found->second;
        const double length
            = std::accumulate(net->routed_segments.begin(), net->routed_segments.end(), 0.0, [](double total, const ClockLayoutSegment& segment) -> double {
                return total + static_cast<double>(icts::ManhattanDbu(segment.begin, segment.end));
              });
        output << length / dbu;
      }
      output << '\t';
      if ((branch.driverData().output_slew.valid & ((1U << 2U) | (1U << 3U))) != 0U) {
        output << std::max(branch.driverData().output_slew.values[2], branch.driverData().output_slew.values[3]);
      }
      output << '\t';
      if (IsSupplyBranch(branch, branches) || RequiresDetailedTrunkCap(branch, branches) || RequiresDetailedLeafCap(branch, branches)) {
        output << branch.driverData().route_load_pf;
      }
      output << '\t' << branch.driverData().cap_pf << '\t' << branch.driverData().timing_cap_pf << '\t';
      if (branch.generated && trunk) {
        output << extension;
      }
      output << '\n';
    }
  }
  output.close();
  return static_cast<bool>(output);
}

auto buildClockRouteEstimator(DataManager& manager) -> std::unique_ptr<icts::RouteEstimator>
{
  auto& wrapper = manager.getWrapper();
  const auto& config = manager.getConfig();
  const auto width = config.get_wire_width() > 0.0 ? std::optional{config.get_wire_width()} : std::nullopt;
  const auto& layers = config.get_routing_layers();
  const auto technology = wrapper.queryClockWireTechnology(static_cast<int>(layers.front()), layers, &config);
  return std::make_unique<icts::RouteEstimator>(
      wrapper.queryConfiguredClockRouteSegmentRcAffine(config, technology ? &*technology : nullptr), wrapper.queryClockRouteObstructions(layers, width),
      technology ? wrapper.queryClockPinAccessObstructions(*technology, width) : ClockRouteObstructions{},
      technology ? wrapper.queryClockWireOccupancy(*technology) : nullptr, technology ? std::make_shared<const ClockWireTechnology>(*technology) : nullptr);
}

auto copyPathLimitChecksOnly(const decltype(ClockOptContext::path_limits)& source) -> decltype(ClockOptContext::path_limits)
{
  decltype(ClockOptContext::path_limits) light;
  for (const auto& [key, limits] : source) {
    auto& dst = light[key];
    dst.pins = limits.pins;
    dst.checks = limits.checks;
  }
  return light;
}

auto stripPathLimitWindows(decltype(ClockOptContext::path_limits)& limits_map) -> void
{
  for (auto& [key, limits] : limits_map) {
    std::vector<FastStaWindowCheck>{}.swap(limits.windows);
    std::vector<CompactLaunchMerge>{}.swap(limits.window_merges);
  }
}

auto shouldPreservePathLimitsOnRestore(const decltype(ClockOptContext::path_limits)& current, const decltype(ClockOptContext::path_limits)& saved) -> bool
{
  if (current.size() != saved.size())
    return false;
  bool has_windows = false;
  const auto check_equal = [](const FastStaClockPathLimit& lhs, const FastStaClockPathLimit& rhs) -> bool {
    return lhs.late_pin == rhs.late_pin && lhs.early_pin == rhs.early_pin && lhs.late_edge == rhs.late_edge && lhs.early_edge == rhs.early_edge
           && lhs.slack_at_zero_skew_ns == rhs.slack_at_zero_skew_ns && lhs.kind == rhs.kind && lhs.role == rhs.role && lhs.gate_check == rhs.gate_check
           && lhs.asynchronous == rhs.asynchronous;
  };
  for (const auto& [key, saved_limits] : saved) {
    const auto it = current.find(key);
    if (it == current.end() || it->second.pins != saved_limits.pins || !std::ranges::equal(it->second.checks, saved_limits.checks, check_equal))
      return false;
    has_windows |= !it->second.windows.empty() || !it->second.window_merges.empty();
  }
  return has_windows;
}

auto captureFacts(DataManager& manager, ClockPlacementCache* cache) -> std::optional<ClockOptContext>
{
  auto& wrapper = manager.getWrapper();
  const auto& config = manager.getConfig();
  ClockPlacementCache standalone;
  const auto placement = (cache == nullptr ? standalone : *cache).preparedOccupied(wrapper);
  if (!placement) {
    return std::nullopt;
  }
  ClockOptContext facts{
      .routing = buildClockRouteEstimator(manager),
      .masters = {},
      .fixed_cells = {},
      .receiver_cells = {},
      .electrical_limits = ScopedElectricalLimits(manager.getTimingConstraints()),
      .balancing_cells = {},
      .environment = {.placement = placement,
                      .masters = {},
                      .cap_limit_pf = config.has_sdc_max_cap() ? config.get_sdc_max_cap_pf() : config.get_max_cap(),
                      .slew_limit_ns = config.has_sdc_max_transition() ? config.get_sdc_max_transition_ns() : config.get_max_buf_tran(),
                      .fanout_limit = config.get_max_fanout(),
                      .target_ns = config.get_skew_bound(),
                      .wrapper = &wrapper,
                      .design_slew_limit_ns = config.has_sdc_max_transition() ? UsableElectricalLimit(config.get_sdc_max_transition_ns()) : std::nullopt,
                      .design_cap_limit_pf = config.has_sdc_max_cap() ? UsableElectricalLimit(config.get_sdc_max_cap_pf()) : std::nullopt},
      .timing = std::nullopt,
      .unbuffered_port_cap_ceilings = {},
      .path_limits = {},
      .config = &config,
      .cell_policy = &manager.getClockCellPolicy(),
  };
  for (const auto& name : config.get_buffer_types()) {
    auto liberty = FastStaLiberty::extractBufferCell(wrapper, name);
    if (liberty) {
      if (const auto geometry = wrapper.queryClockBufferGeometry(name, liberty->input_port, liberty->output_port)) {
        auto input_layers = wrapper.queryPinRoutingLayers(name, liberty->input_port);
        auto output_layers = wrapper.queryPinRoutingLayers(name, liberty->output_port);
        facts.masters.push_back({std::move(*liberty), *geometry, std::move(input_layers), std::move(output_layers)});
      }
    }
  }
  std::ranges::stable_sort(facts.masters, {}, [](const auto& master) -> double { return master.liberty.area_um2; });
  const auto& rc = facts.routing->rc();
  facts.timing = facts.cell_policy == nullptr
                     ? icts::StageTimingModel::calibrate(facts.masters, rc, facts.environment.cap_limit_pf, facts.environment.slew_limit_ns)
                     : icts::CalibrateTimingActivePool(facts.masters, *facts.cell_policy, rc, facts.environment.cap_limit_pf, facts.environment.slew_limit_ns);
  const auto stage = icts::MeasureLibraryStageTiming(facts.masters, facts.environment.cap_limit_pf, facts.environment.slew_limit_ns, &rc);
  if (!stage) {
    return std::nullopt;
  }
  facts.environment.robust_slew_limit_ns = stage->robust_slew_limit_ns;
  facts.environment.nominal_slew_ns = stage->median_slew_ns;
  facts.environment.min_stage_delay_ns = stage->fastest_delay_ns;
  facts.environment.unit_buffer_delay_ns = stage->unit_buffer_delay_ns;
  CTSLOG.info(Loc::current(), "Unified optimization library margins: nominal_median_slew_ns=", stage->median_slew_ns,
              ", nominal_median_load_pf=", stage->median_load_pf, ", robust_slew_limit_ns=", stage->robust_slew_limit_ns,
              ", fastest_stage_delay_ns=", stage->fastest_delay_ns, ", unit_buffer_delay_ns=", stage->unit_buffer_delay_ns);
  return facts;
}

auto countViolations(const std::vector<ClockEvalState>& clock_states) -> std::size_t
{
  return std::accumulate(clock_states.begin(), clock_states.end(), std::size_t{0U},
                         [](std::size_t total, const ClockEvalState& clock) -> std::size_t { return total + clock.violations.total(); });
}

auto countPlacementOnlyEdits(const Design& design) -> std::size_t
{
  return std::ranges::count_if(design.preexisting_clock_edits().inst_edits, [](const auto& item) -> bool { return item.second.placement_only; });
}

auto allLegal(const std::vector<ClockEvalState>& clock_states) -> bool
{
  return countViolations(clock_states) == 0U;
}

auto reportResidualViolations(const std::vector<ClockEvalState>& states) -> void
{
  for (const auto& state : states) {
    const auto& drv = state.violations;
    if (drv.total() == 0U) {
      continue;
    }
    CTSLOG.error(Loc::current(), Logger::NonFatal{}, "ERROR: Residual materialized clock DRV: clock=", state.clock_name, ", DRVs=", drv.cap, "/", drv.slew, "/",
                 drv.fanout, ", route_cap_violations=", state.route_cap_violations, ", continuing CTS with the retained tree");
    for (const auto& violation : drv.diagnostics) {
      CTSLOG.error(Loc::current(), Logger::NonFatal{}, "ERROR: Unresolved materialized clock DRV: clock=", state.clock_name, ", kind=", violation.kind,
                   ", net=", violation.net, ", pin=", violation.pin, ", driver_master=", violation.driver_master, ", editable=", violation.editable,
                   std::setprecision(std::numeric_limits<double>::max_digits10), ", measured_val=", violation.measured, ", limit_val=", violation.limit);
    }
  }
}

auto lateRiseSkew(const ClockEvalState& eval_state) -> std::optional<double>
{
  if (eval_state.late_rise_sinks == 0U) {
    return std::nullopt;
  }
  const auto leaves = leafWindow(eval_state);
  if (!(leaves.valid & 4U))
    return std::nullopt;
  return leaves.max[2] - leaves.min[2];
}

auto MeasureClockWns(std::span<const ClockEvalState> clocks) -> ClockWns
{
  ClockWns result;
  for (const auto& clock : clocks) {
    for (const auto& path : clock.clock_paths) {
      if (path.late == kNoNode) {
        continue;
      }
      result.valid &= std::isfinite(path.timing.slack_ns);
      auto& worst = path.kind == FastStaTimingCheckKind::kHold ? result.hold : result.setup;
      worst = std::min(worst, path.timing.slack_ns);
    }
  }
  return result;
}

}  // namespace icts::optimization
