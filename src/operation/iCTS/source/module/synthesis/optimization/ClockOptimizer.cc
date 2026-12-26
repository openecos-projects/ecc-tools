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
#include "ClockOptimizer.hh"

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
#include "FastSTALiberty.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "Utility.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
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

constexpr std::array<std::string_view, 6> kCheckpoints{"Initial", "ElectricalClosure", "DelayReduction", "PowerAreaRecovery", "SkewBalance", "Polish"};

}  // namespace

auto ClockSlewLimitByEdge(const Config& config, const SdcClockData& constraints, const std::string& clock_name) -> std::array<double, 2>
{
  const auto fallback = UsableElectricalLimit(config.get_max_buf_tran());
  const auto design = config.has_sdc_max_transition() ? UsableElectricalLimit(config.get_sdc_max_transition_ns()) : std::nullopt;
  const auto limits = ScopedElectricalLimits(constraints).clockPin({}, {}, clock_name, fallback, std::nullopt, design);
  return {limits.slew_ns[0].value_or(0.0), limits.slew_ns[1].value_or(0.0)};
}

namespace {

auto captureClockPaths(DataManager& manager, const Design& design, const ClockLayout& layout, decltype(ClockOptContext::path_limits)& path_limits,
                       ScopedFastStaContext& routes, ScopedFastStaContext* timing = nullptr) -> void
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
                             .collect_clock_scopes = true};
  };
  if (!captures.empty()) {
    const auto measured
        = sta.captureAllClockPathLimits(sources.front(), input(owners.front()), routes.id(), captures, routes.id().has_value() ? nullptr : &routes, timing);
    for (std::size_t i = 0; i < captures.size(); ++i) {
      const auto* clock = owners[i];
      auto& limits = captures[i].limits;
      const auto updated = measured.ok() || captures.size() == 1U
                               ? measured
                               : sta.captureClockPathLimits(sources[i], input(clock), routes.id(), limits, routes.id() ? nullptr : &routes);
      if (updated.ok()) {
        CTSLOG.info(Loc::current(), "Clock path constraints: clock=", clock->get_clock_name(), ", timed_pins=", limits.pins.size(),
                    ", directed_checks=", limits.checks.size());
        path_limits.emplace(std::pair{clock->get_clock_name(), clock->get_clock_net_name()}, std::move(limits));
      } else {
        CTSLOG.warn(Loc::current(), "Clock path timing unavailable: clock=", clock->get_clock_name(), ", reason=", updated.failure_reason);
      }
    }
  }
  const auto memory = Utility::releaseMemory();
  CTSLOG.info(Loc::current(), "Clock path capture memory: rss_before_trim_mib=", memory.rss_before_mb, ", rss_after_trim_mib=", memory.rss_after_mb);
}

auto collect(DataManager& manager, const Design& design, const ClockLayout& layout, ClockOptContext& facts, ScopedFastStaContext& out_context,
             std::optional<FastStaContextId> prepared_context = std::nullopt, const std::unordered_set<std::string>* dirty_nets = nullptr,
             const std::vector<ClockEvalState>* previous = nullptr, const FullTrackLoads* unchanged_full_track = nullptr,
             std::vector<bool>* rechecked = nullptr) -> std::optional<std::vector<ClockEvalState>>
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
                                           manager.getConfig().get_clock_buf_tran(clocks[i]->get_clock_name()), clock_slew_limits, &ownership,
                                           unchanged_full_track, dirty_nets);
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

auto report(const Design& design, const std::vector<ClockEvalState>& clocks, Checkpoint checkpoint, double wall, double cpu, std::size_t edits, bool retained)
    -> void
{
  const auto index = static_cast<unsigned>(checkpoint);
  Electrical total;
  std::size_t buffers = 0;
  std::size_t full_track_violations = 0U;
  std::size_t projected_slew_violations = 0U;
  std::size_t balancing_stages = 0U;
  double area = 0.0;
  std::array<std::size_t, 3> native{};
  const auto owners = design.get_clocks();
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    const auto& timing = clocks[i].endpoints;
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
                "/", drv.fanout, ", full_track_violations=", clocks[i].full_track_violations,
                ", projected_slew_violations=", clocks[i].projected_slew_violations, ", cpu_s=", cpu);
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
    full_track_violations += clocks[i].full_track_violations;
    projected_slew_violations += clocks[i].projected_slew_violations;
    buffers += clocks[i].buffers;
    balancing_stages += padding;
    area += clocks[i].area_um2;
  }
  CTSLOG.info(Loc::current(), "Unified optimization total checkpoint=", index + 1U, ", pass=", kCheckpoints.at(index), ", retained=", retained,
              ", buffer_count=", buffers, ", area_um2=", area, ", balancing_stages=", balancing_stages, ", DRVs=", total.cap, "/", total.slew, "/",
              total.fanout, ", full_track_violations=", full_track_violations, ", projected_slew_violations=", projected_slew_violations,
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
    std::ranges::partial_sort(gates, gates.begin() + displayed, {}, by_skew);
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

auto reportCheckpointDepth(const Design& design, const ClockEvalState& clock, std::string_view phase = "Unified optimization retained") -> void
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
                clock.late_rise_sum_ns / clock.late_rise_sinks);
  }
  reportPreservedClockBoundaryTiming(design, clock);
}

auto writeCapacitance(const std::filesystem::path& path, const Design& design, const ClockLayout& layout, const std::vector<ClockEvalState>& clocks) -> bool
{
  std::ofstream output(path);
  output << "clock\tnet\tload_cap_pf\tlimit_pf\tdriver_master\tsynthesized_driver\ttrunk\thpwl_um\tlayout_wirelength_um"
            "\tlate_output_slew_ns\tfull_track_trunk_load_pf\tphysical_load_pf\ttiming_load_pf\tpull_ext_um\n"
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
            = std::accumulate(net->routed_segments.begin(), net->routed_segments.end(), 0.0,
                              [](double total, const ClockLayoutSegment& segment) -> double { return total + icts::ManhattanDbu(segment.begin, segment.end); });
        output << length / dbu;
      }
      output << '\t';
      if ((branch.driverData().output_slew.valid & ((1U << 2U) | (1U << 3U))) != 0U) {
        output << std::max(branch.driverData().output_slew.values[2], branch.driverData().output_slew.values[3]);
      }
      output << '\t';
      if (RequiresFullTrackCap(branch, branches) || RequiresDetailedTrunkCap(branch, branches) || RequiresDetailedLeafCap(branch, branches)) {
        output << branch.driverData().full_track_trunk_load_pf;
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

auto captureFacts(DataManager& manager, ClockPlacementCache* cache) -> std::optional<ClockOptContext>
{
  auto& wrapper = manager.getWrapper();
  const auto& config = manager.getConfig();
  ClockPlacementCache standalone;
  const auto placement = (cache == nullptr ? standalone : *cache).preparedOccupied(wrapper);
  if (!placement) {
    return std::nullopt;
  }
  const auto width = config.get_wire_width() > 0.0 ? std::optional{config.get_wire_width()} : std::nullopt;
  const auto& layers = config.get_routing_layers();
  const auto technology = wrapper.queryClockWireTechnology(static_cast<int>(layers.front()), layers);
  ClockOptContext facts{
      .routing = std::make_unique<icts::RouteEstimator>(
          wrapper.queryConfiguredClockRouteSegmentRcAffine(config, technology ? &*technology : nullptr), wrapper.queryClockRouteObstructions(layers, width),
          technology ? wrapper.queryClockPinAccessObstructions(*technology, width) : ClockRouteObstructions{},
          technology ? wrapper.queryClockWireOccupancy(*technology) : nullptr, technology ? std::make_shared<const ClockWireTechnology>(*technology) : nullptr),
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
  facts.timing = icts::StageTimingModel::calibrate(facts.masters, rc, facts.environment.cap_limit_pf, facts.environment.slew_limit_ns);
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
                 drv.fanout, ", full_track_violations=", state.full_track_violations, ", continuing CTS with the retained tree");
    for (const auto& violation : drv.diagnostics) {
      CTSLOG.error(Loc::current(), Logger::NonFatal{}, "ERROR: Unresolved materialized clock DRV: clock=", state.clock_name, ", kind=", violation.kind,
                   ", net=", violation.net, ", pin=", violation.pin, ", driver_master=", violation.driver_master, ", editable=", violation.editable,
                   std::setprecision(std::numeric_limits<double>::max_digits10), ", measured_val=", violation.measured, ", limit_val=", violation.limit);
    }
  }
}

}  // namespace

auto lateRiseSkew(const ClockEvalState& eval_state) -> std::optional<double>
{
  if (eval_state.late_rise_sinks == 0U) {
    return std::nullopt;
  }
  return eval_state.endpoints.max[2] - eval_state.endpoints.min[2];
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

namespace {
struct ConnectedTiming
{
  std::string_view first_leaf;
  TimingWindow arrivals;
  NodeId group = kNoNode;
  std::array<NodeId, 2> early_leaf{kNoNode, kNoNode};
  std::array<NodeId, 2> late_leaf{kNoNode, kNoNode};
};
struct ClockComponents
{
  std::size_t unpaired_leaves = 0U;
  std::string_view earliest_leaf_group;
  std::size_t earliest_leaf_group_size = 0U;
  std::vector<ConnectedTiming> groups;
  std::size_t path_count = 0U;
};

auto clockComponents(const ClockEvalState& clock, std::vector<NodeId>* membership = nullptr, std::span<const Branch> proposal = {}) -> ClockComponents
{
  ClockComponents result;
  auto& [unpaired_leaves, earliest_leaf_group, earliest_leaf_group_size, connected_groups, connected_path_count] = result;
  const auto branches = proposal.empty() ? std::span<const Branch>(clock.branches) : proposal;
  auto groups = ClockSkewGroups(clock.clock_paths, branches.size());
  connected_path_count
      = std::ranges::count_if(clock.clock_paths, [](const auto& path) { return path.late != kNoNode && path.early != kNoNode && path.late != path.early; });
  std::unordered_map<NodeId, ConnectedTiming> timing;
  double earliest = std::numeric_limits<double>::infinity();
  NodeId earliest_group = kNoNode;
  // readBranches stores incoming deltas, including the driver arc, relative
  // to the parent input. Visit every root and restore absolute sink times.
  struct Visit
  {
    NodeId id;
    TimingValues arrival;
    unsigned valid;
  };
  std::vector<Visit> pending;
  for (NodeId id = 0; id < branches.size(); ++id) {
    if (branches[id].parent == kNoNode) {
      pending.push_back({id, {}, branches[id].signal.valid});
    }
  }
  while (!pending.empty()) {
    auto [id, arrival, valid] = pending.back();
    pending.pop_back();
    const auto& branch = branches[id];
    valid &= branch.signal.valid;
    for (std::size_t edge = 0; edge < arrival.size(); ++edge) {
      arrival[edge] += branch.signal.arrival[edge];
    }
    for (const auto child : branch.driverData().children) {
      pending.push_back({child, arrival, valid});
    }
    if (!branch.endpoint || valid == 0U) {
      continue;
    }
    const auto group = groups.empty() ? kNoNode : groups[id];
    if ((valid & (1U << 2U)) != 0U && arrival[2] < earliest) {
      earliest = arrival[2];
      earliest_group = group;
    }
    if (group == kNoNode) {
      ++unpaired_leaves;
      continue;
    }
    auto& entry = timing[group];
    const std::string_view name = branch.input_pin.value();
    if (entry.first_leaf.empty() || name < entry.first_leaf) {
      entry.first_leaf = name;
    }
    entry.group = group;
    for (std::size_t edge = 0; edge < entry.early_leaf.size(); ++edge) {
      const auto state = edge + 2U;
      if ((valid & (1U << state)) == 0U) {
        continue;
      }
      if (entry.early_leaf[edge] == kNoNode || arrival[state] < entry.arrivals.min[state]) {
        entry.early_leaf[edge] = id;
      }
      if (entry.late_leaf[edge] == kNoNode || arrival[state] > entry.arrivals.max[state]) {
        entry.late_leaf[edge] = id;
      }
    }
    entry.arrivals.include({.valid = valid, .endpoints = 1U}, arrival);
  }
  for (const auto& [id, entry] : timing) {
    if (id == earliest_group) {
      earliest_leaf_group = entry.first_leaf;
      earliest_leaf_group_size = entry.arrivals.endpoints;
    }
    if (entry.arrivals.endpoints > 1U) {
      connected_groups.push_back(entry);
    } else {
      ++unpaired_leaves;
    }
  }
  std::ranges::sort(connected_groups, {}, &ConnectedTiming::first_leaf);
  if (membership) {
    *membership = std::move(groups);
  }
  return result;
}

auto largestGroup(const std::vector<ConnectedTiming>& groups)
{
  return std::ranges::max_element(groups, {}, [](const auto& group) { return group.arrivals.endpoints; });
}
auto needsConnectedDelayGuard(const ClockComponents& components) -> bool
{
  const auto largest = largestGroup(components.groups);
  return largest != components.groups.end() && largest->first_leaf != components.earliest_leaf_group;
}

auto filtersRecovery(Checkpoint checkpoint) -> bool
{
  return checkpoint == Checkpoint::kPowerAreaRecovery || checkpoint == Checkpoint::kPolish;
}

auto guardsMainRise(Checkpoint checkpoint, const ClockEvalState& before) -> bool
{
  return filtersRecovery(checkpoint) && !before.independent_routes && std::ranges::any_of(before.clock_paths, &ClockPathBudget::connectsSinks);
}

auto riseSpan(const TimingWindow& window) -> double
{
  return window.max[2] - window.min[2];
}
}  // namespace

auto ClockTreeModel::protectConnectedDelay(const ClockEvalState& before) -> bool
{
  const bool recovery = guardsMainRise(_environment->checkpoint, before);
  if (!recovery && (_environment->checkpoint != Checkpoint::kDelayReduction || !before.sharedBoundary() || before.clock_paths.empty())) {
    return false;
  }
  std::vector<NodeId> membership;
  const auto prior = clockComponents(before, &membership);
  if (prior.groups.empty() || (!recovery && !needsConnectedDelayGuard(prior))) {
    return false;
  }
  const auto& main = *largestGroup(prior.groups);
  if (recovery && main.early_leaf[0] == kNoNode) {
    return false;
  }
  _main_sinks.resize(_nodes.size());
  for (NodeId id = 0; id < membership.size(); ++id) {
    _main_sinks[id] = _nodes[id].endpoint && membership[id] == main.group;
  }
  std::vector<NodeId> order(_active_roots.begin(), _active_roots.end());
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto& children = _nodes[order[i]].driverData().children;
    order.insert(order.end(), children.begin(), children.end());
  }
  _main_windows.resize(_nodes.size());
  _main_slots.assign(_nodes.size(), kNoNode);
  _main_trial.clear();
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    _main_windows[*it] = mainWindow(*it);
  }
  _main_current = mainWindow(kNoNode);
  _main_skew_limit = std::max(recovery ? riseSpan(main.arrivals) : _main_current.skew(), _environment->target_ns);
  CTSLOG.info(Loc::current(), "Clock delay guard: clock=", before.clock_name, ", groups=", prior.groups.size(), ", main_sinks=", _main_current.endpoints,
              ", main_rise_min_ns=", _main_current.min[2], ", main_fall_min_ns=", _main_current.min[3], ", main_skew_ns=", _main_current.skew(),
              ", main_latest_ns=", _main_current.latest(), ", skew_limit_ns=", _main_skew_limit);
  return true;
}

auto PreservesMainRise(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double target_ns,
                       std::vector<DelayConflict>* conflicts) -> bool
{
  if (!guardsMainRise(checkpoint, before)) {
    return true;
  }
  const auto prior = clockComponents(before);
  const auto main = largestGroup(prior.groups);
  if (main == prior.groups.end() || main->early_leaf[0] == kNoNode) {
    return true;
  }
  const auto next = clockComponents(after);
  const auto candidate = largestGroup(next.groups);
  if (candidate == next.groups.end() || candidate->first_leaf != main->first_leaf || candidate->arrivals.endpoints != main->arrivals.endpoints
      || candidate->early_leaf[0] == kNoNode) {
    return false;
  }
  const auto limit = std::max(target_ns, riseSpan(main->arrivals));
  const bool keep = riseSpan(candidate->arrivals) <= limit + kTimingEpsilonNs;
  CTSLOG.info(Loc::current(), "Clock main rise budget: clock=", before.clock_name, ", pass=", kCheckpoints[static_cast<unsigned>(checkpoint)],
              ", before_ns=", riseSpan(main->arrivals), ", after_ns=", riseSpan(candidate->arrivals), ", limit_ns=", limit, ", accepted=", keep);
  if (!keep && conflicts) {
    conflicts->push_back({candidate->early_leaf[0], candidate->late_leaf[0]});
  }
  return keep;
}

