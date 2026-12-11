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
#include <numeric>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "ClockEvalState.hh"
#include "FastSTALiberty.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"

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

class ScopedFastStaContext
{
 public:
  ScopedFastStaContext() = default;
  ScopedFastStaContext(FastSTA* sta, FastStaContextId context_id) : _sta(sta), _id(context_id) {}
  ScopedFastStaContext(const ScopedFastStaContext&) = delete;
  auto operator=(const ScopedFastStaContext&) -> ScopedFastStaContext& = delete;

  ScopedFastStaContext(ScopedFastStaContext&& other) noexcept : _sta(other._sta), _id(other._id)
  {
    other._sta = nullptr;
    other._id.reset();
  }

  auto operator=(ScopedFastStaContext&& other) noexcept -> ScopedFastStaContext&
  {
    if (this != &other) {
      reset();
      _sta = other._sta;
      _id = other._id;
      other._sta = nullptr;
      other._id.reset();
    }
    return *this;
  }

  ~ScopedFastStaContext() { reset(); }

  [[nodiscard]] auto id() const -> std::optional<FastStaContextId> { return _id; }

  auto reset() -> void
  {
    if (_sta != nullptr && _id.has_value()) {
      (void) _sta->eraseContext(*_id);
    }
    _sta = nullptr;
    _id.reset();
  }

 private:
  FastSTA* _sta = nullptr;
  std::optional<FastStaContextId> _id = std::nullopt;
};

}  // namespace

auto ClockSlewLimitByEdge(const Config& config, const SdcClockData& constraints, const std::string& clock_name) -> std::array<double, 2>
{
  const auto fallback = UsableElectricalLimit(config.get_max_buf_tran());
  const auto design = config.has_sdc_max_transition() ? UsableElectricalLimit(config.get_sdc_max_transition_ns()) : std::nullopt;
  const auto limits = ScopedElectricalLimits(constraints).clockPin({}, {}, clock_name, fallback, std::nullopt, design);
  return {limits.slew_ns[0].value_or(0.0), limits.slew_ns[1].value_or(0.0)};
}

