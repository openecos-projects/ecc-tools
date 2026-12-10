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

#include <omp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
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
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "utility/Utility.hh"

namespace icts::optimization {
namespace {

enum class Checkpoint : unsigned
{
  kInitial,
  kDelayReduction,
  kPowerAreaRecovery,
  kSkewBalance,
  kAreaBudgetedDelayReduction,
  kPostDelaySkewBalance,
  kFinalAreaRecovery,
  kPolish,
};

constexpr std::array<std::string_view, 8> kCheckpoints{
    "Initial", "DelayReduction", "PowerAreaRecovery", "SkewBalance", "SecondDelayReduction", "SecondSkewBalance", "FinalPowerAreaRecovery", "Polish"};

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
                       ScopedFastStaContext& routes) -> void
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
        = sta.captureAllClockPathLimits(sources.front(), input(owners.front()), routes.id(), captures, routes.id().has_value() ? nullptr : &routes);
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
             const std::vector<ClockEvalState>* previous = nullptr) -> std::optional<std::vector<ClockEvalState>>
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
  const auto report_collection = [&] {
    CTSLOG.info(Loc::current(), "Clock checkpoint collection: proposal_s=", proposal_s, ", ownership_s=", ownership_s,
                ", evaluation_s=", checkpoint_monitor.getElapsedSeconds() - proposal_s - ownership_s, ", rss_mib=", Utility::currentRssMb().value_or(0.0));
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
        result.push_back((*previous)[i]);
        continue;
      }
      if (!sta.selectClockScope(*batch.shared_context_id, i)) {
        CTSLOG.warn(Loc::current(), "Unified optimization checkpoint timing unavailable: clock=", clocks[i]->get_clock_name(),
                    ", reason=clock_scope_selection_failed");
        return std::nullopt;
      }
      const auto clock_slew_limits = ClockSlewLimitByEdge(manager.getConfig(), manager.getTimingConstraints(), clocks[i]->get_clock_name());
      auto eval_state = EvaluateClockState(design, *clocks[i], manager.getWrapper(), facts, sta, *batch.shared_context_id,
                                           manager.getConfig().get_clock_buf_tran(clocks[i]->get_clock_name()), clock_slew_limits, &ownership);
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
  std::size_t balancing_stages = 0U;
  double area = 0.0;
  const auto owners = design.get_clocks();
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    const auto& timing = clocks[i].endpoints;
    const auto& drv = clocks[i].violations;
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
                "/", drv.fanout, ", full_track_violations=", clocks[i].full_track_violations, ", cpu_s=", cpu);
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
    buffers += clocks[i].buffers;
    balancing_stages += padding;
    area += clocks[i].area_um2;
  }
  CTSLOG.info(Loc::current(), "Unified optimization total checkpoint=", index + 1U, ", pass=", kCheckpoints.at(index), ", retained=", retained,
              ", buffer_count=", buffers, ", area_um2=", area, ", balancing_stages=", balancing_stages, ", DRVs=", total.cap, "/", total.slew, "/",
              total.fanout, ", full_track_violations=", full_track_violations, ", edits=", edits, ", wall_s=", wall, ", cpu_s=", cpu);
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