auto PreservesConnectedDelay(const ClockEvalState& before, const ClockEvalState& after, double target_ns, std::vector<DelayConflict>* conflicts) -> bool
{
  const auto reject = [&](std::string_view reason) {
    CTSLOG.info(Loc::current(), "Clock connected delay rejected: clock=", before.clock_name, ", reason=", reason, ", checks_before=", before.clock_paths.size(),
                ", checks_after=", after.clock_paths.size());
    return false;
  };
  if (!before.endpoints.preservesDelaySkewBudget(after.endpoints)) {
    CTSLOG.info(Loc::current(), "Clock delay endpoint budget: clock=", before.clock_name, ", skew_before_ns=", before.endpoints.skew(),
                ", skew_after_ns=", after.endpoints.skew(), ", latest_before_ns=", before.endpoints.latest(), ", latest_after_ns=", after.endpoints.latest());
    return reject("endpoints_budget");
  }
  if (before.clock_paths.size() != after.clock_paths.size()) {
    return reject("path_count");
  }
  for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
    if (before.clock_paths[i].late != kNoNode && (after.clock_paths[i].late == kNoNode || !std::isfinite(after.clock_paths[i].timing.slack_ns))) {
      return reject("missing_or_invalid_path");
    }
  }
  if (before.clock_paths.empty()) {
    return true;
  }
  const auto prior = clockComponents(before);
  const auto largest = largestGroup(prior.groups);
  // The whole-domain budget already covers a limiting component which
  // owns the earliest edge. Otherwise the hidden minimum needs a guard.
  if (!needsConnectedDelayGuard(prior)) {
    return true;
  }
  const auto candidate = clockComponents(after);
  if (prior.groups.size() != candidate.groups.size() || prior.unpaired_leaves != candidate.unpaired_leaves) {
    CTSLOG.info(Loc::current(), "Clock delay components: clock=", before.clock_name, ", groups_before=", prior.groups.size(),
                ", groups_after=", candidate.groups.size(), ", unpaired_before=", prior.unpaired_leaves, ", unpaired_after=", candidate.unpaired_leaves);
    return reject("group_count");
  }
  double worst_before = 0.0, worst_after = 0.0, excess_gain = 0.0, growth = 0.0;
  for (std::size_t i = 0; i < prior.groups.size(); ++i) {
    const auto& from = prior.groups[i];
    const auto& to = candidate.groups[i];
    if (from.first_leaf != to.first_leaf || from.arrivals.endpoints != to.arrivals.endpoints) {
      return reject("group_identity");
    }
    const double old_skew = from.arrivals.skew(), new_skew = to.arrivals.skew();
    worst_before = std::max(worst_before, old_skew);
    worst_after = std::max(worst_after, new_skew);
    excess_gain += std::max(old_skew, target_ns) - std::max(new_skew, target_ns);
    growth = std::max(growth, new_skew - std::max(old_skew, target_ns));
  }
  // A regression must be paid for in both worst and aggregate excess.
  const bool accepted = growth <= kTimingEpsilonNs || growth < std::min(worst_before - worst_after, excess_gain) - kTimingEpsilonNs;
  const auto& main = candidate.groups[largest - prior.groups.begin()].arrivals;
  CTSLOG.info(Loc::current(), "Clock connected delay budget: clock=", before.clock_name, ", groups=", prior.groups.size(),
              ", main_before_ns=", largest->arrivals.skew(), ", main_after_ns=", main.skew(),
              ", main_rise_before_ns=", largest->arrivals.max[2] - largest->arrivals.min[2], ", main_rise_after_ns=", main.max[2] - main.min[2],
              ", worst_before_ns=", worst_before, ", worst_after_ns=", worst_after, ", growth_ns=", growth, ", excess_gain_ns=", excess_gain,
              ", accepted=", accepted);
  if (!accepted && conflicts && main.skew() <= std::max(largest->arrivals.skew(), target_ns) + kTimingEpsilonNs) {
    for (std::size_t i = 0; i < prior.groups.size(); ++i) {
      const auto& to = candidate.groups[i];
      const double bound = std::max(prior.groups[i].arrivals.skew(), target_ns);
      for (std::size_t edge = 0; edge < to.early_leaf.size(); ++edge) {
        const auto state = edge + 2U;
        if (to.early_leaf[edge] != kNoNode && to.arrivals.max[state] - to.arrivals.min[state] > bound + kTimingEpsilonNs) {
          conflicts->push_back({to.early_leaf[edge], to.late_leaf[edge]});
        }
      }
    }
  }
  return accepted;
}

auto reportConnectedTiming(const ClockEvalState& clock, double target_ns, std::string_view label) -> ConnectedTimingSummary
{
  if (clock.clock_paths.empty()) {
    CTSLOG.info(Loc::current(), label, ": clock=", clock.clock_name, ", available=0");
    return {};
  }
  // Reporting owns only transient group summaries. Use the same sink
  // components as the optimizer without mutating the retained clock.
  const auto [unpaired_leaves, earliest_leaf_group, earliest_leaf_group_size, connected_groups, connected_path_count] = clockComponents(clock);
  const auto largest = largestGroup(connected_groups);
  const bool has_group = largest != connected_groups.end();
  const auto latest_rise_skew = [](const TimingWindow& window) { return (window.valid & (1U << 2U)) != 0U ? window.max[2] - window.min[2] : 0.0; };
  double worst_rise = 0.0;
  std::size_t over_target = 0U;
  for (const auto& group : connected_groups) {
    worst_rise = std::max(worst_rise, latest_rise_skew(group.arrivals));
    over_target += group.arrivals.skew() > target_ns + kTimingEpsilonNs;
  }
  const auto leaf_name = [&](NodeId node) -> std::string_view { return node == kNoNode ? std::string_view{} : clock.branches[node].input_pin.value(); };
  const double main_skew = has_group ? latest_rise_skew(largest->arrivals) : 0.0;
  CTSLOG.info(Loc::current(), label, ": clock=", clock.clock_name, ", available=1, active_path_checks=", connected_path_count,
              ", connected_groups=", connected_groups.size(), ", over_target=", over_target, ", unpaired_leaves=", unpaired_leaves,
              ", largest_group_leaves=", has_group ? largest->arrivals.endpoints : 0U, ", main_connected_leaf_skew_ns=", main_skew,
              ", worst_connected_leaf_skew_ns=", worst_rise, ", largest_group_first_leaf=", has_group ? largest->first_leaf : std::string_view{},
              ", largest_group_early_pin=", has_group ? leaf_name(largest->early_leaf[0]) : std::string_view{},
              ", largest_group_late_pin=", has_group ? leaf_name(largest->late_leaf[0]) : std::string_view{}, ", earliest_leaf_group=", earliest_leaf_group,
              ", earliest_leaf_group_leaves=", earliest_leaf_group_size,
              ", earliest_leaf_in_largest_group=", has_group && largest->first_leaf == earliest_leaf_group);
  return {connected_groups.size(), unpaired_leaves, main_skew};
}

namespace {

auto reportOptimizationResult(const Design& design, const std::vector<ClockEvalState>& clocks, const std::vector<std::optional<double>>& initial_skews,
                              double target_ns) -> std::vector<ClockTimingSummary>
{
  const auto owners = design.get_clocks();
  const auto target = ToLogTableCell(target_ns);
  std::unordered_set<std::string> violating_pads;
  bool pad_facts_available = true;
  std::vector<ClockTimingSummary> clock_timing;
  clock_timing.reserve(clocks.size());
  std::vector<bool> has_initial_skew;
  has_initial_skew.reserve(clocks.size());
  std::vector<bool> has_skew;
  has_skew.reserve(clocks.size());
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    const auto& clock = clocks[i];
    if (clock.external_pad_cap_violations) {
      violating_pads.insert(clock.external_pad_cap_violations->begin(), clock.external_pad_cap_violations->end());
    } else {
      pad_facts_available = false;
    }
    reportConnectedTiming(clock, target_ns);
    const auto skew = lateRiseSkew(clock);
    const auto& initial_skew = initial_skews[i];
    has_initial_skew.push_back(initial_skew.has_value());
    has_skew.push_back(skew.has_value());
    clock_timing.push_back(ClockTimingSummary{
        .clock = owners[i]->get_clock_name(),
        .sink_count = clock.late_rise_sinks,
        .target_skew_ns = target_ns,
        .initial_skew_ns = initial_skew.value_or(0.0),
        .optimized_skew_ns = skew.value_or(0.0),
        .min_insertion_latency_ns = skew ? clock.endpoints.min[2] : 0.0,
        .max_insertion_latency_ns = skew ? clock.endpoints.max[2] : 0.0,
        .mean_insertion_latency_ns = skew ? clock.late_rise_sum_ns / static_cast<double>(clock.late_rise_sinks) : 0.0,
        .target_met = skew && *skew <= target_ns + kTimingEpsilonNs,
        .electrical_violations = {clock.violations.cap, clock.violations.slew, clock.violations.fanout, clock.full_track_violations},
    });
  }
  LogTableRows rows;
  rows.reserve(clock_timing.size());
  for (std::size_t i = 0; i < clock_timing.size(); ++i) {
    const auto& entry = clock_timing[i];
    rows.push_back({entry.clock, ToLogTableCell(entry.sink_count), has_initial_skew[i] ? ToLogTableCell(entry.initial_skew_ns) : "n/a",
                    has_skew[i] ? ToLogTableCell(entry.optimized_skew_ns) : "n/a", target, ToLogTableCell(entry.target_met),
                    has_skew[i] ? ToLogTableCell(entry.min_insertion_latency_ns) : "n/a", has_skew[i] ? ToLogTableCell(entry.max_insertion_latency_ns) : "n/a",
                    has_skew[i] ? ToLogTableCell(entry.mean_insertion_latency_ns) : "n/a", ToLogTableCell(entry.electrical_violations.cap),
                    ToLogTableCell(entry.electrical_violations.slew), ToLogTableCell(entry.electrical_violations.fanout),
                    ToLogTableCell(entry.electrical_violations.full_track)});
  }
  EmitLogTable(Loc::current(), "CTS Optimization Setup", {"Property", "Value"},
               {{"Target Skew (ns)", target},
                {"Materialized Clock Electrical Legal", allLegal(clocks) ? "yes" : "no"},
                {"External PAD Cap Violations", pad_facts_available ? ToLogTableCell(violating_pads.size()) : "n/a"}});
  if (rows.empty()) {
    rows.push_back({"none", "0", "n/a", "n/a", target, "false", "n/a", "n/a", "n/a", "0", "0", "0", "0"});
  }
  EmitLogTable(Loc::current(), "CTS Optimization Result",
               {"Clock", "Sinks", "Initial Skew", "Optimized Skew", "Target", "Target Met", "Min Latency", "Max Latency", "Mean Latency", "Cap DRVs",
                "Slew DRVs", "Fanout DRVs", "Full-track DRVs"},
               rows);
  return clock_timing;
}

auto projectedPathArrivals(std::span<const Branch> branches, const ClockRouteSegmentRc& rc) -> std::vector<TimingValues>
{
  std::vector<TimingValues> arrivals(branches.size());
  std::vector<NodeId> order;
  order.reserve(branches.size());
  for (NodeId id = 0; id < branches.size(); ++id) {
    if (branches[id].parent == kNoNode) {
      order.push_back(id);
    }
  }
  for (std::size_t index = 0; index < order.size(); ++index) {
    const auto id = order[index];
    const auto& branch = branches[id];
    const auto& driver = branch.driverData();
    const double reserve = driver.full_track_trunk_load_pf - driver.timing_cap_pf;
    const auto delay = DetailedRouteDelay(branch, reserve);
    for (std::size_t edge = 0; edge < arrivals[id].size(); ++edge) {
      arrivals[id][edge] += branch.signal.arrival[edge];
    }
    for (const auto child : driver.children) {
      arrivals[child] = arrivals[id];
      const double wire = DetailedRouteWireDelay(rc, branch, branches[child], reserve);
      arrivals[child][2] += delay[2] + wire;
      arrivals[child][3] += delay[3] + wire;
      order.push_back(child);
    }
  }
  return arrivals;
}

auto improvesProjectedPathSkew(const ClockEvalState& before, const ClockEvalState& after, std::span<const NodeId> groups, double target_ns,
                               const ClockRouteSegmentRc& rc, double effective_skew_target_ns = 0.0) -> bool
{
  const auto previous = projectedPathArrivals(before.branches, rc);
  const auto next = projectedPathArrivals(after.branches, rc);
  const double effective_target = std::max(target_ns, effective_skew_target_ns);
  const auto common = [](const ClockPathBudget& budget, const ClockEvalState& state, const auto& arrivals) {
    const auto id = budget.common_ancestor;
    return id != kNoNode && budget.sharesTransition(state.branches[id].signal) ? &arrivals[id] : nullptr;
  };
  double projected_setup_wns_floor = 0.0;
  for (const auto& old : before.clock_paths) {
    if (old.connectsSinks() && old.kind == FastStaTimingCheckKind::kSetup) {
      const auto a = old.measure(previous[old.late], previous[old.early], common(old, before, previous));
      if (std::isfinite(a.slack_ns)) {
        projected_setup_wns_floor = std::min(projected_setup_wns_floor, a.slack_ns);
      }
    }
  }
  std::vector<double> old_skews(groups.size(), target_ns);
  std::vector<double> new_skews(groups.size(), target_ns);
  double native_hold_floor = std::numeric_limits<double>::infinity();
  double projected_hold_floor = native_hold_floor;
  double next_native_hold = native_hold_floor;
  double next_projected_hold = native_hold_floor;
  double old_excess = 0.0;
  double new_excess = 0.0;
  struct SetupSample
  {
    NodeId group;
    double before_slack_ns;
    double after_slack_ns;
    double slack_at_zero_skew_ns;
  };
  struct HoldSample
  {
    std::size_t index;
    NodeId group;
    double before_slack_ns;
    double after_slack_ns;
    double before_skew_ns;
    double after_skew_ns;
  };
  std::vector<SetupSample> setup_checks;
  std::vector<HoldSample> hold_checks;
  for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
    const auto& old = before.clock_paths[i];
    const auto& path = after.clock_paths[i];
    if (!old.connectsSinks()) {
      continue;
    }
    if (!path.connectsSinks()) {
      return false;
    }
    const auto a = old.measure(previous[old.late], previous[old.early], common(old, before, previous));
    const auto b = path.measure(next[path.late], next[path.early], common(path, after, next));
    const auto group = groups[old.late];
    if (old.kind == FastStaTimingCheckKind::kSetup) {
      setup_checks.push_back({group, a.slack_ns, b.slack_ns, old.slack_at_zero_skew_ns});
    } else {
      hold_checks.push_back({i, group, a.slack_ns, b.slack_ns, a.skew_ns, b.skew_ns});
    }
    if (old.kind == FastStaTimingCheckKind::kHold) {
      native_hold_floor = std::min(native_hold_floor, old.timing.slack_ns);
      projected_hold_floor = std::min(projected_hold_floor, a.slack_ns);
      next_native_hold = std::min(next_native_hold, path.timing.slack_ns);
      next_projected_hold = std::min(next_projected_hold, b.slack_ns);
    }
    old_skews[group] = std::max(old_skews[group], a.skew_ns);
    new_skews[group] = std::max(new_skews[group], b.skew_ns);
    old_excess += std::max(0.0, a.skew_ns - target_ns);
    new_excess += std::max(0.0, b.skew_ns - target_ns);
  }
  const double skew_gain = std::max(0.0, std::ranges::max(old_skews) - std::ranges::max(new_skews));
  const double domain_skew_gain = std::max(0.0, before.endpoints.skew() - after.endpoints.skew());
  const double effective_skew_gain = std::max(skew_gain, domain_skew_gain);
  for (const auto& check : hold_checks) {
    const double hold_tol = NegativeHoldReextractionToleranceNs(before.independent_routes, check.before_slack_ns, effective_skew_gain,
                                                                std::max(old_skews[check.group], before.endpoints.skew()));
    if (check.after_slack_ns < std::min(0.0, check.before_slack_ns) - hold_tol) {
      const auto& old = before.clock_paths[check.index];
      CTSLOG.info(Loc::current(), "Projected clock path check rejected: clock=", before.clock_name, ", kind=hold",
                  ", late_pin=", before.branches[old.late].inputPinName(), ", early_pin=", before.branches[old.early].inputPinName(),
                  ", before_slack_ns=", check.before_slack_ns, ", after_slack_ns=", check.after_slack_ns,
                  ", slack_delta_ns=", check.after_slack_ns - check.before_slack_ns, ", tolerance_ns=", hold_tol, ", before_skew_ns=", check.before_skew_ns,
                  ", after_skew_ns=", check.after_skew_ns);
      return false;
    }
  }
  for (const auto& check : setup_checks) {
    const double skew_bound = std::max(effective_target, old_skews[check.group]);
    const double slack_floor = BalancedSetupSlackFloor(check.before_slack_ns, check.slack_at_zero_skew_ns, projected_setup_wns_floor, skew_bound);
    const double setup_tolerance
        = before.independent_routes && effective_skew_gain > kTimingEpsilonNs && check.before_slack_ns < 0.0
              ? kTimingEpsilonNs + std::min(0.05 * effective_skew_gain, 0.01 * std::max(old_skews[check.group], before.endpoints.skew()))
              : kTimingEpsilonNs;
    if (check.after_slack_ns < slack_floor - setup_tolerance) {
      CTSLOG.info(Loc::current(), "Projected clock path check rejected: clock=", before.clock_name, ", kind=setup", ", before_slack_ns=", check.before_slack_ns,
                  ", after_slack_ns=", check.after_slack_ns, ", slack_floor_ns=", slack_floor, ", tolerance_ns=", setup_tolerance);
      return false;
    }
  }
  const auto hold_tolerance = [&](double floor) -> double {
    if (!std::isfinite(floor) || !(effective_skew_gain > kTimingEpsilonNs)) {
      return kTimingEpsilonNs;
    }
    if (floor < 0.0) {
      return NegativeHoldReextractionToleranceNs(before.independent_routes, floor, effective_skew_gain,
                                                 std::max(std::ranges::max(old_skews), before.endpoints.skew()));
    }
    if (!(floor > 0.0) || !(skew_gain > kTimingEpsilonNs)) {
      return kTimingEpsilonNs;
    }
    return std::max(kTimingEpsilonNs, std::min(0.5 * floor, 0.01 * skew_gain));
  };
  const bool preserves_hold = next_native_hold >= native_hold_floor - hold_tolerance(native_hold_floor)
                              && next_projected_hold >= projected_hold_floor - hold_tolerance(projected_hold_floor);
  const bool preserves_skew = std::ranges::equal(old_skews, new_skews, [](double old, double next) { return next <= old + kTimingEpsilonNs; });
  const bool improves_skew = std::ranges::max(new_skews) < std::ranges::max(old_skews) - kTimingEpsilonNs || new_excess < old_excess - kTimingEpsilonNs;
  CTSLOG.info(Loc::current(), "Projected clock path check: clock=", before.clock_name, ", max_skew_before_ns=", std::ranges::max(old_skews),
              ", max_skew_after_ns=", std::ranges::max(new_skews), ", hold_before_ns=", native_hold_floor, ", hold_after_ns=", next_native_hold,
              ", projected_hold_before_ns=", projected_hold_floor, ", projected_hold_after_ns=", next_projected_hold,
              ", retained=", preserves_hold && preserves_skew && improves_skew);
  return preserves_hold && preserves_skew && improves_skew;
}