namespace {

auto collect(DataManager& manager, const Design& design, const ClockLayout& layout, ClockOptContext& facts, ScopedFastStaContext& out_context,
             std::optional<FastStaContextId> prepared_context = std::nullopt) -> std::optional<std::vector<ClockEvalState>>
{
  auto& sta = manager.getFastSTA();
  const auto clocks = design.get_clocks();
  const auto batch = manager.buildClockProposalBatch(design, layout, prepared_context, false);
  if (!batch.ok()) {
    const auto clock_name = clocks.empty() || clocks.front() == nullptr ? std::string{"<none>"} : clocks.front()->get_clock_name();
    CTSLOG.warn(Loc::current(), "Unified optimization checkpoint timing unavailable: clock=", clock_name, ", reason=", batch.failure_reason);
    return std::nullopt;
  }
  const auto ownership = BuildDesignNetOwnership(design);
  std::vector<ClockEvalState> result;
  result.reserve(clocks.size());
  if (batch.shared_context_id.has_value()) {
    ScopedFastStaContext local(&sta, *batch.shared_context_id);
    for (std::size_t i = 0; i < clocks.size(); ++i) {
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
    out_context = std::move(local);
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
  }
  out_context.reset();
  return result;
}

auto report(const Design& design, const std::vector<ClockEvalState>& clocks, Checkpoint checkpoint, double cpu, std::size_t edits, bool retained) -> void
{
  const auto index = static_cast<unsigned>(checkpoint);
  Electrical total;
  std::size_t buffers = 0;
  std::size_t balancing_stages = 0U;
  double area = 0.0;
  const auto owners = design.get_clocks();
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    const auto& timing = clocks[i].endpoints;
    const auto& drv = clocks[i].violations;
    const auto padding = static_cast<std::size_t>(std::ranges::count_if(clocks[i].branches, &Branch::balancing));
    const double padding_area = std::accumulate(clocks[i].branches.begin(), clocks[i].branches.end(), 0.0, [](double sum, const Branch& branch) -> double {
      return branch.balancing && branch.cell != nullptr ? sum + branch.cell->area_um2 : sum;
    });
    const bool rise = (timing.valid & (1U << 2U)) != 0U;
    const auto low = rise ? std::to_string(timing.min[2] * 1000.0) : "n/a";
    const auto high = rise ? std::to_string(timing.max[2] * 1000.0) : "n/a";
    const auto skew = rise ? std::to_string((timing.max[2] - timing.min[2]) * 1000.0) : "n/a";
    CTSLOG.info(Loc::current(), "Unified optimization checkpoint=", index + 1U, ", pass=", kCheckpoints.at(index), ", retained=", retained,
                ", clock=", owners[i]->get_clock_name(), ", min_ps=", low, ", max_ps=", high, ", skew_ps=", skew, ", buffer_count=", clocks[i].buffers,
                ", area_um2=", clocks[i].area_um2, ", balancing_stages=", padding, ", balancing_area_um2=", padding_area, ", DRVs=", drv.cap, "/", drv.slew,
                "/", drv.fanout, ", cpu_s=", cpu);
    if (drv.cap > 0U) {
      for (const auto& branch : clocks[i].branches) {
        const double load_cap = std::max(branch.cap_pf, branch.timing_cap_pf);
        if (branch.cap_limit_pf > 0.0 && load_cap > branch.cap_limit_pf) {
          CTSLOG.warn(Loc::current(), "Unified optimization cap violation: checkpoint=", index + 1U, ", net=", branch.net,
                      ", master=", branch.cell == nullptr ? "<unavailable>" : branch.cell->cell_master, ", fanout=", branch.children.size(),
                      ", edit_net=", branch.edit_net, ", cap_pf=", load_cap, ", limit_pf=", branch.cap_limit_pf);
        }
      }
    }
    total.cap += drv.cap;
    total.slew += drv.slew;
    total.fanout += drv.fanout;
    buffers += clocks[i].buffers;
    balancing_stages += padding;
    area += clocks[i].area_um2;
  }
  CTSLOG.info(Loc::current(), "Unified optimization total checkpoint=", index + 1U, ", pass=", kCheckpoints.at(index), ", retained=", retained,
              ", buffer_count=", buffers, ", area_um2=", area, ", balancing_stages=", balancing_stages, ", DRVs=", total.cap, "/", total.slew, "/",
              total.fanout, ", edits=", edits, ", cpu_s=", cpu);
}

auto writeCapacitance(const std::filesystem::path& path, const Design& design, const ClockLayout& layout, const std::vector<ClockEvalState>& clocks) -> bool
{
  std::ofstream output(path);
  output << "clock\tnet\tload_cap_pf\tlimit_pf\tdriver_master\tsynthesized_driver\ttrunk\thpwl_um\tlayout_wirelength_um\n"
         << std::setprecision(std::numeric_limits<double>::max_digits10);
  const auto owners = design.get_clocks();
  const auto dbu = layout.get_design_dbu_per_um();
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    const auto& branches = clocks[i].branches;
    for (const auto& branch : branches) {
      if (!branch.driver()) {
        continue;
      }
      auto lower = branch.output;
      auto upper = branch.output;
      bool trunk = false;
      for (const auto child : branch.children) {
        const auto& load = branches[child];
        lower = {std::min(lower.get_x(), load.input.get_x()), std::min(lower.get_y(), load.input.get_y())};
        upper = {std::max(upper.get_x(), load.input.get_x()), std::max(upper.get_y(), load.input.get_y())};
        trunk |= load.driver();
      }
      output << owners[i]->get_clock_name() << '\t' << branch.net << '\t' << std::max(branch.cap_pf, branch.timing_cap_pf) << '\t' << branch.cap_limit_pf
             << '\t' << (branch.cell == nullptr ? "" : branch.cell->cell_master) << '\t' << branch.generated << '\t' << trunk << '\t'
             << icts::ManhattanDbu(lower, upper) / dbu << '\t';
      if (const auto* net = layout.findNet(i, branch.net); net != nullptr) {
        const double length
            = std::accumulate(net->routed_segments.begin(), net->routed_segments.end(), 0.0,
                              [](double total, const ClockLayoutSegment& segment) -> double { return total + icts::ManhattanDbu(segment.begin, segment.end); });
        output << length / dbu;
      }
      output << '\n';
    }
  }
  output.close();
  return static_cast<bool>(output);
}