auto reportCheckpointDepth(const Design& design, const ClockEvalState& clock) -> void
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
    CTSLOG.info(Loc::current(), "Unified optimization retained sink metrics: clock=", clock.clock_name, ", sink_depth_count=", count,
                ", depth_min=", sink_depths.front(), ", depth_p50=", sink_depths[count - count / 2U - 1U],
                ", depth_p90=", sink_depths[count - count / 10U - 1U], ", depth_max=", sink_depths.back(), ", late_rise_sinks=", clock.late_rise_sinks,
                ", late_rise_mean_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), clock.late_rise_sum_ns / clock.late_rise_sinks);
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
      if (branch.generated && std::ranges::any_of(branch.driverData().children, [&](auto child) { return branches[child].generated; })) {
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
  const auto placement = (cache == nullptr ? standalone : *cache).prepared(wrapper);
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
  CTSLOG.info(Loc::current(), "Unified optimization library margins: nominal_median_slew_ns=", stage->median_slew_ns,
              ", nominal_median_load_pf=", stage->median_load_pf, ", robust_slew_limit_ns=", stage->robust_slew_limit_ns,
              ", fastest_stage_delay_ns=", stage->fastest_delay_ns);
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

auto lateRiseSkew(const ClockEvalState& eval_state) -> std::optional<double>
{
  if (eval_state.late_rise_sinks == 0U) {
    return std::nullopt;
  }
  return eval_state.endpoints.max[2] - eval_state.endpoints.min[2];
}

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

auto isSkewBalance(Checkpoint checkpoint) -> bool
{
  return checkpoint == Checkpoint::kSkewBalance || checkpoint == Checkpoint::kPostDelaySkewBalance;
}

auto protectsClockPaths(Checkpoint checkpoint) -> bool
{
  return isSkewBalance(checkpoint) || checkpoint == Checkpoint::kPowerAreaRecovery || checkpoint == Checkpoint::kFinalAreaRecovery;
}

auto improvesSkewBalance(const ClockEvalState& before, const ClockEvalState& after, double target_ns) -> bool
{
  if (before.has_fixed_subtree_boundary && !PreservesEditableSubtreeSkew(before, after, target_ns)) {
    return false;
  }
  // After closing both edges, allow area recovery within the clock target
  // under the same per-edge arrival limits used by final area recovery.
  return AcceptSkewBalance(before, after) || AcceptEditableSubtreeSkewBalance(before, after, target_ns)
         || (before.endpoints.skew() <= target_ns && before.endpoints.acceptsFinalAreaRecovery(after.endpoints, target_ns, true)
             && PreservesMaterializedElectrical(before, after) && after.area_um2 < before.area_um2);
}

auto acceptClock(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double delay_area_budget, double delay_baseline,
                 double target_ns) -> bool
{
  if (checkpoint == Checkpoint::kAreaBudgetedDelayReduction) {
    return AcceptAreaBudgetedDelayReduction(before, after, delay_area_budget);
  }
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  if (!PreservesMaterializedElectrical(before, after) || from.valid != to.valid || from.endpoints != to.endpoints) {
    return false;
  }
  if (protectsClockPaths(checkpoint)) {
    if (before.has_fixed_subtree_boundary && !PreservesEditableSubtreeSkew(before, after, target_ns)) {
      return false;
    }
    if (before.clock_paths.size() != after.clock_paths.size()) {
      return false;
    }
    for (std::size_t i = 0; i < before.clock_paths.size(); ++i) {
      const auto& prev = before.clock_paths[i];
      const auto& next = after.clock_paths[i];
      if (prev.late == kNoNode) {
        continue;
      }
      if (next.late == kNoNode || !prev.preservesAtCheckpoint(next, target_ns)) {
        CTSLOG.info(Loc::current(), "Clock path budget rejected checkpoint=", static_cast<unsigned>(checkpoint) + 1U, ", clock=", before.clock_name,
                    ", late_pin=", before.branches[prev.late].input_pin.value(), ", early_pin=", before.branches[prev.early].input_pin.value(),
                    ", timing_available=", next.late != kNoNode, ", skew_before_ns=", prev.timing.skew_ns, ", skew_after_ns=", next.timing.skew_ns,
                    ", fork_bound_ns=", next.fork_bound_ns, ", slack_before_ns=", prev.timing.slack_ns, ", slack_after_ns=", next.timing.slack_ns,
                    ", target_ns=", target_ns);
        return false;
      }
    }
  }
  if (checkpoint == Checkpoint::kDelayReduction) {
    if (AcceptElectricalRepair(before, after)) {
      return true;
    }
    if (!from.preservesDelaySkewBudget(to)) {
      return false;
    }
  }
  if (checkpoint == Checkpoint::kPowerAreaRecovery) {
    const double area_delta = after.area_um2 - before.area_um2;
    if (area_delta < -1e-6) {
      return AcceptAreaRecovery(before, after, delay_baseline, target_ns);
    }
    if (area_delta > 1e-6 || to.skew() > from.skew() + kTimingEpsilonNs) {
      return false;
    }
  }
  if (checkpoint == Checkpoint::kFinalAreaRecovery) {
    if (AcceptFinalAreaRecovery(before, after, target_ns)) {
      return true;
    }
    if (after.area_um2 > before.area_um2 + 1e-6) {
      return false;
    }
  }
  if (isSkewBalance(checkpoint) && improvesSkewBalance(before, after, target_ns)) {
    return true;
  }
  if ((isSkewBalance(checkpoint) || checkpoint == Checkpoint::kPolish) && after.area_um2 > before.area_um2 + 1e-9) {
    return false;
  }
  return to.latest() <= from.latest() + kTimingEpsilonNs && (checkpoint < Checkpoint::kSkewBalance || to.skew() <= from.skew() + kTimingEpsilonNs);
}

auto accept(Checkpoint checkpoint, const std::vector<ClockEvalState>& before, const std::vector<ClockEvalState>& after,
            const std::vector<double>& delay_area_budget, const std::vector<double>& delay_baseline, double target_ns) -> bool
{
  bool improved_balance = false;
  for (std::size_t clock = 0; clock < before.size(); ++clock) {
    if (!acceptClock(checkpoint, before[clock], after[clock], delay_area_budget[clock], delay_baseline[clock], target_ns)) {
      return false;
    }
    improved_balance = improved_balance || (isSkewBalance(checkpoint) && improvesSkewBalance(before[clock], after[clock], target_ns));
  }
  return !isSkewBalance(checkpoint) || improved_balance;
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

auto filterRejectedEdits(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double target_ns, std::vector<ClockTreeEdit>& edits)
    -> void
{
  const auto& from = before.endpoints;
  double allowed_latest = from.latest() + kTimingEpsilonNs;
  double allowed_skew = from.skew() + kTimingEpsilonNs;
  if (checkpoint == Checkpoint::kFinalAreaRecovery && after.area_um2 < before.area_um2 - 1e-6) {
    // Match the materialized area-recovery allowance for trading reduced
    // skew for latency and for spending slack below the SDC skew target.
    allowed_latest = std::max(allowed_latest, from.latest() + from.skew() - after.endpoints.skew() - kTimingEpsilonNs);
    allowed_skew = std::max(from.skew(), target_ns) + kTimingEpsilonNs;
  }
  ExcludeRefinementCulprits(edits, before, after, allowed_latest, allowed_skew, protectsClockPaths(checkpoint), target_ns);
}

auto logRefinementRejection(Checkpoint checkpoint, std::string_view clock, const ClockEvalState& before, const ClockEvalState& after) -> void
{
  CTSLOG.info(Loc::current(), "Unified refinement rejected: checkpoint=", static_cast<unsigned>(checkpoint) + 1U, ", clock=", clock,
              ", area_delta_um2=", after.area_um2 - before.area_um2, ", latest_delta_ps=", (after.endpoints.latest() - before.endpoints.latest()) * 1000.0,
              ", skew_delta_ps=", (after.endpoints.skew() - before.endpoints.skew()) * 1000.0, ", DRVs=", after.violations.cap, "/", after.violations.slew, "/",
              after.violations.fanout);
}

auto makeClockEnvironment(const ClockOptContext& facts, const ClockEvalState& eval_state, std::optional<icts::StageTimingModel>& clock_timing) -> ClockOptEnv
{
  const auto slew_target_ns = eval_state.slew_target_ns;
  const auto& slew_limit_by_edge_ns = eval_state.slew_limit_by_edge_ns;
  auto environment = facts.environment;
  environment.clock_name = eval_state.clock_name;
  environment.electrical_limits = &facts.electrical_limits;
  environment.slew_target_ns = slew_target_ns;
  environment.slew_limit_by_edge_ns = slew_limit_by_edge_ns;
  const double effective_limit = std::min({slew_target_ns > 0.0 ? slew_target_ns : facts.environment.slew_limit_ns,
                                           slew_limit_by_edge_ns[0] > 0.0 ? slew_limit_by_edge_ns[0] : facts.environment.slew_limit_ns,
                                           slew_limit_by_edge_ns[1] > 0.0 ? slew_limit_by_edge_ns[1] : facts.environment.slew_limit_ns});
  if (effective_limit < facts.environment.slew_limit_ns) {
    clock_timing = icts::StageTimingModel::calibrate(facts.masters, facts.routing->rc(), facts.environment.cap_limit_pf, effective_limit);
    if (clock_timing) {
      environment.timing = &*clock_timing;
      const auto stage = icts::MeasureLibraryStageTiming(facts.masters, facts.environment.cap_limit_pf, effective_limit, &facts.routing->rc());
      if (stage) {
        environment.robust_slew_limit_ns = stage->robust_slew_limit_ns;
        environment.nominal_slew_ns = stage->median_slew_ns;
        environment.min_stage_delay_ns = stage->fastest_delay_ns;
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

auto confirmRefinements(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, ClockOptContext& facts,
                        ScopedFastStaContext& retained_context, Checkpoint checkpoint, const std::vector<ClockEvalState>& before,
                        const std::vector<ClockEvalState>& rejected, std::vector<std::vector<ClockTreeEdit>>& batches,
                        std::optional<std::vector<ClockEvalState>>& confirmed, bool track_sizing_edits, bool retained_projection_fresh,
                        std::vector<bool>* confirmed_clocks = nullptr) -> EditCounts
{
  constexpr unsigned max_confirmation_retries = 3U;
  const auto checkpoint_index = static_cast<unsigned>(checkpoint);
  const bool polish = checkpoint == Checkpoint::kPolish;
  const double target_ns = facts.environment.target_ns;
  EditCounts retained_edits;
  // Each clock is a transaction. Recheck previously retained clocks before
  // publishing another one, since the materialized design is shared.
  for (std::size_t clock_index = 0; clock_index < before.size(); ++clock_index) {
    auto& active = batches[clock_index];
    const auto initial_edits = active.size();
    const auto& eval_state = before[clock_index];
    const auto clock_name = retained_design->get_clocks()[clock_index]->get_clock_name();
    const bool initially_accepted = acceptClock(checkpoint, eval_state, rejected[clock_index], 0.0, 0.0, target_ns);
    if (!initially_accepted) {
      logRefinementRejection(checkpoint, clock_name, eval_state, rejected[clock_index]);
    }
    if (active.empty() || (!initially_accepted && initial_edits == 1U)) {
      continue;
    }
    const ClockEvalState* failure = &rejected[clock_index];
    std::optional<std::vector<ClockEvalState>> measured;
    for (unsigned retry = initially_accepted ? 0U : 1U; retry <= max_confirmation_retries; ++retry) {
      Monitor retry_monitor;
      const auto prior_edits = active.size();
      if (retry != 0U) {
        filterRejectedEdits(checkpoint, eval_state, failure == nullptr ? eval_state : *failure, target_ns, active);
      }
      const auto excluded = prior_edits - active.size();
      if (active.empty()) {
        CTSLOG.info(Loc::current(), "Unified refinement confirmation: checkpoint=", checkpoint_index + 1U, ", clock=", clock_name, ", retry=", retry,
                    ", initial_edits=", initial_edits, ", excluded_culprits=", excluded, ", remaining_edits=0, confirmed_edits=0, retained=0");
        break;
      }

      std::optional<icts::StageTimingModel> clock_timing;
      auto environment = makeClockEnvironment(facts, eval_state, clock_timing);
      ClockTreeModel tree(environment, eval_state.branches, polish ? eval_state.area_um2 : std::numeric_limits<double>::infinity());
      if (protectsClockPaths(checkpoint)) {
        tree.protectClockPaths(eval_state.clock_paths, target_ns);
      }
      if (track_sizing_edits) {
        tree.trackSizingEdits();
      }
      const auto baseline = tree.window();
      const auto remaining = active.size();
      std::vector<ClockTreeEdit> replayed;
      replayed.reserve(active.size());
      for (auto& saved_edit : active) {
        if (tree.replayEdit(saved_edit, &baseline)) {
          replayed.push_back(std::move(saved_edit));
        }
      }
      active = std::move(replayed);

      auto balancing = facts.balancing_cells;
      measured.reset();
      std::unique_ptr<Design> cloned;
      ClockLayout cloned_layout;
      ClockPlacementJournal placement_undo;
      ClockLayoutJournal layout_undo;
      ScopedFastStaContext measured_context;
      if (tree.changed()) {
        const bool changes_objects = tree.hasTopologyEdits() && std::ranges::any_of(tree.nodes(), [](const Branch& branch) {
                                       return branch.new_buffer ? branch.active : !branch.active;
                                     });
        const bool in_place = retained_projection_fresh && !changes_objects;
        if (!in_place) {
          cloned = retained_design->clone(Design::ClockGraphClone::kDeferRebuild);
          cloned_layout = layout;
        }
        auto& candidate = in_place ? *retained_design : *cloned;
        auto& candidate_layout = in_place ? layout : cloned_layout;
        const auto* previous_projection = retained_projection_fresh && !in_place ? retained_design.get() : nullptr;
        std::unordered_set<std::string> edited_nets;
        if (ApplyClockTreeEdits(candidate, candidate_layout, clock_index, checkpoint_index, tree, balancing, in_place ? &placement_undo : nullptr, &edited_nets,
                                in_place ? &layout_undo : nullptr)
            && (in_place ? placement_undo.rebuild(candidate) : candidate.rebuildClockDAG())) {
          auto dirty_rc_nets = edited_nets;
          if (ClockLayoutProjection::refreshNetGeometry(candidate_layout, candidate, previous_projection, &dirty_rc_nets,
                                                        retained_projection_fresh ? &edited_nets : nullptr, in_place ? &layout_undo : nullptr)
                  .ok()
              && (!polish || verifyPlacement(candidate, manager.getWrapper()).valid)) {
            auto old_balancing = std::exchange(facts.balancing_cells, std::move(balancing));
            measured = collect(manager, candidate, candidate_layout, facts, measured_context, retained_context.id(),
                               retained_projection_fresh ? &dirty_rc_nets : nullptr, confirmed ? &*confirmed : &before);
            balancing = std::exchange(facts.balancing_cells, std::move(old_balancing));
          }
        }
      }
      bool keep = measured.has_value();
      if (measured) {
        for (std::size_t i = 0; i < before.size(); ++i) {
          if (!acceptClock(checkpoint, before[i], (*measured)[i], 0.0, 0.0, target_ns)
              || (confirmed && !PreservesMaterializedElectrical((*confirmed)[i], (*measured)[i]))) {
            logRefinementRejection(checkpoint, retained_design->get_clocks()[i]->get_clock_name(), before[i], (*measured)[i]);
            keep = false;
          }
        }
      }
      CTSLOG.info(Loc::current(), "Unified refinement confirmation: checkpoint=", checkpoint_index + 1U, ", clock=", clock_name, ", retry=", retry,
                  ", initial_edits=", initial_edits, ", excluded_culprits=", excluded, ", remaining_edits=", remaining, ", replayed_edits=", tree.edits(),
                  ", confirmed_edits=", keep ? tree.edits() : 0U, ", retained=", keep,
                  ", area_recovered_um2=", measured && keep ? eval_state.area_um2 - (*measured)[clock_index].area_um2 : 0.0,
                  ", cpu_s=", retry_monitor.getCPUSeconds());
      if (keep) {
        retained_edits.physical += tree.edits();
        if (track_sizing_edits) {
          retained_edits.sizing += tree.sizingEdits();
        }
        if (confirmed_clocks != nullptr && tree.edits() > 0U) {
          (*confirmed_clocks)[clock_index] = true;
        }
        if (cloned) {
          retained_design = std::move(cloned);
          layout = std::move(cloned_layout);
        } else {
          placement_undo.commit();
          layout_undo.commit();
        }
        retained_projection_fresh = true;
        facts.balancing_cells = std::move(balancing);
        confirmed = std::move(measured);
        retained_context = std::move(measured_context);
        break;
      }
      failure = measured ? &(*measured)[clock_index] : nullptr;
      if (active.size() <= 1U) {
        break;
      }
    }
  }
  return retained_edits;
}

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
    ClockTreeModel tree(environment, measured[clock].branches);
    if (track_sizing_edits) {
      tree.trackSizingEdits();
    }
    RepairClockDrv(tree, measured[clock].violations.violating_nodes);
    if (!tree.changed()) {
      continue;
    }
    if (!ApplyClockTreeEdits(candidate, layout, clock, static_cast<unsigned>(Checkpoint::kAreaBudgetedDelayReduction), tree, facts.balancing_cells, nullptr,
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

auto runCheckpoint(Checkpoint checkpoint, ClockTreeModel& tree, double area_ceiling, std::string_view clock, bool skew_exceeds_target) -> void
{
  switch (checkpoint) {
    case Checkpoint::kDelayReduction:
      OptimizeClockDelay(tree, false, clock, static_cast<unsigned>(checkpoint) + 1U);
      break;
    case Checkpoint::kAreaBudgetedDelayReduction: {
      const auto sizing = skew_exceeds_target ? OptimizeClockDelay(tree, true, clock, static_cast<unsigned>(checkpoint) + 1U) : RecoverCouplingMargin(tree);
      const auto reduction_ps = std::chrono::duration<double, std::pico>(std::chrono::duration<double, std::nano>(sizing.sensitivity_reduced_ns)).count();
      CTSLOG.info(Loc::current(), "CP5 NLDM sizing: clock=", clock, ", funding_downsizes=", sizing.funding_downsizes,
                  ", freed_area_um2=", sizing.freed_area_um2, ", sensitivity_upsizes=", sizing.sensitivity_upsizes, ", spent_area_um2=", sizing.spent_area_um2,
                  ", coupling_sensitivity_reduced_ps=", reduction_ps);
      break;
    }
    case Checkpoint::kPowerAreaRecovery:
    case Checkpoint::kFinalAreaRecovery:
      RecoverClockArea(tree, checkpoint == Checkpoint::kFinalAreaRecovery);
      break;
    case Checkpoint::kSkewBalance:
    case Checkpoint::kPostDelaySkewBalance:
      BalanceClockSkew(tree, area_ceiling, clock, static_cast<unsigned>(checkpoint) + 1U);
      break;
    case Checkpoint::kPolish:
      RefineClockTree(tree);
      break;
    case Checkpoint::kInitial:
      break;
  }
}

enum class EditCeilingKind
{
  kUnbounded,
  kDelayAreaBudget,
  kRetainedArea,
};

struct CheckpointSpec
{
  Checkpoint checkpoint;
  bool capture_recovery_baseline;
  bool compute_delay_area_budget;
  bool skip_when_repair_consumed_delay_refresh;
  bool refine;
  bool require_excess_skew;
  EditCeilingKind ceiling;
  bool verify_placement;
  bool allow_electrical_repair;
};

constexpr std::array<CheckpointSpec, 7> kCheckpointPlan{{
    {
        .checkpoint = Checkpoint::kDelayReduction,
        .capture_recovery_baseline = false,
        .compute_delay_area_budget = false,
        .skip_when_repair_consumed_delay_refresh = false,
        .refine = false,
        .require_excess_skew = false,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = true,
    },
    {
        .checkpoint = Checkpoint::kPowerAreaRecovery,
        .capture_recovery_baseline = true,
        .compute_delay_area_budget = false,
        .skip_when_repair_consumed_delay_refresh = false,
        .refine = false,
        .require_excess_skew = false,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kSkewBalance,
        .capture_recovery_baseline = false,
        .compute_delay_area_budget = false,
        .skip_when_repair_consumed_delay_refresh = false,
        .refine = false,
        .require_excess_skew = false,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kAreaBudgetedDelayReduction,
        .capture_recovery_baseline = false,
        .compute_delay_area_budget = true,
        .skip_when_repair_consumed_delay_refresh = true,
        .refine = false,
        .require_excess_skew = false,
        .ceiling = EditCeilingKind::kDelayAreaBudget,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kPostDelaySkewBalance,
        .capture_recovery_baseline = false,
        .compute_delay_area_budget = false,
        .skip_when_repair_consumed_delay_refresh = false,
        .refine = false,
        .require_excess_skew = true,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kFinalAreaRecovery,
        .capture_recovery_baseline = false,
        .compute_delay_area_budget = false,
        .skip_when_repair_consumed_delay_refresh = false,
        .refine = true,
        .require_excess_skew = false,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kPolish,
        .capture_recovery_baseline = false,
        .compute_delay_area_budget = false,
        .skip_when_repair_consumed_delay_refresh = false,
        .refine = true,
        .require_excess_skew = false,
        .ceiling = EditCeilingKind::kRetainedArea,
        .verify_placement = true,
        .allow_electrical_repair = false,
    },
}};

auto resolveEditCeiling(EditCeilingKind kind, double delay_area_budget, double retained_area) -> double
{
  switch (kind) {
    case EditCeilingKind::kUnbounded:
      return std::numeric_limits<double>::infinity();
    case EditCeilingKind::kDelayAreaBudget:
      return delay_area_budget;
    case EditCeilingKind::kRetainedArea:
      return retained_area;
  }
  return std::numeric_limits<double>::infinity();
}

struct SkewBalanceClockInput
{
  double edit_ceiling = 0.0;
  bool exposed_within_target = true;
  bool ran = false;
};

struct RejectedSkewBalance
{
  std::size_t retained_revision;
  Checkpoint checkpoint;
  std::size_t edits;
  std::vector<SkewBalanceClockInput> clocks;
};

auto runsSkewBalance(bool require_excess_skew, bool measured_excess_skew, bool exposed_within_target) -> bool
{
  return !require_excess_skew || measured_excess_skew || !exposed_within_target;
}

auto reusesSkewBalanceRejection(const RejectedSkewBalance& rejection, const CheckpointSpec& stage, std::size_t retained_revision,
                                const std::vector<ClockEvalState>& retained, const std::vector<bool>& measured_excess_skew,
                                const std::vector<double>& delay_area_budget) -> bool
{
  if (rejection.retained_revision != retained_revision) {
    return false;
  }
  // The revision binds the whole batch to the same branches, measured path
  // budgets, layout and prepared STA state. On that input, the environment
  // and its effective skew target are deterministic for each clock.
  for (std::size_t clock = 0; clock < retained.size(); ++clock) {
    const auto& previous = rejection.clocks[clock];
    const auto run = runsSkewBalance(stage.require_excess_skew, measured_excess_skew[clock], previous.exposed_within_target);
    if (run != previous.ran || previous.edit_ceiling != resolveEditCeiling(stage.ceiling, delay_area_budget[clock], retained[clock].area_um2)) {
      return false;
    }
  }
  return true;
}

}  // namespace

auto ExceedsSkewTarget(const TimingWindow& endpoints, double target_ns) -> bool
{
  return endpoints.skew() > target_ns;
}

auto OptimizeClockTree(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, bool track_sizing_edits,
                       ScopedFastStaContext* final_routes, ClockPlacementCache* placement_cache) -> OptimizationSummary
{
  Monitor initial_monitor;
  if (!retained_design->get_clock_dag().is_valid() && !retained_design->rebuildClockDAG()) {
    return makeFailureSummary("unified_opt_inputs_unavailable");
  }
  // The complete input graph and clock-only proposal have separate timing
  // lifetimes. Capture directed budgets before creating optimization scratch.
  decltype(ClockOptContext::path_limits) path_limits;
  ScopedFastStaContext captured_routes;
  captureClockPaths(manager, *retained_design, layout, path_limits, captured_routes);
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
  if (std::ranges::any_of(*retained, [](const ClockEvalState& clock) { return clock.full_track_violations > 0U; })) {
    auto repair_design = retained_design->clone(Design::ClockGraphClone::kDeferRebuild);
    auto repair_layout = layout;
    auto old_balancing = facts->balancing_cells;
    std::unordered_set<std::string> repair_dirty_nets;
    const auto repair = repairMaterializedViolations(*repair_design, repair_layout, *facts, *retained, track_sizing_edits, repair_dirty_nets);
    ScopedFastStaContext repaired_context;
    auto repaired = repair && repair->physical != 0U && verifyPlacement(*repair_design, manager.getWrapper()).valid
                        ? collect(manager, *repair_design, repair_layout, *facts, repaired_context, retained_context.id(), &repair_dirty_nets)
                        : std::nullopt;
    bool improves = false;
    if (repaired && repaired->size() == retained->size()) {
      bool preserves = true;
      for (std::size_t clock = 0U; clock < retained->size(); ++clock) {
        const auto& before = (*retained)[clock];
        const auto& after = (*repaired)[clock];
        preserves = preserves && PreservesMaterializedElectrical(before, after) && before.endpoints.valid == after.endpoints.valid
                    && before.endpoints.endpoints == after.endpoints.endpoints;
        improves = improves || after.full_track_violations < before.full_track_violations || AcceptElectricalRepair(before, after);
      }
      improves = improves && preserves;
    }
    if (improves) {
      retained_design = std::move(repair_design);
      layout = std::move(repair_layout);
      retained = std::move(repaired);
      retained_context = std::move(repaired_context);
      accepted_edits = *repair;
    } else {
      facts->balancing_cells = std::move(old_balancing);
    }
    reportResidualViolations(*retained);
  }
  report(*retained_design, *retained, Checkpoint::kInitial, initial_monitor.getElapsedSeconds(), initial_monitor.getCPUSeconds(), accepted_edits.physical,
         true);
  std::vector<std::optional<double>> initial_skews;
  initial_skews.reserve(retained->size());
  std::ranges::transform(*retained, std::back_inserter(initial_skews), lateRiseSkew);
  const std::filesystem::path statistics_dir = manager.getConfig().get_statistics_dir();
  if (!writeCapacitance(statistics_dir / "clock_initial_capacitance.tsv", *retained_design, layout, *retained)) {
    CTSLOG.warn(Loc::current(), "Unified optimization initial capacitance report unavailable");
  }
  std::vector<double> delay_area_budget(retained->size());
  std::vector<double> recovery_footprint(retained->size());
  std::vector<double> delay_baseline(retained->size());
  std::vector<bool> skew_exceeds_target(retained->size(), false);
  bool repair_consumed_delay_refresh = false;
  std::vector<bool> clock_optimized(retained->size(), false);
  bool retained_projection_fresh = true;
  std::size_t retained_revision = 0U;
  std::optional<RejectedSkewBalance> rejected_skew_balance;
  for (const auto& stage : kCheckpointPlan) {
    const auto checkpoint = stage.checkpoint;
    Monitor monitor;
    const auto checkpoint_index = static_cast<unsigned>(checkpoint);
    if (stage.capture_recovery_baseline) {
      for (std::size_t clock = 0; clock < retained->size(); ++clock) {
        delay_baseline[clock] = (*retained)[clock].endpoints.latest();
        recovery_footprint[clock] = (*retained)[clock].area_um2;
      }
    }
    if (stage.compute_delay_area_budget) {
      for (std::size_t clock = 0; clock < retained->size(); ++clock) {
        // Size within the larger of the pre-recovery and post-balance footprints.
        delay_area_budget[clock] = std::max((*retained)[clock].area_um2, recovery_footprint[clock]);
        skew_exceeds_target[clock] = ExceedsSkewTarget((*retained)[clock].endpoints, facts->environment.target_ns);
      }
    }
    if (stage.skip_when_repair_consumed_delay_refresh && repair_consumed_delay_refresh) {
      CTSLOG.info(Loc::current(), "Unified optimization skipped second delay batch: refresh used for electrical repair");
      report(*retained_design, *retained, checkpoint, monitor.getElapsedSeconds(), monitor.getCPUSeconds(), 0U, true);
      continue;
    }
    const bool skew_balance = isSkewBalance(checkpoint) && !stage.refine && !stage.verify_placement && !stage.allow_electrical_repair;
    if (skew_balance && rejected_skew_balance
        && reusesSkewBalanceRejection(*rejected_skew_balance, stage, retained_revision, *retained, skew_exceeds_target, delay_area_budget)) {
      CTSLOG.info(Loc::current(), "Unified optimization reused skew rejection: checkpoint=", checkpoint_index + 1U,
                  ", source_checkpoint=", static_cast<unsigned>(rejected_skew_balance->checkpoint) + 1U, ", retained_revision=", retained_revision,
                  ", rejected_edits=", rejected_skew_balance->edits);
      report(*retained_design, *retained, checkpoint, monitor.getElapsedSeconds(), monitor.getCPUSeconds(), 0U, true);
      continue;
    }
    std::vector<SkewBalanceClockInput> skew_inputs(skew_balance ? retained->size() : 0U);
    bool stage_independent_names = true;
    const bool spatial_coupling = facts->routing->hasSpatialCoupling();
    std::vector<std::vector<ClockTreeEdit>> batches(stage.refine ? retained->size() : 0U);
    std::unique_ptr<Design> cloned_design;
    Design* candidate = nullptr;
    ClockPlacementJournal placement_undo;
    ClockLayoutJournal layout_undo;
    ClockLayout cloned_layout;
    ClockLayout* candidate_layout = nullptr;
    std::unordered_set<std::string> dirty_rc_nets;
    std::unordered_set<std::string> edited_placement_nets;
    auto balancing = facts->balancing_cells;
    EditCounts edits;
    std::vector<bool> clock_edited(retained->size(), false);
    bool materialized = true;
    std::chrono::steady_clock::duration clone_time{};
    std::chrono::steady_clock::duration apply_time{};
    const auto clone_candidate = [&] {
      const auto start = std::chrono::steady_clock::now();
      cloned_design = retained_design->clone(Design::ClockGraphClone::kDeferRebuild);
      cloned_layout = layout;
      placement_undo.rollback();
      layout_undo.rollback();
      candidate = cloned_design.get();
      candidate_layout = &cloned_layout;
      clone_time += std::chrono::steady_clock::now() - start;
    };
    const auto discard_candidate = [&] {
      placement_undo.rollback();
      layout_undo.rollback();
      cloned_design.reset();
      candidate = nullptr;
      candidate_layout = nullptr;
    };
    struct ClockProposal
    {
      std::optional<icts::StageTimingModel> timing;
      ClockOptEnv environment;
      std::optional<ClockTreeModel> tree;
      std::exception_ptr error;
    };
    std::vector<ClockProposal> proposals(retained->size());
    const auto prepare_proposal = [&](std::size_t clock) {
      const auto& eval_state = (*retained)[clock];
      const double edit_ceiling = resolveEditCeiling(stage.ceiling, delay_area_budget[clock], eval_state.area_um2);
      if (skew_balance) {
        skew_inputs[clock].edit_ceiling = edit_ceiling;
      }
      if (stage.require_excess_skew && !skew_exceeds_target[clock] && !spatial_coupling) {
        return;
      }
      auto& proposal = proposals[clock];
      auto& environment = proposal.environment;
      environment = makeClockEnvironment(*facts, eval_state, proposal.timing);
      environment.padding_skew_bound_ns = facts->environment.target_ns;
      auto& tree = proposal.tree.emplace(environment, eval_state.branches, edit_ceiling);
      if (protectsClockPaths(checkpoint)) {
        tree.protectClockPaths(eval_state.clock_paths, facts->environment.target_ns);
      }
      if (isSkewBalance(checkpoint) && spatial_coupling) {
        const double measured = tree.window().skew();
        const double exposed = tree.independentRouteSkew();
        const bool within_target = exposed <= environment.target_ns;
        if (skew_balance) {
          skew_inputs[clock].exposed_within_target = within_target;
        }
        if (!runsSkewBalance(stage.require_excess_skew, skew_exceeds_target[clock], within_target)) {
          proposal.tree.reset();
          return;
        }
        environment.target_ns = std::max(0.0, environment.target_ns - (exposed - measured));
        CTSLOG.info(Loc::current(), "Pre-route skew margin: clock=", eval_state.clock_name, ", measured_ns=", measured, ", exposed_ns=", exposed,
                    ", balancing_target_ns=", environment.target_ns);
      }
      if (track_sizing_edits) {
        tree.trackSizingEdits();
      }
      if (stage.refine) {
        tree.captureEdits();
      }
      if (skew_balance) {
        skew_inputs[clock].ran = true;
      }
      const auto proposal_started = std::chrono::steady_clock::now();
      runCheckpoint(checkpoint, tree, edit_ceiling, retained_design->get_clocks()[clock]->get_clock_name(), skew_exceeds_target[clock]);
      CTSLOG.info(Loc::current(), "Clock checkpoint model: checkpoint=", checkpoint_index + 1U, ", clock=", eval_state.clock_name,
                  ", proposal_s=", std::chrono::duration<double>(std::chrono::steady_clock::now() - proposal_started).count());
      const auto& path_work = tree.clockPathWork();
      if (path_work.trials > 0U) {
        CTSLOG.info(Loc::current(), "Clock path trial work: checkpoint=", checkpoint_index + 1U, ", clock=", eval_state.clock_name,
                    ", trials=", path_work.trials, ", selected_checks=", path_work.checks,
                    ", selection_s=", std::chrono::duration<double>(path_work.selection).count(),
                    ", verification_s=", std::chrono::duration<double>(path_work.verification).count());
      }
      if (!tree.changed()) {
        proposal.tree.reset();
      }
    };
    constexpr std::size_t parallel_branch_threshold = 1024U;
    std::vector<std::size_t> small_clocks;
    const auto build_proposal = [&](std::size_t clock) {
      try {
        prepare_proposal(clock);
      } catch (...) {
        proposals[clock].error = std::current_exception();
      }
    };
    for (std::size_t clock = 0; clock < proposals.size(); ++clock) {
      if ((*retained)[clock].branches.size() >= parallel_branch_threshold) {
        build_proposal(clock);
      } else {
        small_clocks.push_back(clock);
      }
    }
    const auto workers = static_cast<int>(std::min(Wrapper::queryParallelWorkerCount(), small_clocks.size()));
    if (workers > 1 && !omp_in_parallel()) {
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel())
      for (std::ptrdiff_t i = 0; i < std::ssize(small_clocks); ++i) {
        build_proposal(small_clocks[i]);
      }
    } else {
      for (const auto clock : small_clocks) {
        build_proposal(clock);
      }
    }
    for (std::size_t clock = 0; clock < proposals.size(); ++clock) {
      auto& proposal = proposals[clock];
      if (proposal.error) {
        std::rethrow_exception(proposal.error);
      }
      if (!proposal.tree) {
        continue;
      }
      auto& tree = *proposal.tree;
      const bool changes_objects = tree.hasTopologyEdits() && std::ranges::any_of(tree.nodes(), [](const Branch& branch) {
                                     return branch.new_buffer ? branch.active : !branch.active;
                                   });
      if (candidate == nullptr) {
        if (retained_projection_fresh && !changes_objects) {
          candidate = retained_design.get();
          candidate_layout = &layout;
        } else {
          clone_candidate();
        }
      } else if (cloned_design == nullptr && changes_objects) {
        clone_candidate();
      }
      if (skew_balance && stage_independent_names) {
        // ApplyClockTreeEdits names new instances and nets by checkpoint.
        // Constraints and physical timing can observe those names.
        stage_independent_names = std::ranges::none_of(tree.nodes(), [](const Branch& branch) -> bool { return branch.active && branch.new_buffer; });
      }
      const auto apply_started = std::chrono::steady_clock::now();
      materialized
          = ApplyClockTreeEdits(*candidate, *candidate_layout, clock, checkpoint_index, tree, balancing, cloned_design == nullptr ? &placement_undo : nullptr,
                                &edited_placement_nets, cloned_design == nullptr ? &layout_undo : nullptr);
      apply_time += std::chrono::steady_clock::now() - apply_started;
      if (!materialized) {
        break;
      }
      edits.physical += tree.edits();
      if (track_sizing_edits) {
        edits.sizing += tree.sizingEdits();
      }
      clock_edited[clock] = clock_edited[clock] || tree.edits() > 0U;
      if (stage.refine) {
        batches[clock] = tree.takeCapturedEdits();
      }
      proposal.tree.reset();
    }
    proposals.clear();
    if (materialized && candidate != nullptr) {
      const bool in_place = cloned_design == nullptr;
      const auto* previous_projection = retained_projection_fresh && !in_place ? retained_design.get() : nullptr;
      const auto dag_started = std::chrono::steady_clock::now();
      materialized = in_place ? placement_undo.rebuild(*candidate) : candidate->rebuildClockDAG();
      const auto projection_started = std::chrono::steady_clock::now();
      dirty_rc_nets = edited_placement_nets;
      materialized
          = materialized
            && ClockLayoutProjection::refreshNetGeometry(*candidate_layout, *candidate, previous_projection, &dirty_rc_nets,
                                                         retained_projection_fresh ? &edited_placement_nets : nullptr, in_place ? &layout_undo : nullptr)
                   .ok();
      CTSLOG.info(Loc::current(), "Clock checkpoint materialization: checkpoint=", checkpoint_index + 1U,
                  ", clone_s=", std::chrono::duration<double>(clone_time).count(), ", apply_s=", std::chrono::duration<double>(apply_time).count(),
                  ", dag_s=", std::chrono::duration<double>(projection_started - dag_started).count(),
                  ", projection_s=", std::chrono::duration<double>(std::chrono::steady_clock::now() - projection_started).count());
    }
    if (materialized && stage.verify_placement) {
      const auto status = verifyPlacement(candidate != nullptr ? *candidate : *retained_design, manager.getWrapper());
      materialized = status.valid;
    }
    if (!materialized) {
      CTSLOG.warn(Loc::current(), "Unified optimization rejected physical edit batch: pass=", kCheckpoints[checkpoint_index]);
      discard_candidate();
      reportResidualViolations(*retained);
      if (stage.verify_placement && !verifyPlacement(*retained_design, manager.getWrapper()).valid) {
        return makeFailureSummary("unified_opt_final_placement_invalid");
      }
    }
    if (candidate == nullptr && stage.allow_electrical_repair && !allLegal(*retained)) {
      clone_candidate();
      if (!candidate->rebuildClockDAG()) {
        reportResidualViolations(*retained);
        return makeFailureSummary("unified_opt_materialization_failed:" + std::string(kCheckpoints[checkpoint_index]));
      }
    }
    if (candidate == nullptr) {
      reportResidualViolations(*retained);
      report(*retained_design, *retained, checkpoint, monitor.getElapsedSeconds(), monitor.getCPUSeconds(), 0U, true);
      continue;
    }
    auto old_balancing = std::exchange(facts->balancing_cells, std::move(balancing));
    ScopedFastStaContext next_context;
    auto next = collect(manager, *candidate, *candidate_layout, *facts, next_context, retained_context.id(),
                        retained_projection_fresh ? &dirty_rc_nets : nullptr, &*retained);
    if (!next) {
      discard_candidate();
      const auto checkpoint_name = kCheckpoints[checkpoint_index];
      facts->balancing_cells = std::move(old_balancing);
      reportResidualViolations(*retained);
      CTSLOG.warn(Loc::current(), "Unified optimization rejected unavailable physical checkpoint: pass=", checkpoint_name);
      if (stage.verify_placement && !verifyPlacement(*retained_design, manager.getWrapper()).valid) {
        return makeFailureSummary("unified_opt_final_placement_invalid");
      }
      const double wall = monitor.getElapsedSeconds();
      const double cpu = monitor.getCPUSeconds();
      report(*retained_design, *retained, checkpoint, wall, cpu, 0U, false);
      report(*retained_design, *retained, checkpoint, wall, cpu, 0U, true);
      continue;
    }
    auto remaining_violations = countViolations(*next);
    for (std::size_t round = 1U; stage.allow_electrical_repair && remaining_violations != 0U && remaining_violations <= countViolations(*retained); ++round) {
      report(*candidate, *next, checkpoint, monitor.getElapsedSeconds(), monitor.getCPUSeconds(), edits.physical, false);
      if (cloned_design == nullptr) {
        clone_candidate();
        if (!candidate->rebuildClockDAG()) {
          reportResidualViolations(*next);
          return makeFailureSummary("unified_opt_materialization_failed:" + std::string(kCheckpoints[checkpoint_index]));
        }
      }
      // Each materialized repair round is a transaction. A failed or worse
      // round must leave the lowest measured violation candidate available.
      auto repair_design = candidate->clone(Design::ClockGraphClone::kDeferRebuild);
      ClockLayout repair_layout = *candidate_layout;
      auto repair_balancing = facts->balancing_cells;
      auto repaired_clocks = clock_edited;
      std::unordered_set<std::string> repair_dirty_nets;
      const auto repaired = repairMaterializedViolations(*repair_design, repair_layout, *facts, *next, track_sizing_edits, repair_dirty_nets, &repaired_clocks);
      if (!repaired || repaired->physical == 0U || !verifyPlacement(*repair_design, manager.getWrapper()).valid) {
        facts->balancing_cells = std::move(repair_balancing);
        if (!repaired) {
          CTSLOG.warn(Loc::current(), "Unified optimization rejected electrical repair materialization");
        }
        break;
      }
      ScopedFastStaContext repaired_context;
      auto repaired_state = collect(manager, *repair_design, repair_layout, *facts, repaired_context,
                                    next_context.id() ? next_context.id() : retained_context.id(), next_context.id() ? &repair_dirty_nets : nullptr);
      if (!repaired_state) {
        facts->balancing_cells = std::move(repair_balancing);
        CTSLOG.warn(Loc::current(), "Unified optimization rejected unavailable electrical repair checkpoint");
        break;
      }
      const auto after_repair = countViolations(*repaired_state);
      bool improves = after_repair < remaining_violations && repaired_state->size() == next->size();
      if (improves) {
        for (std::size_t clock = 0; clock < next->size(); ++clock) {
          const auto& before = (*next)[clock];
          const auto& after = (*repaired_state)[clock];
          improves = improves && PreservesMaterializedElectrical(before, after) && before.endpoints.valid == after.endpoints.valid
                     && before.endpoints.endpoints == after.endpoints.endpoints;
        }
      }
      CTSLOG.info(Loc::current(), "Materialized DRV repair: round=", round, ", before=", remaining_violations, ", after=", after_repair,
                  ", edits=", repaired->physical, ", retained=", improves);
      if (!improves) {
        facts->balancing_cells = std::move(repair_balancing);
        break;
      }
      repair_consumed_delay_refresh = true;
      edits.physical += repaired->physical;
      edits.sizing += repaired->sizing;
      clock_edited = std::move(repaired_clocks);
      cloned_design = std::move(repair_design);
      cloned_layout = std::move(repair_layout);
      candidate = cloned_design.get();
      candidate_layout = &cloned_layout;
      next = std::move(repaired_state);
      next_context = std::move(repaired_context);
      remaining_violations = after_repair;
    }
    if (edits.physical != 0U && accept(checkpoint, *retained, *next, delay_area_budget, delay_baseline, facts->environment.target_ns)) {
      if (cloned_design != nullptr) {
        retained_design = std::move(cloned_design);
        layout = std::move(cloned_layout);
      } else {
        placement_undo.commit();
        layout_undo.commit();
      }
      retained_projection_fresh = true;
      retained = std::move(next);
      retained_context = std::move(next_context);
      ++retained_revision;
      rejected_skew_balance.reset();
      for (std::size_t clock = 0; clock < retained->size(); ++clock) {
        if (clock_edited[clock]) {
          clock_optimized[clock] = true;
        }
      }
    } else {
      discard_candidate();
      report(*retained_design, *next, checkpoint, monitor.getElapsedSeconds(), monitor.getCPUSeconds(), edits.physical, false);
      facts->balancing_cells = std::move(old_balancing);
      next_context.reset();
      reportResidualViolations(*retained);
      if (skew_balance && stage_independent_names) {
        rejected_skew_balance = RejectedSkewBalance{retained_revision, checkpoint, edits.physical, std::move(skew_inputs)};
      }
      edits = {};
      if (stage.refine) {
        std::optional<std::vector<ClockEvalState>> confirmed;
        edits = confirmRefinements(manager, retained_design, layout, *facts, retained_context, checkpoint, *retained, *next, batches, confirmed,
                                   track_sizing_edits, retained_projection_fresh, &clock_optimized);
        if (confirmed) {
          retained = std::move(confirmed);
          retained_projection_fresh = true;
          ++retained_revision;
          rejected_skew_balance.reset();
        }
      }
      if (stage.verify_placement && edits.physical == 0U && !verifyPlacement(*retained_design, manager.getWrapper()).valid) {
        return makeFailureSummary("unified_opt_final_placement_invalid");
      }
    }
    accepted_edits.physical += edits.physical;
    if (track_sizing_edits) {
      accepted_edits.sizing += edits.sizing;
    }
    discard_candidate();
    next.reset();
    const auto memory = Utility::releaseMemory();
    CTSLOG.info(Loc::current(), "Clock checkpoint memory: checkpoint=", checkpoint_index + 1U, ", rss_before_trim_mib=", memory.rss_before_mb,
                ", rss_after_trim_mib=", memory.rss_after_mb);
    report(*retained_design, *retained, checkpoint, monitor.getElapsedSeconds(), monitor.getCPUSeconds(), edits.physical, true);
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