auto acceptClock(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double area_ceiling, double target_ns,
                 const ClockRouteSegmentRc& rc, double track_delay_ns, std::optional<std::size_t> padding_depth_limit = std::nullopt,
                 std::vector<double>* directed_slack_reserve = nullptr, std::vector<std::size_t>* failed_checks = nullptr,
                 std::vector<DelayConflict>* conflicts = nullptr, double effective_skew_target_ns = 0.0, bool allow_depth_relief = false) -> bool
{
  const bool connected = std::ranges::any_of(before.clock_paths, &ClockPathBudget::connectsSinks);
  const bool balancing_paths = connected && checkpoint == Checkpoint::kSkewBalance;
  const bool delay_reduction = checkpoint == Checkpoint::kDelayReduction;
  const auto& previous_window = before.endpoints;
  const auto& next_window = after.endpoints;
  const auto old_rise_skew = balancing_paths ? lateRiseSkew(before) : std::nullopt;
  const auto new_rise_skew = balancing_paths ? lateRiseSkew(after) : std::nullopt;
  const bool improves_domain = old_rise_skew && new_rise_skew && *new_rise_skew < *old_rise_skew - kTimingEpsilonNs;
  const auto depth_limit = improves_domain ? padding_depth_limit.value_or(previous_window.generated_depth) : previous_window.generated_depth;
  const bool preserves_frontier
      = previous_window.valid == next_window.valid && previous_window.endpoints == next_window.endpoints && next_window.generated_depth <= depth_limit;
  bool window_accepted = PreservesMainRise(checkpoint, before, after, target_ns, conflicts);
  if (!window_accepted && !failed_checks) {
    return false;
  }
  if (delay_reduction && before.sharedBoundary()) {
    // Global setup WNS and gate hold are checked on the complete proposal.
    // This scope still owns the physical limits and connected delay budget.
    const bool connected_budget = preserves_frontier && PreservesConnectedDelay(before, after, target_ns, conflicts);
    const bool accepted = connected_budget && after.violations.total() == 0U && after.full_track_violations == 0U && after.projected_slew_violations == 0U
                          && AcceptAreaBudgetedDelayReduction(before, after, area_ceiling);
    if (!accepted) {
      CTSLOG.info(Loc::current(), "Clock delay budget rejected: clock=", before.clock_name, ", frontier_preserved=", preserves_frontier,
                  ", connected_budget=", connected_budget, ", violations=", after.violations.total(), ", area_um2=", after.area_um2,
                  ", ceiling_um2=", area_ceiling);
    }
    return accepted;
  }
  if (connected && checkpoint >= Checkpoint::kDelayReduction) {
    // A shared clock may trade mean latency for lower area only if its
    // sink-weighted area-delay product improves. Never relax the late
    // edge, sink population, or any directed path budget.
    const bool saves_adp
        = !before.independent_routes && after.area_um2 < before.area_um2 && after.late_rise_sum_ns * after.area_um2 < before.late_rise_sum_ns * before.area_um2;
    const double skew_gain = std::max(0.0, previous_window.skew() - next_window.skew());
    const double latest_tolerance = balancing_paths && before.independent_routes && skew_gain > kTimingEpsilonNs
                                        ? kTimingEpsilonNs + std::min(0.1 * skew_gain, std::max(track_delay_ns, 0.01 * previous_window.skew()))
                                        : kTimingEpsilonNs;
    if (!preserves_frontier || next_window.latest() > previous_window.latest() + latest_tolerance
        || (balancing_paths && next_window.skew() > previous_window.skew() + kTimingEpsilonNs)
        || (delay_reduction
            && (after.late_rise_sinks != before.late_rise_sinks
                || (!saves_adp && after.late_rise_sum_ns > before.late_rise_sum_ns + before.late_rise_sinks * kTimingEpsilonNs)))) {
      CTSLOG.info(Loc::current(), "Clock checkpoint arrival window rejected: clock=", before.clock_name, ", frontier_preserved=", preserves_frontier,
                  ", skew_before_ns=", previous_window.skew(), ", skew_after_ns=", next_window.skew(), ", latest_before_ns=", previous_window.latest(),
                  ", latest_after_ns=", next_window.latest());
      // A failed window and a failed directed path can involve different
      // edits. Collect both before the single filtered replay.
      if (!failed_checks || !preserves_frontier) {
        return false;
      }
      window_accepted = false;
    }
  } else if (!PreservesCheckpointTiming(checkpoint, previous_window, next_window, target_ns)) {
    return false;
  }
  if (checkpoint == Checkpoint::kElectricalClosure) {
    const bool reduced_count = after.violations.total() < before.violations.total();
    const bool reduced_excess = !reduced_count && AcceptElectricalRepair(before, after);
    const auto exterior = [](const ClockEvalState& clock) {
      double total = 0.0;
      for (NodeId id = 0; id < clock.branches.size(); ++id) {
        total += DriverExteriorDbu(clock.branches, id);
      }
      return total;
    };
    const bool compacted = before.independent_routes && before.violations.total() == 0U && after.violations.total() == 0U && exterior(after) < exterior(before);
    return (reduced_count || reduced_excess || compacted) && after.full_track_violations <= before.full_track_violations
           && after.projected_slew_violations <= before.projected_slew_violations
           && std::ranges::equal(after.native_violations, before.native_violations, std::less_equal<>{})
           && (allow_depth_relief ? after.endpoints.generated_depth <= before.endpoints.generated_depth + 1U
                                  : after.endpoints.generated_depth <= before.endpoints.generated_depth);
  }
  if (after.violations.total() != 0U || after.area_um2 > area_ceiling + 1e-9 || before.clock_paths.size() != after.clock_paths.size()) {
    CTSLOG.info(Loc::current(), "Clock checkpoint budgets rejected: clock=", before.clock_name, ", violations=", after.violations.total(),
                ", before_paths=", before.clock_paths.size(), ", after_paths=", after.clock_paths.size(), ", area_ceiling_um2=", area_ceiling,
                ", area_after_um2=", after.area_um2);
    // Preserve electrical witnesses while also identifying independent
    // timing conflicts for the same filtered replay.
    if (!failed_checks || before.clock_paths.size() != after.clock_paths.size()) {
      return false;
    }
    window_accepted = false;
  }
  if (checkpoint == Checkpoint::kSkewBalance && !connected && !PreservesEditableSubtreeSkew(before, after, target_ns)) {
    return false;
  }
  const double effective_target = std::max(target_ns, effective_skew_target_ns);
  const auto groups = connected ? ClockSkewGroups(before.clock_paths, before.branches.size()) : std::vector<NodeId>{};
  const auto improving_domain_target = improves_domain ? std::optional{target_ns} : std::nullopt;
  if (balancing_paths
      && !(before.independent_routes ? improvesProjectedPathSkew(before, after, groups, target_ns, rc, effective_target)
                                     : ImprovesConnectedClockPathSkew(before.clock_paths, after.clock_paths, groups, improving_domain_target))) {
    const auto original = reportConnectedTiming(before, target_ns, "Skew trial before");
    const auto proposed = reportConnectedTiming(after, target_ns, "Skew trial after");
    CTSLOG.info(Loc::current(), "Clock checkpoint connected skew rejected: clock=", before.clock_name, ", projected=", before.independent_routes,
                ", main_connected_before_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), original.main_connected_leaf_skew_ns,
                ", main_connected_after_ns=", proposed.main_connected_leaf_skew_ns, ", all_rise_before_ns=", old_rise_skew.value_or(0.0),
                ", all_rise_after_ns=", new_rise_skew.value_or(0.0));
    return false;
  }
  std::vector<double> group_ceiling(groups.size(), target_ns);
  for (const auto& path : before.clock_paths) {
    if (!groups.empty() && path.connectsSinks()) {
      const auto group = groups[path.late];
      group_ceiling[group] = std::max(group_ceiling[group], path.timing.skew_ns);
    }
  }
  double setup_wns_floor = 0.0;
  for (const auto& prev : before.clock_paths) {
    if (prev.late != kNoNode && prev.kind == FastStaTimingCheckKind::kSetup && std::isfinite(prev.timing.slack_ns)) {
      setup_wns_floor = std::min(setup_wns_floor, prev.timing.slack_ns);
    }
  }
  const double window_skew_gain = std::max(0.0, previous_window.skew() - next_window.skew());
  double setup_before = std::numeric_limits<double>::infinity();
  double setup_after = setup_before;
  std::size_t slack_witnesses = 0U;
  for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
    const auto& prev = before.clock_paths[i];
    const auto& next = after.clock_paths[i];
    if (prev.late == kNoNode) {
      continue;
    }
    if (next.late == kNoNode) {
      if (!failed_checks) {
        return false;
      }
      failed_checks->push_back(i);
      window_accepted = false;
      continue;
    }
    const double ceiling = !groups.empty() && prev.connectsSinks() ? group_ceiling[groups[prev.late]] : std::max(target_ns, prev.timing.skew_ns);
    const double setup_skew_bound = !groups.empty() && prev.connectsSinks() ? std::max(effective_target, ceiling) : effective_target;
    const bool balanced_setup
        = (checkpoint == Checkpoint::kDelayReduction || checkpoint == Checkpoint::kSkewBalance) && prev.kind == FastStaTimingCheckKind::kSetup;
    const double slack_floor = balanced_setup ? BalancedSetupSlackFloor(prev.timing.slack_ns, prev.slack_at_zero_skew_ns, setup_wns_floor, setup_skew_bound)
                                              : std::min(0.0, prev.timing.slack_ns);
    double slack_tolerance = kTimingEpsilonNs;
    if (balancing_paths && before.independent_routes && prev.timing.slack_ns < 0.0 && window_skew_gain > kTimingEpsilonNs) {
      if (prev.kind == FastStaTimingCheckKind::kSetup) {
        slack_tolerance = kTimingEpsilonNs + std::min(0.05 * window_skew_gain, std::max(track_delay_ns, 0.01 * previous_window.skew()));
      } else {
        slack_tolerance
            = NegativeHoldReextractionToleranceNs(before.independent_routes, prev.timing.slack_ns, window_skew_gain, previous_window.skew(), track_delay_ns);
      }
    }
    const bool preserves_slack = std::isfinite(next.timing.slack_ns) && next.timing.slack_ns >= slack_floor - slack_tolerance;
    const bool exceeds_skew = !delay_reduction && next.timing.skew_ns > ceiling + kTimingEpsilonNs;
    const bool drift
        = exceeds_skew && prev.connectsSinks() && !balancing_paths && prev.timing.coversRoutedDrift(next.timing, ceiling, target_ns, track_delay_ns);
    if (!preserves_slack || (exceeds_skew && !drift)) {
      if (slack_witnesses == 0U) {
        CTSLOG.info(Loc::current(), "Clock checkpoint path rejected: clock=", before.clock_name, ", late_pin=", before.branches[prev.late].inputPinName(),
                    ", early_pin=", before.branches[prev.early].inputPinName(), ", hold=", prev.kind == FastStaTimingCheckKind::kHold,
                    ", before_slack_ns=", prev.timing.slack_ns, ", after_slack_ns=", next.timing.slack_ns,
                    ", slack_delta_ns=", next.timing.slack_ns - prev.timing.slack_ns, ", before_skew_ns=", prev.timing.skew_ns,
                    ", after_skew_ns=", next.timing.skew_ns, ", reason=", preserves_slack ? "skew" : "slack", ", skew_ceiling_ns=", ceiling,
                    ", track_delay_ns=", track_delay_ns);
      }
      if (failed_checks != nullptr) {
        failed_checks->push_back(i);
      }
      if (!delay_reduction || directed_slack_reserve == nullptr) {
        if (!failed_checks) {
          return false;
        }
        ++slack_witnesses;
        continue;
      }
      if (directed_slack_reserve->empty()) {
        directed_slack_reserve->resize(before.clock_paths.size());
      }
      // Reserve the measured discrepancy on both sides of the next trial.
      (*directed_slack_reserve)[i] = 2.0 * (std::min(0.0, prev.timing.slack_ns) - next.timing.slack_ns);
      ++slack_witnesses;
    }
    if (prev.kind == FastStaTimingCheckKind::kSetup) {
      setup_before = std::min(setup_before, prev.timing.slack_ns);
      setup_after = std::min(setup_after, next.timing.slack_ns);
    }
  }
  if (slack_witnesses != 0U) {
    CTSLOG.info(Loc::current(), "Clock checkpoint slack witnesses: clock=", before.clock_name, ", count=", slack_witnesses);
    return false;
  }
  if (setup_after < std::min(0.0, setup_before) - kTimingEpsilonNs) {
    CTSLOG.info(Loc::current(), "Clock checkpoint setup WNS rejected: clock=", before.clock_name, ", before_ns=", setup_before, ", after_ns=", setup_after);
    return false;
  }
  return window_accepted;
}

auto verifyPlacement(const Design& design, const Wrapper& wrapper) -> ClockCellPlacementStatus
{
  std::unordered_set<std::string> names;
  for (const auto* clock : design.get_clocks()) {
    for (const auto& arc : clock->get_propagation_arcs()) {
      if (arc.origin == ClockPropagationOrigin::kSynthesized) {
        names.insert(arc.inst->get_name());
      }
    }
  }
  std::vector<std::string> ordered(names.begin(), names.end());
  std::ranges::sort(ordered);
  return ValidateClockCellPlacements(design, wrapper, ordered);
}

auto makeClockEnvironment(const ClockOptContext& facts, const ClockEvalState& eval_state, std::optional<icts::StageTimingModel>& clock_timing) -> ClockOptEnv
{
  const auto slew_target_ns = eval_state.slew_target_ns;
  const auto& slew_limit_by_edge_ns = eval_state.slew_limit_by_edge_ns;
  auto environment = facts.environment;
  environment.allow_slack_funded_forks = !eval_state.has_fixed_subtree_boundary;
  environment.independent_routes = eval_state.independent_routes;
  environment.has_fixed_subtree_boundary = eval_state.has_fixed_subtree_boundary;
  environment.clock_name = eval_state.clock_name;
  environment.electrical_limits = &facts.electrical_limits;
  environment.slew_target_ns = slew_target_ns;
  environment.slew_limit_by_edge_ns = slew_limit_by_edge_ns;
  const double effective_limit = std::min({slew_target_ns > 0.0 ? slew_target_ns : facts.environment.slew_limit_ns,
                                           slew_limit_by_edge_ns[0] > 0.0 ? slew_limit_by_edge_ns[0] : facts.environment.slew_limit_ns,
                                           slew_limit_by_edge_ns[1] > 0.0 ? slew_limit_by_edge_ns[1] : facts.environment.slew_limit_ns});
  if (effective_limit < facts.environment.slew_limit_ns) {
    clock_timing = icts::StageTimingModel::calibrate(facts.masters, facts.routing->rc(), facts.environment.cap_limit_pf, effective_limit,
                                                     facts.environment.slew_limit_ns);
    if (clock_timing) {
      environment.timing = &*clock_timing;
      const auto stage = icts::MeasureLibraryStageTiming(facts.masters, facts.environment.cap_limit_pf, effective_limit, &facts.routing->rc());
      if (stage) {
        environment.robust_slew_limit_ns = stage->robust_slew_limit_ns;
        environment.nominal_slew_ns = stage->median_slew_ns;
        environment.min_stage_delay_ns = stage->fastest_delay_ns;
        environment.unit_buffer_delay_ns = stage->unit_buffer_delay_ns;
      } else {
        environment.robust_slew_limit_ns = std::min(environment.robust_slew_limit_ns, effective_limit);
      }
    }
  }
  return environment;
}

auto makeFailureSummary(std::string reason) -> OptimizationSummary
{
  return OptimizationSummary{
      .success = false,
      .optimized = false,
      .clock_count = 0U,
      .optimized_clock_count = 0U,
      .accepted_edit_count = 0U,
      .status = "failed",
      .reason = std::move(reason),
      .clock_timing = {},
  };
}

struct EditCounts
{
  std::size_t physical = 0U;
  std::size_t sizing = 0U;
};