auto captureClockPaths(DataManager& manager, const Design& design, const ClockLayout& layout, ClockOptContext& facts) -> void
{
  auto& sta = manager.getFastSTA();
  for (const auto* clock : design.get_clocks()) {
    const auto key = std::pair{clock->get_clock_name(), clock->get_clock_net_name()};
    const auto source = manager.getClockTimingContext(key.first, key.second);
    if (!source) {
      continue;
    }
    const auto pending = sta.beginContextTransaction(*source);
    if (!pending.context_id) {
      continue;
    }
    // Data delays and Liberty checks depend on launch and capture slew. Anchor
    // them on the constructed tree before projecting subsequent clock edits.
    const auto id = *pending.context_id;
    const auto updated = sta.synchronizeClockContext(id, {.clock = clock,
                                                          .constraints = &manager.getTimingConstraints(),
                                                          .require_power = false,
                                                          .committed_design = &design,
                                                          .committed_layout = &layout,
                                                          .propagate_all_clocks = true});
    if (updated.ok()) {
      if (auto limits = sta.collectClockPathLimits(id)) {
        CTSLOG.info(Loc::current(), "Clock path constraints: clock=", key.first, ", timed_pins=", limits->pins.size(),
                    ", directed_checks=", limits->checks.size());
        facts.path_limits.emplace(key, std::move(*limits));
      }
    } else {
      CTSLOG.warn(Loc::current(), "Clock path timing unavailable: clock=", key.first, ", reason=", updated.failure_reason);
    }
    (void) sta.discardContextTransaction(id);
  }
}

auto captureFacts(DataManager& manager) -> std::optional<ClockOptContext>
{
  auto& wrapper = manager.getWrapper();
  const auto& config = manager.getConfig();
  const auto placement = wrapper.queryClockPlacementEnvironment();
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
      .environment = {.placement = LocalLegalization::prepareCellEnvironment(*placement),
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
    });
  }
  LogTableRows rows;
  rows.reserve(clock_timing.size());
  for (std::size_t i = 0; i < clock_timing.size(); ++i) {
    const auto& entry = clock_timing[i];
    rows.push_back({entry.clock, ToLogTableCell(entry.sink_count), has_initial_skew[i] ? ToLogTableCell(entry.initial_skew_ns) : "n/a",
                    has_skew[i] ? ToLogTableCell(entry.optimized_skew_ns) : "n/a", target, ToLogTableCell(entry.target_met),
                    has_skew[i] ? ToLogTableCell(entry.min_insertion_latency_ns) : "n/a", has_skew[i] ? ToLogTableCell(entry.max_insertion_latency_ns) : "n/a",
                    has_skew[i] ? ToLogTableCell(entry.mean_insertion_latency_ns) : "n/a"});
  }
  EmitLogTable(Loc::current(), "CTS Optimization Setup", {"Property", "Value"},
               {{"Target Skew (ns)", target},
                {"Materialized Clock Electrical Legal", allLegal(clocks) ? "yes" : "no"},
                {"External PAD Cap Violations", pad_facts_available ? ToLogTableCell(violating_pads.size()) : "n/a"}});
  if (rows.empty()) {
    rows.push_back({"none", "0", "n/a", "n/a", target, "false", "n/a", "n/a", "n/a"});
  }
  EmitLogTable(Loc::current(), "CTS Optimization Result",
               {"Clock", "Sinks", "Initial Skew", "Optimized Skew", "Target", "Target Met", "Min Latency", "Max Latency", "Mean Latency"}, rows);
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

auto acceptClock(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double delay_area_budget, double delay_baseline,
                 double target_ns) -> bool
{
  if (checkpoint == Checkpoint::kAreaBudgetedDelayReduction) {
    return AcceptAreaBudgetedDelayReduction(before, after, delay_area_budget);
  }
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  const bool preserves_electrical = before.violations.total() == 0U
                                        ? after.violations.total() == 0U
                                        : (after.violations.cap <= before.violations.cap && after.violations.slew <= before.violations.slew
                                           && after.violations.fanout <= before.violations.fanout);
  if (!preserves_electrical || from.valid != to.valid || from.endpoints != to.endpoints) {
    return false;
  }
  if (protectsClockPaths(checkpoint)) {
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
                    ", late_pin=", before.branches[prev.late].input_pin, ", early_pin=", before.branches[prev.early].input_pin,
                    ", timing_available=", next.late != kNoNode, ", skew_before_ns=", prev.timing.skew_ns, ", skew_after_ns=", next.timing.skew_ns,
                    ", fork_bound_ns=", next.fork_bound_ns, ", slack_before_ns=", prev.timing.slack_ns, ", slack_after_ns=", next.timing.slack_ns,
                    ", target_ns=", target_ns);
        return false;
      }
    }
  }
  if (checkpoint == Checkpoint::kDelayReduction) {
    if (before.violations.total() > 0U && after.violations.total() < before.violations.total()) {
      return true;
    }
    if (!from.preservesDelaySkewBudget(to)) {
      return false;
    }
  }
  if (checkpoint == Checkpoint::kPowerAreaRecovery) {
    const double area_delta = after.area_um2 - before.area_um2;
    if (area_delta < -1e-6) {
      return AcceptAreaRecovery(before, after, delay_baseline);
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
  if (isSkewBalance(checkpoint) && AcceptSkewBalance(before, after)) {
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
    improved_balance = improved_balance || (isSkewBalance(checkpoint) && AcceptSkewBalance(before[clock], after[clock]));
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
  ExcludeRefinementCulprits(edits, before, after, allowed_latest, allowed_skew);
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
                        std::optional<std::vector<ClockEvalState>>& confirmed, bool track_sizing_edits, std::vector<bool>* confirmed_clocks = nullptr)
    -> EditCounts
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
      std::unique_ptr<Design> candidate;
      ClockLayout candidate_layout;
      ScopedFastStaContext measured_context;
      if (tree.changed()) {
        candidate = retained_design->clone();
        candidate_layout = layout;
        if (ApplyClockTreeEdits(*candidate, candidate_layout, clock_index, checkpoint_index, tree, balancing) && candidate->rebuildClockDAG()
            && ClockLayoutProjection::refreshNetGeometry(candidate_layout, *candidate).ok()
            && (!polish || verifyPlacement(*candidate, manager.getWrapper()).valid)) {
          auto old_balancing = std::exchange(facts.balancing_cells, std::move(balancing));
          measured = collect(manager, *candidate, candidate_layout, facts, measured_context, retained_context.id());
          balancing = std::exchange(facts.balancing_cells, std::move(old_balancing));
        }
      }
      bool keep = measured.has_value();
      if (measured) {
        for (std::size_t i = 0; i < before.size(); ++i) {
          if (!acceptClock(checkpoint, before[i], (*measured)[i], 0.0, 0.0, target_ns)) {
            logRefinementRejection(checkpoint, retained_design->get_clocks()[i]->get_clock_name(), before[i], (*measured)[i]);
            keep = false;
          }
        }
      }
      CTSLOG.info(Loc::current(), "Unified refinement confirmation: checkpoint=", checkpoint_index + 1U, ", clock=", clock_name, ", retry=", retry,
                  ", initial_edits=", initial_edits, ", excluded_culprits=", excluded, ", remaining_edits=", remaining, ", replayed_edits=", tree.edits(),
                  ", confirmed_edits=", keep ? tree.edits() : 0U, ", retained=", keep,
                  ", area_recovered_um2=", measured && keep ? eval_state.area_um2 - (*measured)[clock_index].area_um2 : 0.0);
      if (keep) {
        retained_edits.physical += tree.edits();
        if (track_sizing_edits) {
          retained_edits.sizing += tree.sizingEdits();
        }
        if (confirmed_clocks != nullptr && tree.edits() > 0U) {
          (*confirmed_clocks)[clock_index] = true;
        }
        retained_design = std::move(candidate);
        layout = std::move(candidate_layout);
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
                                  bool track_sizing_edits, std::vector<bool>* repaired_clocks = nullptr) -> std::optional<EditCounts>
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
    RepairClockDrv(tree);
    if (!tree.changed()) {
      continue;
    }
    // Use the area-budgeted delay checkpoint's insertion names for the retry.
    if (!ApplyClockTreeEdits(candidate, layout, clock, static_cast<unsigned>(Checkpoint::kAreaBudgetedDelayReduction), tree, facts.balancing_cells)) {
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
  if (edits.physical > 0U && (!candidate.rebuildClockDAG() || !ClockLayoutProjection::refreshNetGeometry(layout, candidate).ok())) {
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

}  // namespace

auto RejectUnavailableCheckpoint(const std::vector<ClockEvalState>& retained, ClockOptContext& facts, std::unordered_set<std::string> old_balancing,
                                 std::string_view checkpoint_name) -> std::optional<std::string>
{
  facts.balancing_cells = std::move(old_balancing);
  if (!allLegal(retained)) {
    return "unified_opt_checkpoint_unavailable:" + std::string(checkpoint_name);
  }
  return std::nullopt;
}

auto ExceedsSkewTarget(const TimingWindow& endpoints, double target_ns) -> bool
{
  return endpoints.skew() > target_ns;
}

auto OptimizeClockTree(DataManager& manager, std::unique_ptr<Design>& retained_design, ClockLayout& layout, bool track_sizing_edits) -> OptimizationSummary
{
  Monitor initial_monitor;
  auto facts = captureFacts(manager);
  if (!facts || !retained_design->rebuildClockDAG()) {
    return makeFailureSummary("unified_opt_inputs_unavailable");
  }
  facts->environment.routing = facts->routing.get();
  facts->environment.masters = facts->masters;
  facts->environment.timing = facts->timing ? &*facts->timing : nullptr;
  captureClockPaths(manager, *retained_design, layout, *facts);
  ScopedFastStaContext retained_context;
  auto retained = collect(manager, *retained_design, layout, *facts, retained_context);
  if (!retained) {
    return makeFailureSummary("unified_opt_initial_checkpoint_unavailable");
  }
  report(*retained_design, *retained, Checkpoint::kInitial, initial_monitor.getCPUSeconds(), 0U, true);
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
  EditCounts accepted_edits;
  std::vector<bool> clock_optimized(retained->size(), false);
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
      report(*retained_design, *retained, checkpoint, monitor.getCPUSeconds(), 0U, true);
      continue;
    }
    std::vector<std::vector<ClockTreeEdit>> batches(stage.refine ? retained->size() : 0U);
    std::unique_ptr<Design> candidate;
    ClockLayout candidate_layout;
    auto balancing = facts->balancing_cells;
    EditCounts edits;
    std::vector<bool> clock_edited(retained->size(), false);
    bool materialized = true;
    for (std::size_t clock = 0; clock < retained->size(); ++clock) {
      if (stage.require_excess_skew && !skew_exceeds_target[clock] && !facts->routing->hasSpatialCoupling()) {
        continue;
      }
      const auto& eval_state = (*retained)[clock];
      const double edit_ceiling = resolveEditCeiling(stage.ceiling, delay_area_budget[clock], eval_state.area_um2);
      std::optional<icts::StageTimingModel> clock_timing;
      auto environment = makeClockEnvironment(*facts, eval_state, clock_timing);
      ClockTreeModel tree(environment, eval_state.branches, edit_ceiling);
      if (protectsClockPaths(checkpoint)) {
        tree.protectClockPaths(eval_state.clock_paths, facts->environment.target_ns);
      }
      if (isSkewBalance(checkpoint) && facts->routing->hasSpatialCoupling()) {
        const double measured = tree.window().skew();
        const double exposed = tree.independentRouteSkew();
        if (stage.require_excess_skew && !skew_exceeds_target[clock] && exposed <= environment.target_ns) {
          continue;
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
      runCheckpoint(checkpoint, tree, edit_ceiling, retained_design->get_clocks()[clock]->get_clock_name(), skew_exceeds_target[clock]);
      if (!tree.changed()) {
        continue;
      }
      if (candidate == nullptr) {
        candidate = retained_design->clone();
        candidate_layout = layout;
      }
      materialized = ApplyClockTreeEdits(*candidate, candidate_layout, clock, checkpoint_index, tree, balancing);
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
    }
    if (materialized && candidate != nullptr) {
      materialized = candidate->rebuildClockDAG() && ClockLayoutProjection::refreshNetGeometry(candidate_layout, *candidate).ok();
    }
    if (materialized && stage.verify_placement) {
      const auto status = verifyPlacement(candidate != nullptr ? *candidate : *retained_design, manager.getWrapper());
      materialized = status.valid;
    }
    if (!materialized) {
      CTSLOG.warn(Loc::current(), "Unified optimization rejected physical edit batch: pass=", kCheckpoints[checkpoint_index]);
      candidate.reset();
      if (stage.verify_placement && !verifyPlacement(*retained_design, manager.getWrapper()).valid) {
        return makeFailureSummary("unified_opt_final_placement_invalid");
      }
    }
    if (candidate == nullptr) {
      if (!allLegal(*retained)) {
        CTSLOG.warn(Loc::current(), "Unresolved materialized clock DRV at pass=", kCheckpoints[checkpoint_index],
                    ", violations=", countViolations(*retained), "; retaining current clock tree");
      }
      report(*retained_design, *retained, checkpoint, monitor.getCPUSeconds(), 0U, true);
      continue;
    }
    auto old_balancing = std::exchange(facts->balancing_cells, std::move(balancing));
    ScopedFastStaContext next_context;
    auto next = collect(manager, *candidate, candidate_layout, *facts, next_context, retained_context.id());
    if (!next) {
      const auto checkpoint_name = kCheckpoints[checkpoint_index];
      if (auto failure = RejectUnavailableCheckpoint(*retained, *facts, std::move(old_balancing), checkpoint_name)) {
        return makeFailureSummary(std::move(*failure));
      }
      CTSLOG.warn(Loc::current(), "Unified optimization rejected unavailable physical checkpoint: pass=", checkpoint_name);
      if (stage.verify_placement && !verifyPlacement(*retained_design, manager.getWrapper()).valid) {
        return makeFailureSummary("unified_opt_final_placement_invalid");
      }
      const double cpu = monitor.getCPUSeconds();
      report(*retained_design, *retained, checkpoint, cpu, 0U, false);
      report(*retained_design, *retained, checkpoint, cpu, 0U, true);
      continue;
    }
    if (stage.allow_electrical_repair && !allLegal(*next) && countViolations(*next) <= countViolations(*retained)) {
      report(*candidate, *next, checkpoint, monitor.getCPUSeconds(), edits.physical, false);
      auto repair_design = candidate->clone();
      ClockLayout repair_layout = candidate_layout;
      auto repair_balancing = facts->balancing_cells;
      auto repair_clocks = clock_edited;
      const auto repaired = repairMaterializedViolations(*repair_design, repair_layout, *facts, *next, track_sizing_edits, &repair_clocks);
      if (!repaired || repaired->physical == 0U || !verifyPlacement(*repair_design, manager.getWrapper()).valid) {
        facts->balancing_cells = std::move(repair_balancing);
        CTSLOG.warn(Loc::current(), "Unified optimization could not further repair materialized clock DRVs at pass=",
                    kCheckpoints[checkpoint_index], ", remaining_violations=", countViolations(*next));
      } else {
        ScopedFastStaContext repaired_context;
        auto repaired_state = collect(manager, *repair_design, repair_layout, *facts, repaired_context,
                                      next_context.id() ? next_context.id() : retained_context.id());
        if (!repaired_state || countViolations(*repaired_state) >= countViolations(*next)) {
          facts->balancing_cells = std::move(repair_balancing);
          CTSLOG.warn(Loc::current(), "Unified optimization discarded non-improving materialized DRV repair at pass=",
                      kCheckpoints[checkpoint_index], ", before=", countViolations(*next),
                      ", after=", repaired_state ? countViolations(*repaired_state) : countViolations(*next));
        } else {
          repair_consumed_delay_refresh = true;
          edits.physical += repaired->physical;
          if (track_sizing_edits) {
            edits.sizing += repaired->sizing;
          }
          clock_edited = std::move(repair_clocks);
          candidate = std::move(repair_design);
          candidate_layout = std::move(repair_layout);
          next = std::move(repaired_state);
          next_context = std::move(repaired_context);
        }
      }
    }
    if (accept(checkpoint, *retained, *next, delay_area_budget, delay_baseline, facts->environment.target_ns)) {
      retained_design = std::move(candidate);
      layout = std::move(candidate_layout);
      retained = std::move(next);
      retained_context = std::move(next_context);
      for (std::size_t clock = 0; clock < retained->size(); ++clock) {
        if (clock_edited[clock]) {
          clock_optimized[clock] = true;
        }
      }
    } else {
      report(*retained_design, *next, checkpoint, monitor.getCPUSeconds(), edits.physical, false);
      facts->balancing_cells = std::move(old_balancing);
      next_context.reset();
      if (!allLegal(*retained)) {
        CTSLOG.warn(Loc::current(), "Unresolved materialized clock DRV after rejected checkpoint: pass=",
                    kCheckpoints[checkpoint_index], ", violations=", countViolations(*retained));
      }
      edits = {};
      if (stage.refine) {
        candidate.reset();
        std::optional<std::vector<ClockEvalState>> confirmed;
        edits = confirmRefinements(manager, retained_design, layout, *facts, retained_context, checkpoint, *retained, *next, batches, confirmed,
                                   track_sizing_edits, &clock_optimized);
        if (confirmed) {
          retained = std::move(confirmed);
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
    report(*retained_design, *retained, checkpoint, monitor.getCPUSeconds(), edits.physical, true);
  }
  if (!allLegal(*retained)) {
    std::size_t cap_v = 0U;
    std::size_t slew_v = 0U;
    std::size_t fanout_v = 0U;
    for (const auto& clock : *retained) {
      cap_v += clock.violations.cap;
      slew_v += clock.violations.slew;
      fanout_v += clock.violations.fanout;
    }
    CTSLOG.warn(Loc::current(), "Final materialized clock DRVs: cap/slew/fanout=", cap_v, "/", slew_v, "/", fanout_v,
                ", continuing CTS synthesis commit and export");
  }
  auto clock_timing = reportOptimizationResult(*retained_design, *retained, initial_skews, facts->environment.target_ns);
  if (!writeCapacitance(statistics_dir / "clock_final_capacitance.tsv", *retained_design, layout, *retained)) {
    CTSLOG.warn(Loc::current(), "Unified optimization final capacitance report unavailable");
  }
  const auto optimized_clock_count = static_cast<std::size_t>(std::count(clock_optimized.begin(), clock_optimized.end(), true));
  return OptimizationSummary{
      .success = true,
      .optimized = true,
      .clock_count = retained->size(),
      .optimized_clock_count = optimized_clock_count,
      .accepted_edit_count = accepted_edits.physical,
      .accepted_sizing_edit_count = track_sizing_edits ? std::optional{accepted_edits.sizing} : std::nullopt,
      .status = "optimized",
      .reason = "n/a",
      .clock_timing = std::move(clock_timing),
  };
}

}  // namespace icts::optimization