auto repairMaterializedViolations(Design& candidate, ClockLayout& layout, ClockOptContext& facts, const std::vector<ClockEvalState>& measured,
                                  bool track_sizing_edits, std::unordered_set<std::string>& dirty_rc_nets, std::vector<bool>* repaired_clocks = nullptr)
    -> std::optional<EditCounts>
{
  EditCounts edits;
  for (std::size_t clock = 0; clock < measured.size(); ++clock) {
    if (measured[clock].violations.total() == 0U) {
      continue;
    }
    std::optional<icts::StageTimingModel> clock_timing;
    auto environment = makeClockEnvironment(facts, measured[clock], clock_timing);
    environment.checkpoint = Checkpoint::kElectricalClosure;
    ClockTreeModel tree(environment, measured[clock].branches);
    if (track_sizing_edits) {
      tree.trackSizingEdits();
    }
    RepairClockDrv(tree, measured[clock].violations.violating_nodes);
    if (!tree.changed()) {
      continue;
    }
    if (!ApplyClockTreeEdits(candidate, layout, clock, static_cast<unsigned>(Checkpoint::kElectricalClosure), tree, facts.balancing_cells, nullptr,
                             &dirty_rc_nets)) {
      return std::nullopt;
    }
    edits.physical += tree.edits();
    if (track_sizing_edits) {
      edits.sizing += tree.sizingEdits();
    }
    if (repaired_clocks != nullptr && tree.edits() > 0U) {
      (*repaired_clocks)[clock] = true;
    }
  }
  if (edits.physical > 0U
      && (!candidate.rebuildClockDAG() || !ClockLayoutProjection::refreshNetGeometry(layout, candidate, nullptr, &dirty_rc_nets, &dirty_rc_nets).ok())) {
    return std::nullopt;
  }
  return edits;
}

struct ElectricalStallState
{
  const std::unordered_set<std::string>* skip_nets = nullptr;
  std::unordered_set<std::string>* stalled_nets = nullptr;
  std::unordered_set<std::string>* dirty_nets = nullptr;
};

auto runCheckpoint(Checkpoint checkpoint, ClockTreeModel& tree, const ClockEvalState& before, double area_ceiling, LateSubtreeSearch* search,
                   bool combine_pin_access, bool coupling_recovered, std::pair<std::size_t, std::size_t>& coupling_range,
                   const ElectricalStallState* stall = nullptr) -> void
{
  switch (checkpoint) {
    case Checkpoint::kElectricalClosure:
      if (!tree.environment().compact_repaired_trunks) {
        const bool measured_only = !tree.environment().preserve_closure_depth;
        RepairClockDrv(tree, before.violations.violating_nodes, measured_only, stall != nullptr ? stall->skip_nets : nullptr,
                       stall != nullptr ? stall->stalled_nets : nullptr);
      }
      if (tree.environment().independent_routes && tree.environment().routing->hasTrackPromotion()) {
        CompactClosedRoutes(tree);
      }
      break;
    case Checkpoint::kDelayReduction: {
      const auto initial = tree.window();
      double preceding_skew = initial.skew();
      for (std::size_t sweep = 0; !before.sharedBoundary() && sweep < initial.generated_depth; ++sweep) {
        BalanceUnpaddedClockFrontier(tree, before.clock_name, search);
        const double skew = tree.window().skew();
        if (skew <= tree.environment().target_ns || skew >= preceding_skew - kTimingEpsilonNs) {
          break;
        }
        preceding_skew = skew;
      }
      const auto balanced = tree.window();
      const double improved_skew = balanced.skew();
      if (improved_skew < initial.skew() - kTimingEpsilonNs) {
        // The remaining delay search can advance the common insertion
        // or the late edge without giving back the skew it just gained.
        tree.retainSkewBound(std::max(improved_skew, tree.environment().target_ns));
      }
      if (tree.environment().independent_routes) {
        tree.sizeDetailedRouteTrunks(area_ceiling);
      }
      tree.trimLateBoundaryDelay();
      OptimizeClockDelay(tree, false, before.clock_name);
      tree.trimLateBoundaryDelay();
      if (before.sharedBoundary() && std::ranges::any_of(before.clock_paths, &ClockPathBudget::connectsSinks)) {
        // Funding and coupling recovery share the pre-funding area ceiling.
        coupling_range.first = tree.edits();
        const auto result = RecoverCouplingMargin(tree, std::min(tree.area(), area_ceiling));
        coupling_range.second = tree.edits();
        CTSLOG.info(Loc::current(), "Clock coupling recovery: clock=", before.clock_name, ", funding=", result.funding_downsizes,
                    ", freed_um2=", result.freed_area_um2, ", upsizes=", result.sensitivity_upsizes, ", spent_um2=", result.spent_area_um2,
                    ", penalty_reduction_ns=", result.sensitivity_reduced_ns);
      }
      tree.sizeDetailedRouteTrunks(area_ceiling);
      break;
    }
    case Checkpoint::kPowerAreaRecovery:
      CTSLOG.info(Loc::current(), "Clock area recovery: clock=", before.clock_name, ", topology_only=", coupling_recovered);
      RecoverClockArea(tree, true, coupling_recovered);
      break;
    case Checkpoint::kSkewBalance:
      BalanceClockSkew(tree, area_ceiling, before.clock_name, static_cast<unsigned>(checkpoint) + 1U, combine_pin_access);
      tree.trimLateBoundaryDelay();
      break;
    case Checkpoint::kPolish:
      RefineClockTree(tree);
      if (tree.environment().independent_routes && tree.environment().routing->hasPinAccessObstructions()) {
        CompactClosedRoutes(tree);
      }
      tree.recoverTrunkHeadroom();
      // A disconnected clock minimum is not a reason to reopen the
      // whole-domain acceleration search after skew balance. Price corner
      // clearance in the same transaction as the other geometric edits.
      if (combine_pin_access) {
        if (tree.environment().routing->hasPinAccessObstructions()) {
          RefineClockPinAccess(tree);
        }
      } else {
        AccelerateLateSubtrees(tree, before.clock_name);
      }
      break;
    case Checkpoint::kInitial:
      break;
  }
}

auto areaCeiling(Checkpoint checkpoint, const ClockEvalState& before, const ClockOptEnv& environment, double recovered_area) -> double
{
  if (checkpoint == Checkpoint::kElectricalClosure) {
    return std::numeric_limits<double>::infinity();
  }
  if (checkpoint == Checkpoint::kDelayReduction) {
    double trunk_area = 0.0;
    std::size_t trunks = 0U;
    std::size_t fanout = 0U;
    for (const auto& branch : before.branches) {
      if (branch.generated && branch.resize && branch.driverData().cell != nullptr && RequiresDetailedTrunkCap(branch, before.branches)) {
        trunk_area += branch.driverData().cell->area_um2;
        fanout += branch.driverData().children.size();
        ++trunks;
      }
    }
    // Budget one equivalent tier feeding the existing trunks. The delay
    // sweep must also improve the area-delay product within this ceiling.
    const double tier = fanout == 0U ? 0.0 : trunk_area * trunks / fanout;
    const double entrance = environment.masters.empty() ? 0.0 : environment.masters.front().liberty.area_um2;
    return before.area_um2 + std::max(entrance, tier);
  }
  if (checkpoint == Checkpoint::kSkewBalance && !environment.masters.empty()) {
    const auto stage_area = environment.masters.front().liberty.area_um2;
    const bool connected = std::ranges::any_of(before.clock_paths, &ClockPathBudget::connectsSinks);
    if (!connected || environment.fanout_limit == 0U) {
      return before.area_um2 + stage_area;
    }
    const auto drivers = std::ranges::count_if(before.branches, [](const Branch& branch) { return branch.generated; });
    const auto fanout = static_cast<double>(environment.fanout_limit);
    const auto depth = std::max<std::size_t>(2U, before.endpoints.generated_depth);
    // Budget the minimum-size cells that could feed the existing drivers
    // through two tiers. Cap that reserve by the number of non-root tiers.
    // When global skew still exceeds the effective padding floor, allow a
    // bounded relative area reserve for upper-trunk sizing and shared padding.
    const auto stages = std::clamp(std::ceil(static_cast<double>(drivers) / (fanout * fanout)), 1.0, static_cast<double>(depth - 1U));
    const double padding_bound = environment.padding_skew_bound_ns.value_or(environment.target_ns);
    const double padding_trigger = padding_bound + environment.min_stage_delay_ns;
    double allowance = stage_area * stages;
    if (before.independent_routes && before.endpoints.skew() > padding_trigger + kTimingEpsilonNs) {
      allowance = std::max(allowance, 0.05 * before.area_um2);
    }
    double balance_budget = allowance;
    if (environment.routing->hasPinAccessObstructions()) {
      // An obstruction-constrained shared clock can reuse the actual area
      // recovered from redundant earlier stages without growing that tree.
      balance_budget = environment.independent_routes ? std::clamp(recovered_area, stage_area, allowance) : std::max(recovered_area, allowance);
    }
    return before.area_um2 + balance_budget;
  }
  return before.area_um2;
}

}  // namespace

auto ExceedsSkewTarget(const TimingWindow& endpoints, double target_ns) -> bool
{
  return endpoints.skew() > target_ns;
}

auto certifyPreDelayGateResize(DataManager& manager, Design& design, ClockLayout& layout, ClockOptContext& facts, std::optional<FastStaContextId> previous,
                               ScopedFastStaContext& routes, const std::unordered_set<std::string>& touched_nets, bool& modified,
                               const FullTrackLoads* cp1_loads) -> bool
{
  auto measured = collect(manager, design, layout, facts, routes, previous, previous ? &touched_nets : nullptr, nullptr, cp1_loads);
  if (!measured) {
    return false;
  }
  if (!allLegal(*measured)) {
    // The exact pin-cap and Access geometry of a widened gate can make its
    // incoming route over-cap. Let the established electrical repair move
    // the supply branch, then measure the entire proposal again.
    const auto gate_trunks_only = std::ranges::all_of(*measured, [](const ClockEvalState& clock) {
      return clock.violations.total() == clock.full_track_violations
             && std::ranges::all_of(clock.violations.violating_nodes, [&](NodeId id) { return clock.branches[id].resized_chain_net; });
    });
    if (!gate_trunks_only) {
      return false;
    }
    auto old_balancing = facts.balancing_cells;
    std::unordered_set<std::string> dirty_rc_nets;
    modified = true;
    const auto repair = repairMaterializedViolations(design, layout, facts, *measured, false, dirty_rc_nets);
    facts.balancing_cells = std::move(old_balancing);
    modified = !repair || repair->physical > 0U;
    if (!repair || repair->physical == 0U || !verifyPlacement(design, manager.getWrapper()).valid) {
      return false;
    }
    ScopedFastStaContext checked;
    std::optional<std::vector<ClockEvalState>> repaired;
    // Match routes against just the repair delta. Full-track facts also
    // depend on the gate edits relative to CP1.
    if (cp1_loads != nullptr) {
      auto changed = touched_nets;
      changed.insert(dirty_rc_nets.begin(), dirty_rc_nets.end());
      repaired = collect(manager, design, layout, facts, checked, previous, &changed, nullptr, cp1_loads);
    } else {
      repaired = collect(manager, design, layout, facts, checked, routes.id(), &dirty_rc_nets);
    }
    measured = std::move(repaired);
    if (!measured || !allLegal(*measured)) {
      return false;
    }
    routes = std::move(checked);
    CTSLOG.info(Loc::current(), "Pre-CP2 clock gate supply repair: edits=", repair->physical);
  }
  if (const auto id = routes.id()) {
    manager.getFastSTA().extractClockProposalRoutes(*id, design, layout);
  }
  return true;
}

auto OptimizeClockTree(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, bool track_sizing_edits,
                       ScopedFastStaContext* final_routes, ClockPlacementCache* placement_cache, std::unordered_set<std::string>* balancing_cells,
                       ClockGateResizeBaseline* before_gate_resizes, std::vector<std::pair<std::string, std::string>>* resized_clocks,
                       ScopedFastStaContext* final_timing) -> OptimizationSummary
{
  Monitor initial_monitor;
  if (!retained_design->get_clock_dag().is_valid() && !retained_design->rebuildClockDAG()) {
    return makeFailureSummary("unified_opt_inputs_unavailable");
  }
  // The complete input graph and clock-only proposal have separate timing
  // lifetimes. Capture directed budgets before creating optimization scratch.
  decltype(ClockOptContext::path_limits) path_limits;
  ScopedFastStaContext captured_routes;
  ScopedFastStaContext cp1_timing;
  const auto clocks = retained_design->get_clocks();
  const bool may_resize
      = before_gate_resizes != nullptr && placement_cache != nullptr && resized_clocks != nullptr && clocks.size() == 1U
        && retained_design->edit_constraints_resolved() && std::ranges::any_of(clocks.front()->get_propagation_arcs(), [&](const auto& arc) {
             if (arc.inst == nullptr || arc.input_pin == nullptr || arc.output_pin == nullptr || arc.origin != ClockPropagationOrigin::kTracedInput) {
               return false;
             }
             const auto& wrapper = manager.getWrapper();
             const auto& master = arc.inst->get_cell_master();
             const auto& input = arc.input_pin->get_name();
             const auto& output = arc.output_pin->get_name();
             return (arc.kind == ClockPropagationKind::kClockGate && wrapper.queryIntegratedClockGateControls(master, input, output))
                    || (arc.kind == ClockPropagationKind::kClockMux && !arc.mode_selected_mux && wrapper.queryCombinationalClockGate(master, input, output));
           });
  captureClockPaths(manager, *retained_design, layout, path_limits, captured_routes, may_resize ? &cp1_timing : nullptr);
  Monitor facts_monitor;
  auto facts = captureFacts(manager, placement_cache);
  CTSLOG.info(Loc::current(), "CTS optimization facts: wall_s=", facts_monitor.getElapsedSeconds(), ", cpu_s=", facts_monitor.getCPUSeconds(),
              ", rss_mib=", Utility::currentRssMb().value_or(0.0));
  if (!facts) {
    return makeFailureSummary("unified_opt_inputs_unavailable");
  }
  facts->path_limits = std::move(path_limits);
  facts->environment.routing = facts->routing.get();
  facts->environment.masters = facts->masters;
  facts->environment.timing = facts->timing ? &*facts->timing : nullptr;
  (void) Utility::releaseMemory();
  ScopedFastStaContext retained_context;
  const std::unordered_set<std::string> unchanged_initial_routes;
  auto retained
      = collect(manager, *retained_design, layout, *facts, retained_context, captured_routes.id(), captured_routes.id() ? &unchanged_initial_routes : nullptr);
  captured_routes.reset();
  CTSLOG.info(Loc::current(), "CTS after CP1 proposal build: rss_mib=", Utility::currentRssMb().value_or(0.0));
  if (!retained) {
    return makeFailureSummary("unified_opt_initial_checkpoint_unavailable");
  }
  EditCounts accepted_edits;
  std::vector<bool> clock_optimized(retained->size(), false);
  std::vector<double> recovered_area(retained->size(), 0.0);
  for (const auto& clock : *retained) {
    const Electrical::Violation* worst = nullptr;
    for (const auto& diagnostic : clock.violations.diagnostics) {
      if (diagnostic.kind == "projected_slew" && (!worst || diagnostic.measured - diagnostic.limit > worst->measured - worst->limit)) {
        worst = &diagnostic;
      }
    }
    if (worst) {
      const auto it = std::ranges::find_if(clock.branches, [&](const auto& branch) { return branch.driver() && branch.netName() == worst->net; });
      if (it != clock.branches.end()) {
        const auto& driver = it->driverData();
        const auto input_slew = it->signal.electricalSlew();
        CTSLOG.info(Loc::current(), "Initial projected transition maximum excess: clock=", clock.clock_name, ", net=", worst->net,
                    ", driver=", worst->driver_master, ", receivers=", driver.children.size(), ", input_ns=", std::ranges::max(input_slew.values),
                    ", timing_pf=", driver.timing_cap_pf, ", projected_pf=", driver.full_track_trunk_load_pf, ", slew_ns=", worst->measured,
                    ", limit_ns=", worst->limit);
      }
    }
  }
  report(*retained_design, *retained, Checkpoint::kInitial, initial_monitor.getElapsedSeconds(), initial_monitor.getCPUSeconds(), 0U, true);
  for (const auto& clock : *retained) {
    reportConnectedTiming(clock, facts->environment.target_ns, "Construction clock timing connectivity");
  }
  std::vector<std::optional<double>> initial_skews;
  initial_skews.reserve(retained->size());
  std::ranges::transform(*retained, std::back_inserter(initial_skews), lateRiseSkew);
  const std::filesystem::path statistics_dir = manager.getConfig().get_statistics_dir();
  if (!writeCapacitance(statistics_dir / "clock_initial_capacitance.tsv", *retained_design, layout, *retained)) {
    CTSLOG.warn(Loc::current(), "Unified optimization initial capacitance report unavailable");
  }
  using ClockKey = std::pair<std::string, std::string>;
  std::map<ClockKey, std::vector<ClockGateHoldCheck>> gate_checks;
  ScopedFastStaContext polish_timing;
  const auto preserves_hold = [&](const Design& design, const ClockLayout& projection, const ScopedFastStaContext& routes, ScopedFastStaContext* timing) {
    if (!gate_checks.empty() && routes.id()) {
      manager.getFastSTA().extractClockProposalRoutes(*routes.id(), design, projection);
    }
    return std::ranges::all_of(gate_checks, [&](const auto& entry) {
      const auto& [name, net] = entry.first;
      const auto source = manager.getClockTimingContext(name, net);
      return source
             && ClockGateResize::verifyHold(manager.getFastSTA(), *source, manager.getTimingConstraints(), design, projection, name, net, entry.second,
                                            routes.id(), gate_checks.size() == 1U && retained->size() == 1U ? timing : nullptr);
    });
  };
  const auto preserves_setup = [&](Checkpoint checkpoint, const std::vector<ClockEvalState>& proposed) {
    if (checkpoint != Checkpoint::kDelayReduction) {
      return true;
    }
    const auto before = MeasureClockWns(*retained);
    const auto after = MeasureClockWns(proposed);
    const bool safe = before.valid && after.valid && after.setup >= before.setup - kTimingEpsilonNs;
    CTSLOG.info(Loc::current(), "Clock delay WNS trial: setup_wns_before_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), before.setup,
                ", setup_wns_after_ns=", after.setup, ", hold_wns_before_ns=", before.hold, ", hold_wns_after_ns=", after.hold, ", setup_safe=", safe);
    return safe;
  };
  std::vector<double> delay_area_limit(retained->size());
  std::vector<std::optional<std::size_t>> skew_depth_limit(retained->size());
  std::vector<std::optional<double>> skew_area_limit(retained->size());
  std::vector<bool> needs_trunk_reclamation;
  needs_trunk_reclamation.reserve(retained->size());
  for (const auto& clock : *retained) {
    needs_trunk_reclamation.push_back(clock.independent_routes && clock.full_track_violations != 0U && facts->routing->hasTrackPromotion());
  }
  enum class TrialScope
  {
    kFull,
    kCompactTrunks,
    kRowRepair,
    kDepthRelief,
    kPinAccess
  };
  const auto full_track_loads = [](const std::vector<ClockEvalState>& states) {
    FullTrackLoads loads;
    for (const auto& state : states) {
      for (const auto& branch : state.branches) {
        if (branch.driverData().full_track_trunk_load_pf > 0.0) {
          loads.emplace(branch.netName(), branch.driverData().full_track_trunk_load_pf);
        }
      }
    }
    return loads;
  };
  const auto record_area = [&](Checkpoint checkpoint, std::size_t clock, const ClockEvalState& before, const ClockEvalState& after) {
    if (checkpoint == Checkpoint::kPowerAreaRecovery && facts->routing->hasPinAccessObstructions()) {
      const auto leaf_area = [](const ClockEvalState& state) {
        double area = 0.0;
        for (const auto& branch : state.branches) {
          if (branch.active && RequiresDetailedLeafCap(branch, state.branches) && branch.driverData().cell != nullptr) {
            area += branch.driverData().cell->area_um2;
          }
        }
        return area;
      };
      const double saved = before.area_um2 - after.area_um2;
      recovered_area[clock] = std::max(0.0, before.independent_routes ? std::min(leaf_area(before) - leaf_area(after), saved) : saved);
    }
  };
  // Keep only measured crossings of the global setup floor. Express the
  // floor as zero for the local path checker, preserving any positive
  // headroom on the original path.
  const auto setup_witnesses = [](const ClockEvalState& before, const ClockEvalState& after, double floor) {
    std::vector<ClockPathBudget> checks;
    if (before.sharedBoundary() && before.clock_paths.size() == after.clock_paths.size()) {
      for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
        const auto& original = before.clock_paths[i];
        const auto& measured = after.clock_paths[i];
        if (original.late != kNoNode && measured.late != kNoNode && measured.kind == FastStaTimingCheckKind::kSetup
            && measured.timing.slack_ns < floor - kTimingEpsilonNs) {
          checks.push_back(original);
          checks.back().slack_at_zero_skew_ns -= floor;
        }
      }
    }
    if (!checks.empty()) {
      CTSLOG.info(Loc::current(), "Clock delay WNS witnesses: clock=", before.clock_name, ", checks=", checks.size(), ", floor_ns=", floor);
    }
    return checks;
  };
  struct Proposal
  {
    std::vector<Branch> nodes;
    std::vector<ClockTreeEdit> journal;
    EditCounts edits;
    double ceiling = 0.0;
    double track_delay = 0.0;
    std::optional<std::size_t> padding_limit;
    bool topology = false;
    bool coupled = false;
  };
  const auto apply_peers = [&](Design& candidate, ClockLayout& projection, std::span<const Proposal> proposals, unsigned index, auto& balancing,
                               std::unordered_set<std::string>& edited) {
    for (std::size_t i = 0; i < proposals.size(); ++i) {
      const auto& p = proposals[i];
      if (p.nodes.empty()) {
        continue;
      }
      std::unordered_set<std::string> nets;
      if (!ApplyClockTreeEdits(candidate, projection, i, index, ClockEditView{p.nodes, facts->environment.wrapper, p.topology}, balancing, nullptr, &nets)
          || std::ranges::any_of(nets, [&](const auto& net) { return edited.contains(net); })) {
        CTSLOG.info(Loc::current(), "Clock batch isolated: pass=", kCheckpoints[index], ", reason=shared_edit");
        return false;
      }
      edited.merge(nets);
    }
    return true;
  };
  std::vector<bool> coupling_committed(retained->size());
  std::vector<bool> hidden_minimum(retained->size());
  const auto combine_pin_access = [&](std::size_t clock) { return !(*retained)[clock].independent_routes && hidden_minimum[clock]; };
  const auto try_clock = [&](Checkpoint checkpoint, std::size_t clock, std::size_t repair_round, std::span<const double> slack_reserve = {},
                             std::vector<double>* rejected_slack = nullptr, TrialScope scope = TrialScope::kFull, std::vector<NodeId>* exposed = nullptr,
                             bool require_count_drop = false, LateSubtreeSearch* search = nullptr, std::vector<ClockTreeEdit>* replay = nullptr,
                             Proposal* staged = nullptr, std::vector<ClockPathBudget>* witnesses = nullptr, bool* reduced = nullptr,
                             std::span<const Proposal> peers = {}, ElectricalStallState* stall = nullptr) -> EditCounts {
    const bool compact_repaired_trunks = scope == TrialScope::kCompactTrunks;
    const auto& before = (*retained)[clock];
    std::optional<icts::StageTimingModel> clock_timing;
    auto environment = makeClockEnvironment(*facts, before, clock_timing);
    // Each clock owns a mutable row index. Other clocks in this
    // checkpoint are fixed for the duration of this transaction.
    std::vector<LocalLegalization::CellPlacement> foreign;
    if (retained->size() > 1U) {
      for (std::size_t other = 0; other < retained->size(); ++other) {
        if (other == clock) {
          continue;
        }
        const auto& nodes = !peers.empty() && !peers[other].nodes.empty() ? peers[other].nodes : (*retained)[other].branches;
        for (const auto& branch : nodes) {
          if (branch.active && branch.generated && branch.driverData().placement) {
            foreign.push_back(*branch.driverData().placement);
          }
        }
      }
      environment.placement = LocalLegalization::reserveCellPlacements(environment.placement, foreign);
    }
    std::unique_ptr<Design> clone;
    std::optional<ClockRowRepair> row_repair;
    if (scope == TrialScope::kRowRepair || scope == TrialScope::kDepthRelief) {
      row_repair.emplace(*retained_design, manager.getWrapper(), foreign);
      environment.row_repair = &*row_repair;
    }
    environment.checkpoint = checkpoint;
    // Native and projected failures share the same depth budget while
    // same-level repairs exist. Only after both vacancy and row-neighbor
    // repairs stall with residual materialized DRVs may kDepthRelief insert
    // a single relief tier on the remaining violating nets.
    environment.preserve_closure_depth = checkpoint == Checkpoint::kElectricalClosure && scope != TrialScope::kDepthRelief;
    environment.compact_repaired_trunks = compact_repaired_trunks || (checkpoint == Checkpoint::kPolish && needs_trunk_reclamation[clock]);
    const double padding_bound = std::max(environment.target_ns, environment.unit_buffer_delay_ns);
    environment.padding_skew_bound_ns = padding_bound;
    if (checkpoint == Checkpoint::kSkewBalance && padding_bound > environment.target_ns + kTimingEpsilonNs && repair_round == 1U) {
      CTSLOG.info(Loc::current(), "Clock skew padding floor relaxed to library unit buffer delay: clock=", before.clock_name,
                  ", configured_target_ns=", environment.target_ns, ", unit_buffer_delay_ns=", environment.unit_buffer_delay_ns,
                  ", effective_padding_bound_ns=", padding_bound);
    }
    if (checkpoint == Checkpoint::kSkewBalance && !environment.independent_routes && environment.routing->hasPinAccessObstructions()
        && std::ranges::any_of(before.branches, [](const Branch& branch) { return !branch.generated && (branch.clock_gate || branch.mux_output); })) {
      // A preserved boundary cannot move to share access corridors. Allow
      // one added balancing tier, subject to measured domain and path gain.
      environment.padding_depth_limit = before.endpoints.generated_depth + 1U;
    } else if (checkpoint == Checkpoint::kSkewBalance && environment.independent_routes
               && before.endpoints.skew() > padding_bound + environment.min_stage_delay_ns + kTimingEpsilonNs) {
      // Wire-dominated trees across large dies may need additional balancing
      // tiers on early branches to equalize arrival times toward the late edge.
      if (!skew_depth_limit[clock]) {
        const double stage_step = std::max({environment.unit_buffer_delay_ns, environment.min_stage_delay_ns, kTimingEpsilonNs});
        const auto extra_tiers = std::clamp<std::size_t>(static_cast<std::size_t>(std::ceil((before.endpoints.skew() - padding_bound) / stage_step)), 1U, 6U);
        skew_depth_limit[clock] = before.endpoints.generated_depth + extra_tiers;
      }
      environment.padding_depth_limit = skew_depth_limit[clock];
    }
    auto area_ceiling = areaCeiling(checkpoint, before, environment, recovered_area[clock]);
    if (checkpoint == Checkpoint::kSkewBalance && environment.independent_routes) {
      if (!skew_area_limit[clock]) {
        skew_area_limit[clock] = area_ceiling;
      } else {
        area_ceiling = std::min(area_ceiling, *skew_area_limit[clock]);
      }
    }
    if (!environment.independent_routes && environment.routing->hasPinAccessObstructions() && before.endpoints.skew() > environment.target_ns) {
      if (checkpoint == Checkpoint::kDelayReduction) {
        delay_area_limit[clock] = area_ceiling;
      } else if (checkpoint == Checkpoint::kSkewBalance) {
        // Carry the unused drive budget forward to the same clock's
        // limiting skew cohort under the already-priced area ceiling.
        area_ceiling = std::max(area_ceiling, delay_area_limit[clock]);
      }
    }
    std::optional<ClockTreeModel> proposed(std::in_place, environment, before.branches, area_ceiling);
    auto& tree = *proposed;
    if (checkpoint == Checkpoint::kDelayReduction) {
      hidden_minimum[clock] = tree.protectConnectedDelay(before);
    } else if (checkpoint == Checkpoint::kPowerAreaRecovery || checkpoint == Checkpoint::kPolish) {
      tree.protectConnectedDelay(before);
    }
    if (checkpoint != Checkpoint::kElectricalClosure && !(checkpoint == Checkpoint::kDelayReduction && before.sharedBoundary())) {
      tree.protectClockPaths(before.clock_paths, facts->environment.target_ns, slack_reserve);
    } else if (witnesses && !witnesses->empty()) {
      tree.protectClockPaths(*witnesses, facts->environment.target_ns);
    }
    if (track_sizing_edits) {
      tree.trackSizingEdits();
    }
    Monitor proposal;
    std::pair<std::size_t, std::size_t> coupling_range{};
    bool coupled = false;
    const bool replaying = replay && !replay->empty();
    const bool retain_replay = replaying && filtersRecovery(checkpoint) && (staged || reduced);
    std::vector<ClockTreeEdit> reapplied;
    if (replaying) {
      const auto baseline = tree.window();
      for (const auto& edit : *replay) {
        if (tree.replayEdit(edit, &baseline)) {
          coupled |= edit.coupling_recovery;
          if (retain_replay) {
            reapplied.push_back(edit);
          }
        }
      }
      CTSLOG.info(Loc::current(), "Clock filtered replay: clock=", before.clock_name, ", offered=", replay->size(), ", replayed=", tree.edits());
    } else if (scope == TrialScope::kPinAccess) {
      if (replay) {
        tree.captureEdits();
      }
      RefineClockPinAccess(tree);
    } else {
      if (replay) {
        tree.captureEdits();
      }
      runCheckpoint(checkpoint, tree, before, area_ceiling, search, combine_pin_access(clock), coupling_committed[clock], coupling_range, stall);
      coupled = coupling_range.second > coupling_range.first;
      if (exposed && !exposed->empty()) {
        RepairClockDrv(tree, *exposed);
      }
    }
    const auto index = static_cast<unsigned>(checkpoint);
    const auto& path_work = tree.clockPathWork();
    CTSLOG.info(Loc::current(), "Clock checkpoint model: checkpoint=", index + 1U, ", clock=", before.clock_name, ", proposal_s=", proposal.getElapsedSeconds(),
                ", trials=", path_work.trials, ", selected_checks=", path_work.checks,
                ", verification_s=", std::chrono::duration<double>(path_work.verification).count());
    if (path_work.late_trials || path_work.directed_repairs) {
      CTSLOG.info(Loc::current(), "Clock late subtree summary: pass=", kCheckpoints[index], ", clock=", before.clock_name, ", trials=", path_work.late_trials,
                  ", accepted=", path_work.late_accepted, ", rejected_paths=", path_work.late_paths, ", rejected_cap=", path_work.late_cap,
                  ", rejected_slew=", path_work.late_slew, ", pruned=", path_work.late_pruned, ", directed_repairs=", path_work.directed_repairs);
    }
    if (!tree.changed()) {
      return {};
    }
    if (checkpoint == Checkpoint::kSkewBalance && !before.independent_routes && tree.hasConnectedClockPaths()) {
      const auto prior = clockComponents(before);
      const auto proposed_groups = clockComponents(before, nullptr, tree.nodes());
      const auto a = largestGroup(prior.groups);
      const auto b = largestGroup(proposed_groups.groups);
      // A change in an isolated extremum cannot stand in for progress
      // on the connected clock. Leave ambiguous membership to full STA.
      if (a != prior.groups.end() && b != proposed_groups.groups.end() && a->first_leaf == b->first_leaf && a->arrivals.endpoints == b->arrivals.endpoints
          && riseSpan(b->arrivals) >= riseSpan(a->arrivals) - kTimingEpsilonNs && !tree.hasDirectedSkewProgress(before)) {
        CTSLOG.info(Loc::current(), "Clock skew proposal unchanged: clock=", before.clock_name, ", dropped_edits=", tree.edits(),
                    ", before_ns=", riseSpan(a->arrivals), ", after_ns=", riseSpan(b->arrivals));
        return {};
      }
    }
    auto captured = retain_replay ? std::move(reapplied) : tree.takeCapturedEdits();
    if (retain_replay && captured.size() != tree.edits()) {
      captured.clear();
    }
    if (replay && !replaying) {
      CTSLOG.info(Loc::current(), "Clock proposal journal: pass=", kCheckpoints[index], ", clock=", before.clock_name, ", captured=", captured.size(),
                  ", edits=", tree.edits());
      if (captured.size() != tree.edits()) {
        CTSLOG.warn(Loc::current(), "Clock incomplete journal: clock=", before.clock_name, ", captured=", captured.size(), ", edits=", tree.edits());
        captured.clear();
      }
    }
    // A filtered replay may drop the entire coupling pass. Track only
    // edits that actually survive the transaction and its timing checks.
    if (!captured.empty()) {
      for (auto i = coupling_range.first; i < coupling_range.second; ++i) {
        captured[i].coupling_recovery = true;
      }
    }
    if (staged) {
      staged->coupled = coupled;
      const auto& rc = facts->routing->rc();
      staged->edits = {tree.edits(), track_sizing_edits ? tree.sizingEdits() : 0U};
      staged->ceiling = area_ceiling;
      staged->padding_limit = environment.padding_depth_limit;
      staged->track_delay
          = environment.timing && rc.dbu_per_um > 0 ? environment.timing->bufferedDelayPerUm() * facts->routing->minimumRoutePitchDbu() / rc.dbu_per_um : 0.0;
      staged->topology = tree.hasTopologyEdits();
      staged->journal = std::move(captured);
      staged->nodes = std::move(tree).takeNodes();
      return staged->edits;
    }
    const bool changes_objects
        = tree.hasTopologyEdits() && std::ranges::any_of(tree.nodes(), [](const Branch& branch) { return branch.new_buffer ? branch.active : !branch.active; });
    if (changes_objects || !peers.empty())
      clone = retained_design->clone(Design::ClockGraphClone::kDeferRebuild);
    auto& candidate = clone ? *clone : *retained_design;
    ClockLayout cloned_layout;
    if (clone) {
      cloned_layout = layout;
    }
    auto& projection = clone ? cloned_layout : layout;
    ClockPlacementJournal placement_undo;
    ClockLayoutJournal layout_undo;
    auto balancing = facts->balancing_cells;
    std::unordered_set<std::string> edited;
    if (!ApplyClockTreeEdits(candidate, projection, clock, index, tree, balancing, clone ? nullptr : &placement_undo, &edited, clone ? nullptr : &layout_undo)
        || (!peers.empty() && (edited.empty() || !apply_peers(candidate, projection, peers, index, balancing, edited)))
        || !(clone ? candidate.rebuildClockDAG() : placement_undo.rebuild(candidate))) {
      CTSLOG.warn(Loc::current(), "Unified optimization rejected physical edit batch: pass=", kCheckpoints[index], ", clock=", before.clock_name);
      return {};
    }
    // A replay of mutually cancelling edits can leave no physical delta.
    if (edited.empty() && !changes_objects && !row_repair) {
      return {};
    }
    if (row_repair) {
      std::vector<LocalLegalization::CellPlacement> generated;
      for (const auto& node : tree.nodes()) {
        if (node.active && node.generated && node.driverData().placement)
          generated.push_back(*node.driverData().placement);
      }
      if (!row_repair->stage(candidate, generated)) {
        CTSLOG.info(Loc::current(), "Clock repair rejected conflicting row reservations: clock=", before.clock_name);
        return {};
      }
    }
    EditCounts edits{tree.edits(), track_sizing_edits ? tree.sizingEdits() : 0U};
    proposed.reset();
    auto dirty = edited;
    if (!ClockLayoutProjection::refreshNetGeometry(projection, candidate, clone ? retained_design.get() : nullptr, &dirty, &edited,
                                                   clone ? nullptr : &layout_undo)
             .ok()
        || !verifyPlacement(candidate, manager.getWrapper()).valid) {
      return {};
    }
    auto previous_balancing = std::exchange(facts->balancing_cells, std::move(balancing));
    ScopedFastStaContext next_context;
    std::vector<bool> rechecked;
    auto retained_loads = full_track_loads(*retained);
    auto next = collect(manager, candidate, projection, *facts, next_context, retained_context.id(), &dirty, &*retained, &retained_loads, &rechecked);
    ClockPlacementJournal repair_undo;
    ClockLayoutJournal repair_layout_undo;
    const bool cleanup = checkpoint == Checkpoint::kDelayReduction || checkpoint == Checkpoint::kPowerAreaRecovery || checkpoint == Checkpoint::kPolish;
    // A rejected single edit has no independent work to salvage.
    // Keep its rollback and sizing accounting atomic.
    const bool filterable = replay && (!replaying || retain_replay) && !captured.empty();
    if (cleanup && !filterable && edits.physical > 1U && next && before.violations.total() == 0U && (*next)[clock].violations.total() != 0U
        && before.clock_paths.size() == (*next)[clock].clock_paths.size()) {
      const auto& measured = (*next)[clock];
      std::vector<NodeId> targets;
      // A changed driver can perturb slew beyond the edited geometry.
      // Include measured violations downstream of dirty nets as well.
      for (const auto id : measured.violations.violating_nodes) {
        for (auto driver = id; driver != kNoNode; driver = measured.branches[driver].parent) {
          const auto& branch = measured.branches[driver];
          if (branch.driver() && dirty.contains(branch.netName())) {
            targets.push_back(id);
            break;
          }
        }
      }
      if (!targets.empty()) {
        std::optional<icts::StageTimingModel> repair_timing;
        auto repair_environment = makeClockEnvironment(*facts, measured, repair_timing);
        repair_environment.checkpoint = Checkpoint::kElectricalClosure;
        repair_environment.preserve_closure_depth = true;
        repair_environment.placement = environment.placement;
        ClockTreeModel repair(repair_environment, measured.branches, area_ceiling);
        // Branch ids belong to the measured topology. Keep the retained
        // checkpoint's slack floors even when a candidate changed those ids.
        if (checkpoint == Checkpoint::kDelayReduction && before.sharedBoundary()) {
          const auto floor = MeasureClockWns(*retained);
          const auto current = MeasureClockWns(*next);
          std::vector<ClockPathBudget> active, baseline;
          for (std::size_t i = 0; i < measured.clock_paths.size(); ++i) {
            const auto& path = measured.clock_paths[i];
            const auto& original = before.clock_paths[i];
            const bool hold = path.kind == FastStaTimingCheckKind::kHold;
            if (path.late != kNoNode && original.late != kNoNode
                && (original.timing.slack_ns <= (hold ? floor.hold : floor.setup) + kTimingEpsilonNs
                    || path.timing.slack_ns <= (hold ? current.hold : current.setup) + kTimingEpsilonNs)) {
              active.push_back(path);
              baseline.push_back(original);
            }
          }
          repair.protectClockPaths(active, facts->environment.target_ns, {}, baseline);
          CTSLOG.info(Loc::current(), "Clock cleanup WNS witnesses: clock=", before.clock_name, ", checks=", active.size());
        } else {
          repair.protectClockPaths(measured.clock_paths, facts->environment.target_ns, {}, before.clock_paths);
        }
        RepairClockDrv(repair, targets, true);
        const auto failures = measured.violations.total();
        if (repair.changed()) {
          if (!clone && repair.hasTopologyEdits()
              && std::ranges::any_of(repair.nodes(), [](const Branch& node) { return node.new_buffer ? node.active : !node.active; })) {
            clone = candidate.clone(Design::ClockGraphClone::kDeferRebuild);
            cloned_layout = projection;
          }
          auto& repaired = clone ? *clone : candidate;
          auto& routed = clone ? cloned_layout : projection;
          std::unordered_set<std::string> repaired_nets;
          std::unordered_set<std::string> repair_dirty;
          auto* journal = clone ? nullptr : &repair_layout_undo;
          if (!ApplyClockTreeEdits(repaired, routed, clock, index, repair, facts->balancing_cells, clone ? nullptr : &repair_undo, &repaired_nets, journal)
              || !(clone ? repaired.rebuildClockDAG() : repair_undo.rebuild(repaired))
              || !ClockLayoutProjection::refreshNetGeometry(routed, repaired, nullptr, &repair_dirty, &repaired_nets, journal).ok()
              || !verifyPlacement(repaired, manager.getWrapper()).valid) {
            facts->balancing_cells = std::move(previous_balancing);
            return {};
          }
          repair_dirty.insert(repaired_nets.begin(), repaired_nets.end());
          if (!repair_dirty.empty()) {
            edits.physical += repair.edits();
            if (track_sizing_edits) {
              edits.sizing += repair.sizingEdits();
            }
            // Propagate from the already verified proposal, not from the
            // earlier retained tree. Accumulate affected scopes across both
            // measurements for the final comparison with the retained tree.
            if (next_context.id()) {
              auto prior_context = std::move(next_context);
              auto prior = std::move(*next);
              retained_loads = full_track_loads(prior);
              next = collect(manager, repaired, routed, *facts, next_context, prior_context.id(), &repair_dirty, &prior, &retained_loads, &rechecked);
            } else {
              dirty.insert(repair_dirty.begin(), repair_dirty.end());
              next.reset();
              next = collect(manager, repaired, routed, *facts, next_context, retained_context.id(), &dirty, &*retained, &retained_loads, &rechecked);
            }
          }
        }
        CTSLOG.info(Loc::current(), "Clock checkpoint electrical cleanup: clock=", before.clock_name, ", pass=", kCheckpoints[index],
                    ", targets=", targets.size(), ", edits=", repair.edits(), ", before=", failures, ", measured=", next.has_value(),
                    ", after=", next ? (*next)[clock].violations.total() : failures);
      }
    }
    const auto& rc = facts->routing->rc();
    const double track_delay_ns
        = environment.timing && rc.dbu_per_um > 0 ? environment.timing->bufferedDelayPerUm() * facts->routing->minimumRoutePitchDbu() / rc.dbu_per_um : 0.0;
    std::vector<std::size_t> failed_checks;
    std::vector<DelayConflict> conflicts;
    bool keep
        = next && (!require_count_drop || (*next)[clock].violations.total() < before.violations.total())
          && acceptClock(checkpoint, before, (*next)[clock], area_ceiling, facts->environment.target_ns, rc, track_delay_ns, environment.padding_depth_limit,
                         rejected_slack, filterable ? &failed_checks : nullptr, &conflicts, padding_bound, scope == TrialScope::kDepthRelief);
    if (next && !preserves_setup(checkpoint, *next)) {
      if (witnesses && witnesses->empty()) {
        *witnesses = setup_witnesses(before, (*next)[clock], MeasureClockWns(*retained).setup);
      }
      keep = false;
    }
    if (keep && compact_repaired_trunks) {
      const auto& compacted = (*next)[clock];
      keep = compacted.endpoints.generated_depth == before.endpoints.generated_depth && compacted.late_rise_sinks == before.late_rise_sinks
             && compacted.late_rise_sum_ns <= before.late_rise_sum_ns + before.late_rise_sinks * kTimingEpsilonNs
             && compacted.endpoints.latest() <= before.endpoints.latest() + kTimingEpsilonNs;
    }
    if (keep) {
      // Shared clock nets are frozen by the editor. Observed foreign
      // changes still have to preserve electrical and directed path safety.
      for (std::size_t other = 0; other < next->size(); ++other) {
        if (!peers.empty() && !peers[other].nodes.empty()) {
          const auto& peer = peers[other];
          keep = keep
                 && acceptClock(checkpoint, (*retained)[other], (*next)[other], peer.ceiling, facts->environment.target_ns, rc, peer.track_delay,
                                peer.padding_limit, nullptr, nullptr, nullptr, padding_bound);
        } else if (other != clock && rechecked[other]) {
          const auto& previous = (*retained)[other];
          const auto& after = (*next)[other];
          keep = keep
                 && (checkpoint == Checkpoint::kElectricalClosure || previous.violations.total() != 0U
                         ? PreservesMaterializedElectrical(previous, after)
                         : acceptClock(checkpoint == Checkpoint::kSkewBalance ? Checkpoint::kPolish : checkpoint, previous, after, previous.area_um2,
                                       facts->environment.target_ns, rc, track_delay_ns, std::nullopt, nullptr, nullptr, nullptr, padding_bound));
        }
      }
      const bool final_checkpoint = checkpoint == Checkpoint::kPolish && final_timing != nullptr;
      if (keep && !preserves_hold(clone ? *clone : candidate, clone ? cloned_layout : projection, next_context, final_checkpoint ? &polish_timing : nullptr)) {
        CTSLOG.info(Loc::current(), "Clock checkpoint gate check rejected: pass=", kCheckpoints[index], ", clock=", before.clock_name);
        keep = false;
      }
    }
    if (checkpoint == Checkpoint::kElectricalClosure && next) {
      // A cap repair can expose a new slew limit on the same driver.
      // Replay with that driver targeted again, without ever committing
      // the intermediate violation or relying on cloned node indices.
      const auto& measured = (*next)[clock];
      if (!keep && exposed && exposed->empty() && measured.violations.cap < before.violations.cap && measured.violations.slew > before.violations.slew) {
        std::set<std::string> nets;
        for (const auto& v : measured.violations.diagnostics) {
          if (v.kind == "slew" || v.kind == "projected_slew")
            nets.emplace(v.net);
        }
        for (auto id : before.violations.violating_nodes) {
          if (nets.contains(std::string{before.branches[id].netName()}))
            exposed->push_back(id);
        }
      }
      if (before.violations.total() == 0U && measured.violations.total() != 0U) {
        CTSLOG.info(Loc::current(), "Clock compaction rejected: clock=", before.clock_name, ", native_drvs=", measured.native_violations[0], "/",
                    measured.native_violations[1], "/", measured.native_violations[2], ", projected_drvs=", measured.full_track_violations, "/",
                    measured.projected_slew_violations);
      }
      CTSLOG.info(Loc::current(), "Materialized DRV repair: round=", repair_round, ", before=", before.violations.total(),
                  ", after=", (*next)[clock].violations.total(), ", edits=", edits.physical, ", retained=", keep);
    }
    if (next && !keep && checkpoint != Checkpoint::kElectricalClosure) {
      const auto& after = (*next)[clock];
      CTSLOG.info(Loc::current(), "Clock checkpoint measurement rejected: pass=", kCheckpoints[index], ", clock=", before.clock_name,
                  ", native_drvs=", after.native_violations[0], "/", after.native_violations[1], "/", after.native_violations[2],
                  ", projected_drvs=", after.full_track_violations, "/", after.projected_slew_violations, ", depth_before=", before.endpoints.generated_depth,
                  ", depth_after=", after.endpoints.generated_depth, ", latest_before_ns=", before.endpoints.latest(),
                  ", latest_after_ns=", after.endpoints.latest(),
                  ", mean_before_ns=", before.late_rise_sum_ns / std::max<std::size_t>(1U, before.late_rise_sinks),
                  ", mean_after_ns=", after.late_rise_sum_ns / std::max<std::size_t>(1U, after.late_rise_sinks), ", area_ceiling_um2=", area_ceiling,
                  ", area_after_um2=", after.area_um2);
    }
    CTSLOG.info(Loc::current(), "Clock checkpoint transaction: pass=", kCheckpoints[index], ", clock=", before.clock_name, ", edits=", edits.physical,
                ", accepted=", keep);
    if (!keep) {
      if (reduced && replaying && !retain_replay && next && !conflicts.empty()) {
        const auto offered = replay->size();
        ExcludeRefinementCulprits(*replay, before, (*next)[clock], before.endpoints.latest() + kTimingEpsilonNs, std::numeric_limits<double>::infinity(), false,
                                  facts->environment.target_ns, {}, conflicts);
        *reduced = !replay->empty() && replay->size() < offered;
        CTSLOG.info(Loc::current(), "Clock delay conflict filter: clock=", before.clock_name, ", witnesses=", conflicts.size(),
                    ", excluded=", offered - replay->size());
      }
      if (filterable && next) {
        const auto offered = captured.size();
        // Use the actual checkpoint witnesses. A local fork proxy can
        // exclude legal edits even when the routed slack is preserved.
        ExcludeRefinementCulprits(captured, before, (*next)[clock], before.endpoints.latest() + kTimingEpsilonNs, std::numeric_limits<double>::infinity(),
                                  false, facts->environment.target_ns, failed_checks, conflicts, filtersRecovery(checkpoint));
        if (captured.size() < offered) {
          CTSLOG.info(Loc::current(), "Clock filtered proposal: clock=", before.clock_name, ", captured=", offered, ", excluded=", offered - captured.size());
          if (retain_replay && reduced) {
            *reduced = !captured.empty();
          }
          *replay = std::move(captured);
        }
      }
      facts->balancing_cells = std::move(previous_balancing);
      return {};
    }
    if (stall != nullptr && stall->dirty_nets != nullptr) {
      *stall->dirty_nets = dirty;
    }
    if (row_repair) {
      row_repair->commit(*placement_cache);
      facts->environment.placement = placement_cache->preparedOccupied(manager.getWrapper());
    }
    repair_undo.commit();
    repair_layout_undo.commit();
    placement_undo.commit();
    layout_undo.commit();
    if (clone) {
      retained_design = std::move(clone);
      layout = std::move(cloned_layout);
    }
    record_area(checkpoint, clock, before, (*next)[clock]);
    if (checkpoint == Checkpoint::kDelayReduction) {
      coupling_committed[clock] = coupled;
      for (std::size_t i = 0; i < peers.size(); ++i) {
        const auto& peer = peers[i];
        if (peer.nodes.empty())
          continue;
        record_area(checkpoint, i, (*retained)[i], (*next)[i]);
        clock_optimized[i] = true;
        coupling_committed[i] = peer.coupled;
        edits.physical += peer.edits.physical;
        edits.sizing += peer.edits.sizing;
        CTSLOG.info(Loc::current(), "Clock checkpoint transaction: pass=", kCheckpoints[index], ", clock=", (*retained)[i].clock_name,
                    ", edits=", peer.edits.physical, ", accepted=1, batched=1");
      }
    }
    retained = std::move(next);
    retained_context = std::move(next_context);
    clock_optimized[clock] = true;
    return edits;
  };
  // Build each clock against the same retained placement, then validate
  // the union. A conflict never mutates the incumbent or its timing context.
  // Only a strict subset with a newly measured secondary-group conflict
  // may be retried. Never regenerate or repeat a deterministic proposal.
  const auto try_filtered = [&](Checkpoint checkpoint, std::size_t clock, std::size_t round, std::span<const double> reserve, LateSubtreeSearch* search,
                                std::vector<ClockTreeEdit>& replay, std::vector<ClockPathBudget>& witnesses, std::span<const Proposal> peers = {}) {
    bool reduced = false;
    auto result
        = try_clock(checkpoint, clock, round, reserve, nullptr, TrialScope::kFull, nullptr, false, search, &replay, nullptr, &witnesses, &reduced, peers);
    if (reduced) {
      result = try_clock(checkpoint, clock, round, reserve, nullptr, TrialScope::kFull, nullptr, false, search, &replay, nullptr, &witnesses, nullptr, peers);
    }
    return result;
  };
  struct DelayRetry
  {
    std::vector<ClockTreeEdit> journal;
    std::vector<ClockPathBudget> witnesses;
  };
  const auto try_batch = [&](Checkpoint checkpoint, std::vector<bool>& handled, std::vector<DelayRetry>& pending) -> EditCounts {
    const bool closure = checkpoint == Checkpoint::kElectricalClosure;
    const auto count = retained->size();
    const auto index = static_cast<unsigned>(checkpoint);
    const auto eligible = [&](const ClockEvalState& state) {
      const bool legal = state.violations.total() == 0U;
      return closure ? !legal || (state.independent_routes && facts->routing->hasTrackPromotion()) : legal;
    };
    if (std::ranges::count_if(*retained, eligible) < 2) {
      return {};
    }
    std::vector<Proposal> proposals(count);
    std::vector<bool> completed(count);
    for (std::size_t i = 0; i < count; ++i) {
      const auto& state = (*retained)[i];
      if (!eligible(state)) {
        continue;
      }
      const bool filter = !closure && state.sharedBoundary() && checkpoint != Checkpoint::kSkewBalance;
      std::vector<ClockTreeEdit> journal;
      LateSubtreeSearch search;
      try_clock(checkpoint, i, 1U, {}, nullptr, TrialScope::kFull, nullptr, false, &search, filter ? &journal : nullptr, &proposals[i]);
      completed[i] = proposals[i].nodes.empty() && state.violations.total() == 0U;
    }
    // Recovery can expose a second, independent conflict after the
    // first filter. Each replay must remove edits from the last journal.
    const unsigned replay_limit = filtersRecovery(checkpoint) ? 2U : 1U;
    unsigned replay_round = 0U;
    for (;;) {
      const bool replaying = replay_round != 0U;
      const bool can_filter = replay_round < replay_limit;
      const auto active = std::ranges::count_if(proposals, [](const Proposal& p) { return !p.nodes.empty(); });
      if (active == 0) {
        handled = completed;
        return {};
      }
      auto candidate = retained_design->clone(Design::ClockGraphClone::kDeferRebuild);
      auto projection = layout;
      auto balancing = facts->balancing_cells;
      std::unordered_set<std::string> edited;
      if (!apply_peers(*candidate, projection, proposals, index, balancing, edited)) {
        return {};
      }
      auto dirty = edited;
      if (!candidate->rebuildClockDAG() || !ClockLayoutProjection::refreshNetGeometry(projection, *candidate, retained_design.get(), &dirty, &edited).ok()
          || !verifyPlacement(*candidate, manager.getWrapper()).valid) {
        CTSLOG.info(Loc::current(), "Clock batch isolated: pass=", kCheckpoints[index], ", reason=placement_or_geometry");
        return {};
      }
      auto loads = full_track_loads(*retained);
      std::vector<bool> checked;
      ScopedFastStaContext routes;
      std::swap(balancing, facts->balancing_cells);
      auto next = collect(manager, *candidate, projection, *facts, routes, retained_context.id(), &dirty, &*retained, &loads, &checked);
      std::swap(balancing, facts->balancing_cells);
      if (!next) {
        return {};
      }
      const bool setup_safe = preserves_setup(checkpoint, *next);
      const double floor = setup_safe ? 0.0 : MeasureClockWns(*retained).setup;
      std::vector<std::vector<ClockPathBudget>> witnesses(count);
      std::vector<bool> rejected(count);
      std::vector<std::vector<ClockTreeEdit>> retries(count);
      std::size_t failures = 0U;
      const double batch_effective_target = std::max(facts->environment.target_ns, facts->environment.unit_buffer_delay_ns);
      for (std::size_t i = 0; i < count; ++i) {
        auto& p = proposals[i];
        const auto& before = (*retained)[i];
        const auto& after = (*next)[i];
        if (p.nodes.empty()) {
          if (checked[i]
              && !(closure || before.violations.total() != 0U ? PreservesMaterializedElectrical(before, after)
                                                              : acceptClock(checkpoint == Checkpoint::kSkewBalance ? Checkpoint::kPolish : checkpoint, before,
                                                                            after, before.area_um2, facts->environment.target_ns, facts->routing->rc(), 0.0,
                                                                            std::nullopt, nullptr, nullptr, nullptr, batch_effective_target))) {
            return {};
          }
          continue;
        }
        if (!setup_safe) {
          witnesses[i] = setup_witnesses(before, after, floor);
        }
        std::vector<std::size_t> failed;
        std::vector<DelayConflict> conflicts;
        if (acceptClock(checkpoint, before, after, p.ceiling, facts->environment.target_ns, facts->routing->rc(), p.track_delay, p.padding_limit, nullptr,
                        !can_filter || p.journal.empty() ? nullptr : &failed, &conflicts, batch_effective_target)
            && witnesses[i].empty()) {
          continue;
        }
        rejected[i] = true;
        ++failures;
        CTSLOG.info(Loc::current(), "Clock batch rejected scope: pass=", kCheckpoints[index], ", clock=", before.clock_name, ", edits=", p.edits.physical,
                    ", violations=", after.violations.total(), ", native_drvs=", after.native_violations[0], "/", after.native_violations[1], "/",
                    after.native_violations[2], ", projected_drvs=", after.full_track_violations, "/", after.projected_slew_violations);
        if (can_filter && !p.journal.empty()) {
          const auto offered = p.journal.size();
          ExcludeRefinementCulprits(p.journal, before, after, before.endpoints.latest() + kTimingEpsilonNs, std::numeric_limits<double>::infinity(), false,
                                    facts->environment.target_ns, failed, conflicts, filtersRecovery(checkpoint));
          if (p.journal.size() < offered) {
            CTSLOG.info(Loc::current(), "Clock filtered proposal: clock=", before.clock_name, ", captured=", offered,
                        ", excluded=", offered - p.journal.size());
            retries[i] = std::move(p.journal);
          }
        }
      }
      CTSLOG.info(Loc::current(), "Clock checkpoint batch: pass=", kCheckpoints[index], ", edited_clocks=", active, ", rejected=", failures,
                  ", replay=", replay_round);
      if (failures != 0U) {
        next.reset();
        routes.reset();
        candidate.reset();
        for (std::size_t i = 0; i < count; ++i) {
          if (!rejected[i]) {
            continue;
          }
          const bool screened = !retries[i].empty() || !witnesses[i].empty();
          proposals[i] = {};
          const auto& before = (*retained)[i];
          if (can_filter && screened) {
            if (checkpoint == Checkpoint::kDelayReduction && before.sharedBoundary()) {
              // The single filtered transaction owns dirty-net cleanup. Do
              // not regenerate the initial proposal when the batch shrinks.
              pending[i] = {std::move(retries[i]), std::move(witnesses[i])};
            } else {
              try_clock(checkpoint, i, 1U, {}, nullptr, TrialScope::kFull, nullptr, false, nullptr, &retries[i], &proposals[i], &witnesses[i]);
            }
          }
          completed[i] = before.violations.total() == 0U;
          handled[i] = completed[i] && proposals[i].nodes.empty();
        }
        // Join a single screened clock and the surviving proposals in
        // the same routed measurement. Cleanup and both timing gates
        // run on the union. On failure the survivors are still isolated.
        const auto screened = [](const DelayRetry& retry) { return !retry.journal.empty() || !retry.witnesses.empty(); };
        if (!replaying && checkpoint == Checkpoint::kDelayReduction && std::ranges::count_if(pending, screened) == 1
            && std::ranges::any_of(proposals, [](const Proposal& p) { return !p.nodes.empty(); })) {
          const auto i = static_cast<std::size_t>(std::ranges::find_if(pending, screened) - pending.begin());
          auto retry = std::exchange(pending[i], DelayRetry{});
          const auto joint = try_filtered(checkpoint, i, 1U, {}, nullptr, retry.journal, retry.witnesses, proposals);
          CTSLOG.info(Loc::current(), "Clock joint delay replay: clock=", (*retained)[i].clock_name, ", accepted_edits=", joint.physical);
          if (joint.physical) {
            handled = completed;
            for (std::size_t j = 0; j < count; ++j) {
              if (!proposals[j].nodes.empty())
                handled[j] = true;
            }
            return joint;
          }
        }
        ++replay_round;
        continue;
      }
      if (!setup_safe || !preserves_hold(*candidate, projection, routes, checkpoint == Checkpoint::kPolish && final_timing ? &polish_timing : nullptr)) {
        return {};
      }
      EditCounts total;
      for (std::size_t i = 0; i < count; ++i) {
        const auto& p = proposals[i];
        if (p.nodes.empty()) {
          continue;
        }
        const auto& before = (*retained)[i];
        const auto& after = (*next)[i];
        record_area(checkpoint, i, before, after);
        if (checkpoint == Checkpoint::kDelayReduction) {
          coupling_committed[i] = p.coupled;
        }
        if (closure) {
          CTSLOG.info(Loc::current(), "Materialized DRV repair: round=1, before=", before.violations.total(), ", after=", after.violations.total(),
                      ", edits=", p.edits.physical, ", retained=1");
        }
        CTSLOG.info(Loc::current(), "Clock checkpoint transaction: pass=", kCheckpoints[index], ", clock=", before.clock_name, ", edits=", p.edits.physical,
                    ", accepted=1, batched=1");
        completed[i] = true;
        clock_optimized[i] = true;
        total.physical += p.edits.physical;
        total.sizing += p.edits.sizing;
      }
      handled = completed;
      facts->balancing_cells = std::move(balancing);
      retained_design = std::move(candidate);
      layout = std::move(projection);
      retained = std::move(next);
      retained_context = std::move(routes);
      return total;
    }
  };
  const auto refine_access = [&](Checkpoint checkpoint, std::size_t clock, std::size_t round) {
    std::vector<ClockTreeEdit> replay;
    auto edits = try_clock(checkpoint, clock, round, {}, nullptr, TrialScope::kPinAccess, nullptr, false, nullptr, &replay);
    if (!replay.empty()) {
      bool reduced = false;
      edits = try_clock(checkpoint, clock, round, {}, nullptr, TrialScope::kPinAccess, nullptr, false, nullptr, &replay, nullptr, nullptr, &reduced);
      if (reduced) {
        edits = try_clock(checkpoint, clock, round, {}, nullptr, TrialScope::kPinAccess, nullptr, false, nullptr, &replay);
      }
    }
    return edits;
  };
  const auto advance = [&](Checkpoint checkpoint) {
    const auto start_wns = checkpoint == Checkpoint::kDelayReduction ? MeasureClockWns(*retained) : ClockWns{};
    if (checkpoint == Checkpoint::kDelayReduction) {
      for (const auto& state : *retained) {
        const auto& limits = facts->path_limits;
        const auto source = std::ranges::find_if(limits, [&](const auto& entry) { return entry.first.first == state.clock_name; });
        if (source == limits.end() || source->second.checks.size() != state.clock_paths.size()) {
          continue;
        }
        const ClockPathBudget* worst = nullptr;
        for (const auto& path : state.clock_paths) {
          if (path.kind == FastStaTimingCheckKind::kSetup && path.late != kNoNode && (!worst || path.timing.slack_ns < worst->timing.slack_ns)) {
            worst = &path;
          }
        }
        if (worst) {
          const auto& check = source->second.checks[worst - state.clock_paths.data()];
          CTSLOG.info(Loc::current(), "Clock delay setup bound: clock=", state.clock_name, ", launch=", source->second.pins[check.late_pin],
                      ", capture=", source->second.pins[check.early_pin],
                      ", slack_at_zero_skew_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), worst->slack_at_zero_skew_ns,
                      ", slack_ns=", worst->timing.slack_ns);
        }
      }
    }
    Monitor monitor;
    std::vector<bool> handled(retained->size());
    std::vector<std::size_t> initial_violations;
    for (const auto& state : *retained) {
      initial_violations.push_back(state.violations.total());
    }
    std::vector<DelayRetry> pending(retained->size());
    auto edits = try_batch(checkpoint, handled, pending);
    for (std::size_t clock = 0; clock < retained->size(); ++clock) {
      const bool legal = (*retained)[clock].violations.total() == 0U;
      const bool closure = checkpoint == Checkpoint::kElectricalClosure;
      if (handled[clock] && legal) {
        auto& retry = pending[clock];
        if (!retry.journal.empty() || !retry.witnesses.empty()) {
          const auto accepted = try_filtered(checkpoint, clock, 1U, {}, nullptr, retry.journal, retry.witnesses);
          edits.physical += accepted.physical;
          edits.sizing += accepted.sizing;
        }
        if (closure && initial_violations[clock] && (*retained)[clock].independent_routes && facts->routing->hasTrackPromotion()) {
          const auto compacted = try_clock(checkpoint, clock, 1U, {}, nullptr, TrialScope::kCompactTrunks);
          edits.physical += compacted.physical;
          edits.sizing += compacted.sizing;
        }
        if (checkpoint == Checkpoint::kPolish && !(*retained)[clock].independent_routes && !combine_pin_access(clock)
            && facts->routing->hasPinAccessObstructions()) {
          const auto access = refine_access(checkpoint, clock, 1U);
          edits.physical += access.physical;
          edits.sizing += access.sizing;
        }
        continue;
      }
      if (legal && closure && (*retained)[clock].independent_routes && facts->routing->hasTrackPromotion()) {
        const auto accepted = try_clock(checkpoint, clock, 1U);
        edits.physical += accepted.physical;
        edits.sizing += accepted.sizing;
        continue;
      }
      if (closure == legal) {
        continue;
      }
      // Re-certify exposed electrical limits within this stage. Every
      // retained repair must reduce violation severity before another trial.
      // Bound consecutive equal-count excess-only rounds so structurally
      // unrepairable nets under fixed closure depth cannot spin for hundreds
      // of full-tree retries.
      constexpr std::size_t max_equal_count_electrical_rounds = 8U;
      std::size_t equal_count_steps = handled[clock] && initial_violations[clock] == (*retained)[clock].violations.total() ? 1U : 0U;
      std::size_t round = handled[clock] ? 2U : 1U;
      std::unordered_set<std::string> stalled_nets;
      TrialScope stalled_scope = TrialScope::kFull;
      const auto invalidate_stalled = [&](const std::unordered_set<std::string>& dirty_nets, const ClockEvalState& state) -> void {
        if (stalled_nets.empty() || dirty_nets.empty()) {
          return;
        }
        std::vector<std::pair<Point<int>, double>> edited_sites;
        for (const auto& branch : state.branches) {
          if (!branch.active || !branch.driver() || !dirty_nets.contains(branch.netName())) {
            continue;
          }
          const double radius = branch.driverData().placement ? 20.0 * static_cast<double>(branch.driverData().placement->geometry.height_dbu) : 50000.0;
          edited_sites.emplace_back(branch.driverData().output, radius);
        }
        for (NodeId id = 0; id < state.branches.size(); ++id) {
          const auto& branch = state.branches[id];
          if (!branch.active || !branch.driver() || !stalled_nets.contains(branch.netName())) {
            continue;
          }
          bool wake = dirty_nets.contains(branch.netName());
          if (!wake && branch.parent != kNoNode) {
            const auto& parent = state.branches[branch.parent];
            wake = dirty_nets.contains(parent.netName()) || std::ranges::any_of(parent.driverData().children, [&](NodeId sibling) -> bool {
                     return state.branches[sibling].driver() && dirty_nets.contains(state.branches[sibling].netName());
                   });
          }
          if (!wake) {
            wake = std::ranges::any_of(branch.driverData().children, [&](NodeId child) -> bool {
              return state.branches[child].driver() && dirty_nets.contains(state.branches[child].netName());
            });
          }
          if (!wake) {
            const auto output = branch.driverData().output;
            wake = std::ranges::any_of(edited_sites, [&](const auto& site) -> bool { return ManhattanDbu(output, site.first) <= site.second; });
          }
          if (wake) {
            stalled_nets.erase(branch.netName());
          }
        }
      };
      for (; !closure || (*retained)[clock].violations.total() != 0U; ++round) {
        const auto& before = (*retained)[clock];
        const auto initial_count = before.violations.total();
        const double before_skew = before.endpoints.skew();
        const bool before_independent = before.independent_routes;
        // Exhausting the incremental budget requires a count drop on
        // the next transaction, including any retry with row movement.
        const bool require_count_drop = closure && equal_count_steps >= std::min(initial_count, max_equal_count_electrical_rounds);
        const bool calibrate = checkpoint == Checkpoint::kDelayReduction && !before.independent_routes && facts->routing->hasPinAccessObstructions();
        std::vector<double> rejected_slack;
        std::vector<NodeId> exposed;
        LateSubtreeSearch search;
        std::vector<ClockTreeEdit> replay;
        const bool filter = !closure && !before.independent_routes && before.has_fixed_subtree_boundary && checkpoint != Checkpoint::kSkewBalance;
        std::vector<ClockPathBudget> witnesses;
        std::unordered_set<std::string> round_stalled;
        std::unordered_set<std::string> round_dirty;
        if (closure && stalled_scope != TrialScope::kFull) {
          stalled_nets.clear();
          stalled_scope = TrialScope::kFull;
        }
        ElectricalStallState full_stall{&stalled_nets, &round_stalled, &round_dirty};
        auto accepted = try_clock(checkpoint, clock, round, {}, calibrate ? &rejected_slack : nullptr, TrialScope::kFull, closure ? &exposed : nullptr,
                                  require_count_drop, &search, filter ? &replay : nullptr, nullptr, &witnesses, nullptr, {}, closure ? &full_stall : nullptr);
        if (closure && accepted.physical > 0U) {
          stalled_nets.merge(round_stalled);
          invalidate_stalled(round_dirty, (*retained)[clock]);
        }
        if (!exposed.empty()) {
          stalled_nets.clear();
          accepted = try_clock(checkpoint, clock, round, {}, nullptr, TrialScope::kFull, &exposed, require_count_drop);
        }
        // Only after the vacancy-only pass stalls, try the same repair
        // with movable row neighbours. Score the complete transaction,
        // including the changed signal-pin locations, before committing.
        if (closure && !accepted.physical && placement_cache && retained_design->edit_constraints_resolved()) {
          if (stalled_scope != TrialScope::kRowRepair) {
            stalled_nets.clear();
            stalled_scope = TrialScope::kRowRepair;
          }
          round_stalled.clear();
          round_dirty.clear();
          ElectricalStallState row_stall{&stalled_nets, &round_stalled, &round_dirty};
          accepted = try_clock(checkpoint, clock, round, {}, nullptr, TrialScope::kRowRepair, nullptr, require_count_drop, nullptr, nullptr, nullptr, nullptr,
                               nullptr, {}, &row_stall);
          if (accepted.physical > 0U) {
            stalled_nets.merge(round_stalled);
            invalidate_stalled(round_dirty, (*retained)[clock]);
          }
        }
        // Only after all depth-preserving vacancy and row-neighbor repairs
        // stall with residual materialized DRVs, allow one relief stage on
        // the remaining violating nets when it strictly drops DRV count.
        if (closure && !accepted.physical && (*retained)[clock].violations.total() != 0U) {
          stalled_nets.clear();
          stalled_scope = TrialScope::kDepthRelief;
          accepted = try_clock(checkpoint, clock, round, {}, nullptr, TrialScope::kDepthRelief, nullptr, true);
        }
        if (!replay.empty() || !witnesses.empty()) {
          accepted = try_filtered(checkpoint, clock, round, rejected_slack, &search, replay, witnesses);
        } else if (!rejected_slack.empty()) {
          CTSLOG.info(Loc::current(), "Clock delay directed reserve: clock=", before.clock_name,
                      ", max_reserve_ps=", std::ranges::max(rejected_slack) * 1000.0);
          accepted = try_clock(checkpoint, clock, round, rejected_slack, nullptr, TrialScope::kFull, nullptr, false, &search);
        }
        edits.physical += accepted.physical;
        edits.sizing += accepted.sizing;
        const double skew_floor = std::max(facts->environment.target_ns, facts->environment.unit_buffer_delay_ns);
        const double pad_trigger = skew_floor + facts->environment.min_stage_delay_ns;
        const bool continue_reanchored_skew = checkpoint == Checkpoint::kSkewBalance && before_independent && accepted.physical != 0U && round < 3U
                                              && (*retained)[clock].endpoints.skew() > pad_trigger + kTimingEpsilonNs
                                              && (*retained)[clock].endpoints.skew() < before_skew - 0.05 * skew_floor;
        if ((!closure && !continue_reanchored_skew) || accepted.physical == 0U) {
          break;
        }
        if (!closure) {
          continue;
        }
        if ((*retained)[clock].violations.total() < initial_count) {
          equal_count_steps = 0U;
        } else {
          ++equal_count_steps;
        }
      }
      // Judge corner clearance on the retained tree. A rejected bulk
      // timing update must not discard otherwise safe pin-access moves.
      if (checkpoint == Checkpoint::kPolish && !(*retained)[clock].independent_routes && !combine_pin_access(clock)
          && facts->routing->hasPinAccessObstructions()) {
        const auto access = refine_access(checkpoint, clock, round);
        edits.physical += access.physical;
        edits.sizing += access.sizing;
      }
      if (closure && (*retained)[clock].violations.total() == 0U && (*retained)[clock].independent_routes && facts->routing->hasTrackPromotion()) {
        const auto compacted = try_clock(checkpoint, clock, round, {}, nullptr, TrialScope::kCompactTrunks);
        edits.physical += compacted.physical;
        edits.sizing += compacted.sizing;
      }
    }
    if (checkpoint == Checkpoint::kDelayReduction) {
      const auto after = MeasureClockWns(*retained);
      CTSLOG.info(Loc::current(), "Clock delay WNS retained: setup_wns_before_ns=", std::setprecision(std::numeric_limits<double>::max_digits10),
                  start_wns.setup, ", setup_wns_after_ns=", after.setup, ", hold_wns_before_ns=", start_wns.hold, ", hold_wns_after_ns=", after.hold,
                  ", gate_checks=", gate_checks.size());
    }
    accepted_edits.physical += edits.physical;
    accepted_edits.sizing += edits.sizing;
    report(*retained_design, *retained, checkpoint, monitor.getElapsedSeconds(), monitor.getCPUSeconds(), edits.physical, true);
    return edits;
  };
  const auto closure = advance(kCheckpointPlan.front());
  if (closure.physical != 0U) {
    cp1_timing.reset();
  }
  // Legalize and certify the chain against CP1 before capturing the timing
  // frontier and directed checks used by delay reduction.
  if (allLegal(*retained) && before_gate_resizes != nullptr && placement_cache != nullptr && resized_clocks != nullptr) {
    if (const auto id = retained_context.id()) {
      manager.getFastSTA().extractClockProposalRoutes(*id, *retained_design, layout);
    }
    (void) Utility::releaseMemory();
    const auto certify_bypass
        = [&](const Design& candidate, const ClockLayout& projection, ScopedFastStaContext& routes, const std::unordered_set<std::string>& touched_nets) {
            auto measured = collect(manager, candidate, projection, *facts, routes, retained_context.id(), retained_context.id() ? &touched_nets : nullptr);
            if (measured && allLegal(*measured) && routes.id()) {
              manager.getFastSTA().extractClockProposalRoutes(*routes.id(), candidate, projection);
              return true;
            }
            return false;
          };
    FullTrackLoads cp1_loads;
    std::unordered_map<std::string_view, const Branch*> cp1_drivers;
    if (retained->size() == 1U) {
      const auto& branches = retained->front().branches;
      for (const auto& branch : branches) {
        if (branch.driver()) {
          cp1_drivers.emplace(branch.netName(), &branch);
          if (branch.driverData().full_track_trunk_load_pf > 0.0) {
            cp1_loads.emplace(branch.netName(), branch.driverData().full_track_trunk_load_pf);
          }
        }
      }
    }
    const auto certify_resize
        = [&](Design& candidate, ClockLayout& projection, ScopedFastStaContext& routes, const std::unordered_set<std::string>& touched_nets, bool& modified) {
            const auto* existing = retained_design->preexisting_clock_edits().gate_resizes.empty() && !cp1_loads.empty() ? &cp1_loads : nullptr;
            return certifyPreDelayGateResize(manager, candidate, projection, *facts, retained_context.id(), routes, touched_nets, modified, existing);
          };
    const auto supply_headroom = [&](std::string_view net) -> std::optional<double> {
      for (const auto& clock : *retained) {
        const auto driver = std::ranges::find_if(clock.branches, [&](const auto& branch) {
          return branch.driver() && branch.driverData().net.value() == net && branch.driverData().full_track_trunk_load_pf > 0.0;
        });
        if (driver != clock.branches.end()) {
          return driver->driverData().cap_limit_pf - driver->driverData().full_track_trunk_load_pf;
        }
      }
      return std::nullopt;
    };
    std::vector<ClockKey> clock_ids;
    for (const auto* clock : retained_design->get_clocks()) {
      clock_ids.emplace_back(clock->get_clock_name(), clock->get_clock_net_name());
    }
    std::optional<FastStaClockPathLimits> retained_paths;
    for (const auto& key : clock_ids) {
      const auto& [name, net] = key;
      if (const auto source = manager.getClockTimingContext(name, net)) {
        std::vector<ClockGateHoldCheck> checks;
        const auto supply_precheck = [&](std::span<const PreexistingInstEdit> edits) {
          if (cp1_drivers.empty() || !retained_design->preexisting_clock_edits().gate_resizes.empty()) {
            return true;
          }
          const auto& wrapper = manager.getWrapper();
          const auto& branches = retained->front().branches;
          for (const auto& edit : edits) {
            if (edit.placement_only) {
              continue;
            }
            const auto* pin = retained_design->findPin(edit.inst_name + "/" + edit.resize_input);
            if (pin == nullptr || pin->get_net() == nullptr) {
              continue;
            }
            const auto& supply = *pin->get_net();
            const auto found = cp1_drivers.find(supply.get_name());
            if (found == cp1_drivers.end() || supply.get_driver() == nullptr || !supply.get_ignore_loads().empty()
                || std::ranges::any_of(edits, [&](const auto& candidate) {
                     return supply.get_driver()->get_inst() != nullptr && supply.get_driver()->get_inst()->get_name() == candidate.inst_name;
                   })) {
              continue;
            }
            const auto& driver = found->second->driverData();
            if (!driver.driver_cap_limit_pf || driver.children.size() != supply.get_loads().size()) {
              continue;
            }
            std::vector<ClockLoad> loads;
            loads.reserve(driver.children.size());
            for (std::size_t slot = 0U; slot < driver.children.size(); ++slot) {
              const auto& receiver = branches[driver.children[slot]];
              const auto* load_pin = supply.get_loads()[slot];
              auto kind = receiver.endpoint && !receiver.driver() ? LoadKind::kSinkFF : LoadKind::kBuiltBuffer;
              if (receiver.macro) {
                kind = LoadKind::kSinkMacro;
              }
              ClockLoad load{.kind = kind,
                             .access_geom = {.point = receiver.input, .pin_layers = receiver.inputData().input_layers.value()},
                             .pin_cap_pf = receiver.inputData().pin_cap_pf};
              const auto* inst = load_pin->get_inst();
              const auto changed = inst == nullptr ? edits.end() : std::ranges::find(edits, inst->get_name(), &PreexistingInstEdit::inst_name);
              if (changed != edits.end()) {
                const auto geometry = wrapper.queryCellMasterGeometry(changed->new_master);
                const auto oriented = geometry && changed->new_orientation ? geometry->oriented(*changed->new_orientation) : std::nullopt;
                const auto cap = wrapper.queryMasterPinCapacitance(changed->new_master, load_pin->get_name());
                if (!oriented || !oriented->signal_pin_offsets.contains(load_pin->get_name()) || !cap) {
                  break;
                }
                load.access_geom.point = changed->new_location + oriented->signal_pin_offsets.at(load_pin->get_name());
                load.access_geom.pin_layers = wrapper.queryPinRoutingLayers(changed->new_master, load_pin->get_name());
                load.pin_cap_pf = *cap;
              }
              loads.push_back(std::move(load));
            }
            if (loads.size() != driver.children.size()) {
              continue;
            }
            const auto route = facts->routing->measure(driver.output, loads, driver.output_layers.value());
            // The unchanged upstream driver's limit is an upper bound on
            // the net limit, which may also be tightened by a receiver.
            if (route && route->fullTrackLoadPf() > *driver.driver_cap_limit_pf) {
              CTSLOG.info(Loc::current(), "Clock gate local supply route exceeds limit: net=", supply.get_name(), ", limit_pf=", *driver.driver_cap_limit_pf,
                          ", full_track_pf=", route->fullTrackLoadPf());
              return false;
            }
          }
          return true;
        };
        if (ClockGateResize::run(manager.getWrapper(), manager.getFastSTA(), *source, manager.getTimingConstraints(), facts->environment.target_ns, name, net,
                                 retained_design, layout, retained_context, before_gate_resizes, placement_cache, certify_bypass, facts->balancing_cells,
                                 certify_resize, &checks, clock_ids.size() == 1U ? &retained_paths : nullptr, supply_headroom, std::exchange(cp1_timing, {}),
                                 supply_precheck)
            != 0U) {
          gate_checks.emplace(key, std::move(checks));
        }
      }
    }
    // Gate search is the last consumer of the named input footprints
    // and their spatial index. The optimizer owns the prepared rows;
    // final validation reloads its original instance facts on demand.
    placement_cache->releaseInputInstances();
    if (!gate_checks.empty()) {
      const auto memory = Utility::releaseMemory();
      CTSLOG.info(Loc::current(), "CTS after gate placement: rss_before_trim_mib=", memory.rss_before_mb, ", rss_after_trim_mib=", memory.rss_after_mb);
      decltype(facts->path_limits) resized_paths;
      ScopedFastStaContext resized_routes;
      if (retained_paths) {
        resized_paths.emplace(clock_ids.front(), std::move(*retained_paths));
        resized_routes = std::move(retained_context);
      } else {
        captureClockPaths(manager, *retained_design, layout, resized_paths, resized_routes);
      }
      auto previous_paths = std::exchange(facts->path_limits, std::move(resized_paths));
      ScopedFastStaContext resized_context;
      const std::unordered_set<std::string> unchanged_routes;
      auto resized
          = collect(manager, *retained_design, layout, *facts, resized_context, resized_routes.id(), resized_routes.id() ? &unchanged_routes : nullptr);
      if (resized && allLegal(*resized) && std::ranges::all_of(previous_paths, [&](const auto& entry) { return facts->path_limits.contains(entry.first); })) {
        retained = std::move(resized);
        retained_context = std::move(resized_context);
        // The timing frontier and directed checks are now owned by
        // the evaluated clock. Only the routes are reused by the next
        // proposal. Keep the independent fallback intact until commit.
        if (const auto id = retained_context.id()) {
          manager.getFastSTA().extractClockProposalRoutes(*id, *retained_design, layout);
        }
        std::vector<LocalLegalization::CellPlacement> relocated;
        for (const auto& [name, edit] : retained_design->preexisting_clock_edits().inst_edits) {
          if (edit.slot_width_dbu > 0)
            continue;
          const auto master = manager.getWrapper().queryCellMasterGeometry(edit.new_master);
          const auto pose = master && edit.new_orientation ? OrientClockCellGeometry(master->footprint, *edit.new_orientation) : std::nullopt;
          if (!pose)
            return makeFailureSummary("unified_opt_gate_footprint_unavailable");
          relocated.push_back({edit.new_location, *edit.new_orientation, *pose});
        }
        facts->environment.placement = LocalLegalization::reserveCellPlacements(facts->environment.placement, relocated);
        for (const auto& [key, checks] : gate_checks) {
          resized_clocks->push_back(key);
        }
        CTSLOG.info(Loc::current(), "Pre-CP2 clock gate sizing retained: clocks=", gate_checks.size());
      } else {
        retained_design = std::move(before_gate_resizes->design);
        layout = std::move(before_gate_resizes->layout);
        retained_context = std::move(before_gate_resizes->routes);
        facts->path_limits = std::move(previous_paths);
        gate_checks.clear();
        CTSLOG.warn(Loc::current(), "Pre-CP2 clock gate sizing could not refresh certified timing");
      }
    }
  }
  for (const auto checkpoint : std::span(kCheckpointPlan).subspan(1)) {
    advance(checkpoint);
  }
  CTSLOG.info(Loc::current(), "Retained row shifts: cells=", std::ranges::count_if(retained_design->preexisting_clock_edits().inst_edits, [](const auto& item) {
                return item.second.placement_only;
              }));
  if (!verifyPlacement(*retained_design, manager.getWrapper()).valid) {
    return makeFailureSummary("unified_opt_final_placement_invalid");
  }
  if (!gate_checks.empty()) {
    std::vector<PreexistingInstEdit> source_edits;
    for (const auto& [name, edit] : retained_design->preexisting_clock_edits().inst_edits) {
      if (edit.placement_only || !edit.resize_input.empty()) {
        source_edits.push_back(edit);
      }
    }
    placement_cache->releaseGenerated();
    if (!ValidateClockGateResizePlacements(*retained_design, manager.getWrapper(), source_edits, nullptr, placement_cache).valid) {
      return makeFailureSummary("unified_opt_final_gate_placement_invalid");
    }
    placement_cache->releaseInputInstances();
  }
  if (final_timing != nullptr) {
    if (polish_timing.id()) {
      *final_timing = std::move(polish_timing);
    } else if (!preserves_hold(*retained_design, layout, retained_context, final_timing)) {
      return makeFailureSummary("unified_opt_final_gate_hold_invalid");
    }
  }
  if (!gate_checks.empty()) {
    if (!writeCapacitance(statistics_dir / "clock_gate_resize_capacitance.tsv", *retained_design, layout, *retained)) {
      CTSLOG.warn(Loc::current(), "Clock gate resize full-track capacitance report unavailable");
    }
    for (const auto& clock : *retained) {
      reportCheckpointDepth(*retained_design, clock, "Clock gate resize certified");
      CTSLOG.info(Loc::current(), "Clock gate resize certified metrics: clock=", clock.clock_name, ", area_um2=", clock.area_um2,
                  ", DRVs=", clock.violations.cap, "/", clock.violations.slew, "/", clock.violations.fanout);
    }
  }
  ClockElectricalViolations electrical_violations;
  for (const auto& clock : *retained) {
    electrical_violations.cap += clock.violations.cap;
    electrical_violations.slew += clock.violations.slew;
    electrical_violations.fanout += clock.violations.fanout;
    electrical_violations.full_track += clock.full_track_violations;
  }
  const bool residual_drv = electrical_violations.total() != 0U;
  if (residual_drv) {
    reportResidualViolations(*retained);
    CTSLOG.error(Loc::current(), Logger::NonFatal{}, "ERROR: Final materialized clock DRVs: cap/slew/fanout=", electrical_violations.cap, "/",
                 electrical_violations.slew, "/", electrical_violations.fanout, ", full_track_violations=", electrical_violations.full_track,
                 ", continuing CTS synthesis commit and export");
  }
  auto clock_timing = reportOptimizationResult(*retained_design, *retained, initial_skews, facts->environment.target_ns);
  if (!writeCapacitance(statistics_dir / "clock_final_capacitance.tsv", *retained_design, layout, *retained)) {
    CTSLOG.warn(Loc::current(), "Unified optimization final capacitance report unavailable");
  }
  const auto optimized_clock_count = static_cast<std::size_t>(std::count(clock_optimized.begin(), clock_optimized.end(), true));
  const auto clock_count = retained->size();
  if (balancing_cells != nullptr) {
    *balancing_cells = std::move(facts->balancing_cells);
  }
  retained.reset();
  facts.reset();
  std::size_t archived_nets = 0U;
  if (final_routes != nullptr) {
    if (const auto id = retained_context.id()) {
      archived_nets = manager.getFastSTA().extractClockProposalRoutes(*id, *retained_design, layout);
    }
    *final_routes = std::move(retained_context);
  }
  const auto memory = Utility::releaseMemory();
  CTSLOG.info(Loc::current(), "CTS after optimization release: archived_nets=", archived_nets, ", rss_before_trim_mib=", memory.rss_before_mb,
              ", rss_after_trim_mib=", memory.rss_after_mb);
  return OptimizationSummary{
      .success = true,
      .optimized = true,
      .clock_count = clock_count,
      .optimized_clock_count = optimized_clock_count,
      .accepted_edit_count = accepted_edits.physical,
      .accepted_sizing_edit_count = track_sizing_edits ? std::optional{accepted_edits.sizing} : std::nullopt,
      .status = residual_drv ? "optimized_with_residual_drv" : "optimized",
      .reason = residual_drv ? "residual_drv=" + std::to_string(electrical_violations.cap) + "/" + std::to_string(electrical_violations.slew) + "/"
                                   + std::to_string(electrical_violations.fanout)
                             : "n/a",
      .clock_timing = std::move(clock_timing),
      .electrical_violations = electrical_violations,
  };
}

}  // namespace icts::optimization
