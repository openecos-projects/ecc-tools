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
/** @file UnifiedOptimization.cc @brief Refresh clock timing at the boundaries of the local passes. */
#include "UnifiedOptimization.hh"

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

#include "DraftSnapshot.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "adapter/fast_sta/liberty/FastSTALiberty.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/router/ClockCellPlacement.hh"
#include "synthesis/topology/layout/ClockLayoutBuilder.hh"

namespace icts::unified_opt {
namespace {

enum class Checkpoint : unsigned
{
  kInitial,
  kDelayReduction,
  kPowerAreaRecovery,
  kSkewBalance,
  kSecondDelayReduction,
  kSecondSkewBalance,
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

auto collect(DataManager& manager, const Design& draft, const ClockLayout& layout, PlacementAndTiming& facts, ScopedFastStaContext& out_context,
             std::optional<FastStaContextId> prepared_context = std::nullopt) -> std::optional<std::vector<ClockSnapshot>>
{
  auto& sta = manager.getFastSTA();
  const auto clocks = draft.get_clocks();
  const auto batch = manager.buildClockProposalBatch(draft, layout, prepared_context, false);
  if (!batch.ok()) {
    const auto clock_name = clocks.empty() || clocks.front() == nullptr ? std::string{"<none>"} : clocks.front()->get_clock_name();
    CTSLOG.warn(Loc::current(), "Unified optimization checkpoint timing unavailable: clock=", clock_name, ", reason=", batch.failure_reason);
    return std::nullopt;
  }
  const auto ownership = BuildDesignNetOwnership(draft);
  std::vector<ClockSnapshot> result;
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
      auto snapshot = ReadClockSnapshot(draft, *clocks[i], manager.getWrapper(), facts, sta, *batch.shared_context_id,
                                        manager.getConfig().get_clock_buf_tran(clocks[i]->get_clock_name()), clock_slew_limits, &ownership);
      if (!snapshot) {
        CTSLOG.warn(Loc::current(), "Unified optimization checkpoint facts unavailable: clock=", clocks[i]->get_clock_name());
        return std::nullopt;
      }
      result.push_back(std::move(*snapshot));
    }
    out_context = std::move(local);
    return result;
  }
  std::vector<ScopedFastStaContext> guards;
  guards.reserve(batch.per_clock_context_ids.size());
  for (const auto id : batch.per_clock_context_ids) {
    guards.emplace_back(&sta, id);
  }
  if (batch.per_clock_context_ids.size() != clocks.size()) {
    CTSLOG.warn(Loc::current(), "Unified optimization checkpoint timing unavailable: reason=clock_proposal_batch_size_mismatch");
    return std::nullopt;
  }
  for (std::size_t i = 0; i < clocks.size(); ++i) {
    const auto clock_slew_limits = ClockSlewLimitByEdge(manager.getConfig(), manager.getTimingConstraints(), clocks[i]->get_clock_name());
    auto snapshot = ReadClockSnapshot(draft, *clocks[i], manager.getWrapper(), facts, sta, batch.per_clock_context_ids[i],
                                      manager.getConfig().get_clock_buf_tran(clocks[i]->get_clock_name()), clock_slew_limits, &ownership);
    if (!snapshot) {
      CTSLOG.warn(Loc::current(), "Unified optimization checkpoint facts unavailable: clock=", clocks[i]->get_clock_name());
      return std::nullopt;
    }
    result.push_back(std::move(*snapshot));
  }
  out_context.reset();
  return result;
}

auto report(const Design& design, const std::vector<ClockSnapshot>& clocks, Checkpoint checkpoint, double cpu, std::size_t edits, bool retained) -> void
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

auto writeCapacitance(const std::filesystem::path& path, const Design& design, const ClockLayout& layout, const std::vector<ClockSnapshot>& clocks) -> bool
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
             << unified_cluster::ManhattanDbu(lower, upper) / dbu << '\t';
      if (const auto* net = layout.findNet(i, branch.net); net != nullptr) {
        const double length = std::accumulate(
            net->routed_segments.begin(), net->routed_segments.end(), 0.0,
            [](double total, const ClockLayoutSegment& segment) -> double { return total + unified_cluster::ManhattanDbu(segment.begin, segment.end); });
        output << length / dbu;
      }
      output << '\n';
    }
  }
  output.close();
  return static_cast<bool>(output);
}

auto captureFacts(DataManager& manager) -> std::optional<PlacementAndTiming>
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
  PlacementAndTiming facts{
      .routing = std::make_unique<unified_cluster::ClusterRouting>(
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
  facts.timing = unified_cluster::TierTimingModel::calibrate(facts.masters, rc, facts.environment.cap_limit_pf, facts.environment.slew_limit_ns);
  const auto stage = unified_cluster::MeasureLibraryStageTiming(facts.masters, facts.environment.cap_limit_pf, facts.environment.slew_limit_ns, &rc);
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

auto countViolations(const std::vector<ClockSnapshot>& snapshots) -> std::size_t
{
  return std::accumulate(snapshots.begin(), snapshots.end(), std::size_t{0U},
                         [](std::size_t total, const ClockSnapshot& clock) -> std::size_t { return total + clock.violations.total(); });
}

auto allLegal(const std::vector<ClockSnapshot>& snapshots) -> bool
{
  return countViolations(snapshots) == 0U;
}

auto lateRiseSkew(const ClockSnapshot& snapshot) -> std::optional<double>
{
  if (snapshot.late_rise_sinks == 0U) {
    return std::nullopt;
  }
  return snapshot.endpoints.max[2] - snapshot.endpoints.min[2];
}

auto reportOptimizationResult(const Design& design, const std::vector<ClockSnapshot>& clocks, const std::vector<std::optional<double>>& initial_skews,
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
  return checkpoint == Checkpoint::kSkewBalance || checkpoint == Checkpoint::kSecondSkewBalance;
}

auto acceptClock(Checkpoint checkpoint, const ClockSnapshot& before, const ClockSnapshot& after, double second_delay_area, double delay_baseline,
                 double target_ns) -> bool
{
  const auto& from = before.endpoints;
  const auto& to = after.endpoints;
  if (after.violations.total() != 0U || from.valid != to.valid || from.endpoints != to.endpoints) {
    return false;
  }
  if (checkpoint == Checkpoint::kDelayReduction) {
    if (before.violations.total() > 0U) {
      return true;
    }
    if (!from.preservesDelaySkewBudget(to)) {
      return false;
    }
  }
  if (checkpoint == Checkpoint::kSecondDelayReduction) {
    return AcceptSecondDelayReduction(before, after, second_delay_area);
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

auto accept(Checkpoint checkpoint, const std::vector<ClockSnapshot>& before, const std::vector<ClockSnapshot>& after,
            const std::vector<double>& second_delay_area, const std::vector<double>& delay_baseline, double target_ns) -> bool
{
  bool improved_balance = false;
  for (std::size_t clock = 0; clock < before.size(); ++clock) {
    if (!acceptClock(checkpoint, before[clock], after[clock], second_delay_area[clock], delay_baseline[clock], target_ns)) {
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

auto filterRejectedEdits(Checkpoint checkpoint, const ClockSnapshot& before, const ClockSnapshot& after, double target_ns, std::vector<RecordedEdit>& edits)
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

auto logRefinementRejection(Checkpoint checkpoint, std::string_view clock, const ClockSnapshot& before, const ClockSnapshot& after) -> void
{
  CTSLOG.info(Loc::current(), "Unified refinement rejected: checkpoint=", static_cast<unsigned>(checkpoint) + 1U, ", clock=", clock,
              ", area_delta_um2=", after.area_um2 - before.area_um2, ", latest_delta_ps=", (after.endpoints.latest() - before.endpoints.latest()) * 1000.0,
              ", skew_delta_ps=", (after.endpoints.skew() - before.endpoints.skew()) * 1000.0, ", DRVs=", after.violations.cap, "/", after.violations.slew, "/",
              after.violations.fanout);
}

auto makeClockEnvironment(const PlacementAndTiming& facts, const ClockSnapshot& snapshot, std::optional<unified_cluster::TierTimingModel>& clock_timing)
    -> LocalEnvironment
{
  const auto slew_target_ns = snapshot.slew_target_ns;
  const auto& slew_limit_by_edge_ns = snapshot.slew_limit_by_edge_ns;
  auto environment = facts.environment;
  environment.clock_name = snapshot.clock_name;
  environment.electrical_limits = &facts.electrical_limits;
  environment.slew_target_ns = slew_target_ns;
  environment.slew_limit_by_edge_ns = slew_limit_by_edge_ns;
  const double effective_limit = std::min({slew_target_ns > 0.0 ? slew_target_ns : facts.environment.slew_limit_ns,
                                           slew_limit_by_edge_ns[0] > 0.0 ? slew_limit_by_edge_ns[0] : facts.environment.slew_limit_ns,
                                           slew_limit_by_edge_ns[1] > 0.0 ? slew_limit_by_edge_ns[1] : facts.environment.slew_limit_ns});
  if (effective_limit < facts.environment.slew_limit_ns) {
    clock_timing = unified_cluster::TierTimingModel::calibrate(facts.masters, facts.routing->rc(), facts.environment.cap_limit_pf, effective_limit);
    if (clock_timing) {
      environment.timing = &*clock_timing;
      const auto stage = unified_cluster::MeasureLibraryStageTiming(facts.masters, facts.environment.cap_limit_pf, effective_limit, &facts.routing->rc());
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

auto confirmRefinements(DataManager& manager, std::unique_ptr<Design>& draft, ClockLayout& layout, PlacementAndTiming& facts,
                        ScopedFastStaContext& retained_context, Checkpoint checkpoint, const std::vector<ClockSnapshot>& before,
                        const std::vector<ClockSnapshot>& rejected, std::vector<std::vector<RecordedEdit>>& batches,
                        std::optional<std::vector<ClockSnapshot>>& confirmed, std::vector<bool>* confirmed_clocks = nullptr) -> std::size_t
{
  constexpr unsigned max_confirmation_retries = 3U;
  const auto checkpoint_index = static_cast<unsigned>(checkpoint);
  const bool polish = checkpoint == Checkpoint::kPolish;
  const double target_ns = facts.environment.target_ns;
  std::size_t retained_edits = 0U;
  // Each clock is a transaction. Recheck previously retained clocks before
  // publishing another one, since the materialized design is shared.
  for (std::size_t clock_index = 0; clock_index < before.size(); ++clock_index) {
    auto& active = batches[clock_index];
    const auto initial_edits = active.size();
    const auto& snapshot = before[clock_index];
    const auto clock_name = draft->get_clocks()[clock_index]->get_clock_name();
    const bool initial_pass = acceptClock(checkpoint, snapshot, rejected[clock_index], 0.0, 0.0, target_ns);
    if (!initial_pass) {
      logRefinementRejection(checkpoint, clock_name, snapshot, rejected[clock_index]);
    }
    if (active.empty() || (!initial_pass && initial_edits == 1U)) {
      continue;
    }
    const ClockSnapshot* failure = &rejected[clock_index];
    std::optional<std::vector<ClockSnapshot>> measured;
    for (unsigned retry = initial_pass ? 0U : 1U; retry <= max_confirmation_retries; ++retry) {
      const auto prior_edits = active.size();
      if (retry != 0U) {
        filterRejectedEdits(checkpoint, snapshot, failure == nullptr ? snapshot : *failure, target_ns, active);
      }
      const auto excluded = prior_edits - active.size();
      if (active.empty()) {
        CTSLOG.info(Loc::current(), "Unified refinement confirmation: checkpoint=", checkpoint_index + 1U, ", clock=", clock_name, ", retry=", retry,
                    ", initial_edits=", initial_edits, ", excluded_culprits=", excluded, ", remaining_edits=0, confirmed_edits=0, retained=0");
        break;
      }

      std::optional<unified_cluster::TierTimingModel> clock_timing;
      auto environment = makeClockEnvironment(facts, snapshot, clock_timing);
      LocalTree tree(environment, snapshot.branches, polish ? snapshot.area_um2 : std::numeric_limits<double>::infinity());
      const auto baseline = tree.window();
      const auto remaining = active.size();
      std::vector<RecordedEdit> replayed;
      replayed.reserve(active.size());
      for (auto& recorded : active) {
        if (tree.replayEdit(recorded, &baseline)) {
          replayed.push_back(std::move(recorded));
        }
      }
      active = std::move(replayed);

      auto balancing = facts.balancing_cells;
      measured.reset();
      std::unique_ptr<Design> candidate;
      ClockLayout candidate_layout;
      ScopedFastStaContext measured_context;
      if (tree.changed()) {
        candidate = draft->clone();
        candidate_layout = layout;
        if (ApplyLocalTree(*candidate, candidate_layout, clock_index, checkpoint_index, tree, balancing) && candidate->rebuildClockDAG()
            && ClockLayoutBuilder::refreshNetGeometry(candidate_layout, *candidate).ok()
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
            logRefinementRejection(checkpoint, draft->get_clocks()[i]->get_clock_name(), before[i], (*measured)[i]);
            keep = false;
          }
        }
      }
      CTSLOG.info(Loc::current(), "Unified refinement confirmation: checkpoint=", checkpoint_index + 1U, ", clock=", clock_name, ", retry=", retry,
                  ", initial_edits=", initial_edits, ", excluded_culprits=", excluded, ", remaining_edits=", remaining, ", replayed_edits=", tree.edits(),
                  ", confirmed_edits=", keep ? tree.edits() : 0U, ", retained=", keep,
                  ", area_recovered_um2=", measured && keep ? snapshot.area_um2 - (*measured)[clock_index].area_um2 : 0.0);
      if (keep) {
        retained_edits += tree.edits();
        if (confirmed_clocks != nullptr && tree.edits() > 0U) {
          (*confirmed_clocks)[clock_index] = true;
        }
        draft = std::move(candidate);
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

auto repairMaterializedViolations(Design& candidate, ClockLayout& layout, PlacementAndTiming& facts, const std::vector<ClockSnapshot>& measured,
                                  std::vector<bool>* repaired_clocks = nullptr) -> std::optional<std::size_t>
{
  std::size_t edits = 0;
  for (std::size_t clock = 0; clock < measured.size(); ++clock) {
    if (measured[clock].violations.total() == 0U) {
      continue;
    }
    std::optional<unified_cluster::TierTimingModel> clock_timing;
    auto environment = makeClockEnvironment(facts, measured[clock], clock_timing);
    LocalTree tree(environment, measured[clock].branches);
    RepairElectricalViolations(tree);
    if (!tree.changed()) {
      continue;
    }
    // Use the second delay pass's insertion namespace for the retry.
    if (!ApplyLocalTree(candidate, layout, clock, static_cast<unsigned>(Checkpoint::kSecondDelayReduction), tree, facts.balancing_cells)) {
      return std::nullopt;
    }
    edits += tree.edits();
    if (repaired_clocks != nullptr && tree.edits() > 0U) {
      (*repaired_clocks)[clock] = true;
    }
  }
  if (edits > 0U && (!candidate.rebuildClockDAG() || !ClockLayoutBuilder::refreshNetGeometry(layout, candidate).ok())) {
    return std::nullopt;
  }
  return edits;
}

auto runPass(Checkpoint checkpoint, LocalTree& tree, double area_ceiling, std::string_view clock, bool second_cycle) -> void
{
  switch (checkpoint) {
    case Checkpoint::kDelayReduction:
      DelayReductionPass(tree, false, clock, static_cast<unsigned>(checkpoint) + 1U);
      break;
    case Checkpoint::kSecondDelayReduction: {
      const auto sizing = second_cycle ? DelayReductionPass(tree, true, clock, static_cast<unsigned>(checkpoint) + 1U) : RecoverCouplingSensitivityPass(tree);
      const auto reduction_ps = std::chrono::duration<double, std::pico>(std::chrono::duration<double, std::nano>(sizing.sensitivity_reduced_ns)).count();
      CTSLOG.info(Loc::current(), "CP5 NLDM sizing: clock=", clock, ", funding_downsizes=", sizing.funding_downsizes,
                  ", freed_area_um2=", sizing.freed_area_um2, ", sensitivity_upsizes=", sizing.sensitivity_upsizes, ", spent_area_um2=", sizing.spent_area_um2,
                  ", coupling_sensitivity_reduced_ps=", reduction_ps);
      break;
    }
    case Checkpoint::kPowerAreaRecovery:
    case Checkpoint::kFinalAreaRecovery:
      PowerAreaRecoveryPass(tree, checkpoint == Checkpoint::kFinalAreaRecovery);
      break;
    case Checkpoint::kSkewBalance:
    case Checkpoint::kSecondSkewBalance:
      SkewBalancePass(tree, area_ceiling, clock, static_cast<unsigned>(checkpoint) + 1U);
      break;
    case Checkpoint::kPolish:
      PolishPass(tree);
      break;
    case Checkpoint::kInitial:
      break;
  }
}

enum class EditCeilingKind
{
  kUnbounded,
  kSecondDelayArea,
  kRetainedArea,
};

struct PassSpec
{
  Checkpoint checkpoint;
  bool record_recovery_baseline;
  bool compute_second_cycle_budget;
  bool skip_when_repair_refreshed_second_delay;
  bool refine;
  bool require_second_cycle;
  EditCeilingKind ceiling;
  bool verify_placement;
  bool allow_electrical_repair;
};

constexpr std::array<PassSpec, 7> kPassPlan{{
    {
        .checkpoint = Checkpoint::kDelayReduction,
        .record_recovery_baseline = false,
        .compute_second_cycle_budget = false,
        .skip_when_repair_refreshed_second_delay = false,
        .refine = false,
        .require_second_cycle = false,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = true,
    },
    {
        .checkpoint = Checkpoint::kPowerAreaRecovery,
        .record_recovery_baseline = true,
        .compute_second_cycle_budget = false,
        .skip_when_repair_refreshed_second_delay = false,
        .refine = false,
        .require_second_cycle = false,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kSkewBalance,
        .record_recovery_baseline = false,
        .compute_second_cycle_budget = false,
        .skip_when_repair_refreshed_second_delay = false,
        .refine = false,
        .require_second_cycle = false,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kSecondDelayReduction,
        .record_recovery_baseline = false,
        .compute_second_cycle_budget = true,
        .skip_when_repair_refreshed_second_delay = true,
        .refine = false,
        .require_second_cycle = false,
        .ceiling = EditCeilingKind::kSecondDelayArea,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kSecondSkewBalance,
        .record_recovery_baseline = false,
        .compute_second_cycle_budget = false,
        .skip_when_repair_refreshed_second_delay = false,
        .refine = false,
        .require_second_cycle = true,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kFinalAreaRecovery,
        .record_recovery_baseline = false,
        .compute_second_cycle_budget = false,
        .skip_when_repair_refreshed_second_delay = false,
        .refine = true,
        .require_second_cycle = false,
        .ceiling = EditCeilingKind::kUnbounded,
        .verify_placement = false,
        .allow_electrical_repair = false,
    },
    {
        .checkpoint = Checkpoint::kPolish,
        .record_recovery_baseline = false,
        .compute_second_cycle_budget = false,
        .skip_when_repair_refreshed_second_delay = false,
        .refine = true,
        .require_second_cycle = false,
        .ceiling = EditCeilingKind::kRetainedArea,
        .verify_placement = true,
        .allow_electrical_repair = false,
    },
}};

auto resolveEditCeiling(EditCeilingKind kind, double second_delay_area, double retained_area) -> double
{
  switch (kind) {
    case EditCeilingKind::kUnbounded:
      return std::numeric_limits<double>::infinity();
    case EditCeilingKind::kSecondDelayArea:
      return second_delay_area;
    case EditCeilingKind::kRetainedArea:
      return retained_area;
  }
  return std::numeric_limits<double>::infinity();
}

}  // namespace

auto RejectUnavailableCheckpoint(const std::vector<ClockSnapshot>& retained, PlacementAndTiming& facts, std::unordered_set<std::string> old_balancing,
                                 std::string_view pass) -> std::optional<std::string>
{
  facts.balancing_cells = std::move(old_balancing);
  if (!allLegal(retained)) {
    return "unified_opt_checkpoint_unavailable:" + std::string(pass);
  }
  return std::nullopt;
}

auto NeedsSecondCycle(const TimingWindow& endpoints, double target_ns) -> bool
{
  return endpoints.skew() > target_ns;
}

auto OptimizeUnifiedTree(DataManager& manager, std::unique_ptr<Design>& draft, ClockLayout& layout) -> OptimizationSummary
{
  Monitor initial_monitor;
  auto facts = captureFacts(manager);
  if (!facts || !draft->rebuildClockDAG()) {
    return makeFailureSummary("unified_opt_inputs_unavailable");
  }
  facts->environment.routing = facts->routing.get();
  facts->environment.masters = facts->masters;
  facts->environment.timing = facts->timing ? &*facts->timing : nullptr;
  ScopedFastStaContext retained_context;
  auto retained = collect(manager, *draft, layout, *facts, retained_context);
  if (!retained) {
    return makeFailureSummary("unified_opt_initial_checkpoint_unavailable");
  }
  report(*draft, *retained, Checkpoint::kInitial, initial_monitor.getCPUSeconds(), 0U, true);
  std::vector<std::optional<double>> initial_skews;
  initial_skews.reserve(retained->size());
  std::ranges::transform(*retained, std::back_inserter(initial_skews), lateRiseSkew);
  const std::filesystem::path statistics_dir = manager.getConfig().get_statistics_dir();
  if (!writeCapacitance(statistics_dir / "clock_initial_capacitance.tsv", *draft, layout, *retained)) {
    CTSLOG.warn(Loc::current(), "Unified optimization initial capacitance report unavailable");
  }
  std::vector<double> second_delay_area(retained->size());
  std::vector<double> recovery_footprint(retained->size());
  std::vector<double> delay_baseline(retained->size());
  std::vector<bool> second_cycle(retained->size(), false);
  bool repair_uses_second_delay_refresh = false;
  std::size_t accepted_edit_count = 0U;
  std::vector<bool> clock_optimized(retained->size(), false);
  for (const auto& pass : kPassPlan) {
    const auto checkpoint = pass.checkpoint;
    Monitor monitor;
    const auto checkpoint_index = static_cast<unsigned>(checkpoint);
    if (pass.record_recovery_baseline) {
      for (std::size_t clock = 0; clock < retained->size(); ++clock) {
        delay_baseline[clock] = (*retained)[clock].endpoints.latest();
        recovery_footprint[clock] = (*retained)[clock].area_um2;
      }
    }
    if (pass.compute_second_cycle_budget) {
      for (std::size_t clock = 0; clock < retained->size(); ++clock) {
        // Size within the larger of the pre-recovery and post-balance footprints.
        second_delay_area[clock] = std::max((*retained)[clock].area_um2, recovery_footprint[clock]);
        second_cycle[clock] = NeedsSecondCycle((*retained)[clock].endpoints, facts->environment.target_ns);
      }
    }
    if (pass.skip_when_repair_refreshed_second_delay && repair_uses_second_delay_refresh) {
      CTSLOG.info(Loc::current(), "Unified optimization skipped second delay batch: refresh used for electrical repair");
      report(*draft, *retained, checkpoint, monitor.getCPUSeconds(), 0U, true);
      continue;
    }
    std::vector<std::vector<RecordedEdit>> batches(pass.refine ? retained->size() : 0U);
    std::unique_ptr<Design> candidate;
    ClockLayout candidate_layout;
    auto balancing = facts->balancing_cells;
    std::size_t edits = 0;
    std::vector<bool> pass_edited(retained->size(), false);
    bool materialized = true;
    for (std::size_t clock = 0; clock < retained->size(); ++clock) {
      if (pass.require_second_cycle && !second_cycle[clock]) {
        continue;
      }
      const auto& snapshot = (*retained)[clock];
      const double edit_ceiling = resolveEditCeiling(pass.ceiling, second_delay_area[clock], snapshot.area_um2);
      std::optional<unified_cluster::TierTimingModel> clock_timing;
      auto environment = makeClockEnvironment(*facts, snapshot, clock_timing);
      LocalTree tree(environment, snapshot.branches, edit_ceiling);
      if (pass.refine) {
        tree.recordEdits();
      }
      runPass(checkpoint, tree, edit_ceiling, draft->get_clocks()[clock]->get_clock_name(), second_cycle[clock]);
      if (!tree.changed()) {
        continue;
      }
      if (candidate == nullptr) {
        candidate = draft->clone();
        candidate_layout = layout;
      }
      materialized = ApplyLocalTree(*candidate, candidate_layout, clock, checkpoint_index, tree, balancing);
      if (!materialized) {
        break;
      }
      edits += tree.edits();
      pass_edited[clock] = pass_edited[clock] || tree.edits() > 0U;
      if (pass.refine) {
        batches[clock] = tree.takeRecordedEdits();
      }
    }
    if (materialized && candidate != nullptr) {
      materialized = candidate->rebuildClockDAG() && ClockLayoutBuilder::refreshNetGeometry(candidate_layout, *candidate).ok();
    }
    if (materialized && pass.verify_placement) {
      const auto status = verifyPlacement(candidate != nullptr ? *candidate : *draft, manager.getWrapper());
      materialized = status.valid;
    }
    if (!materialized) {
      CTSLOG.warn(Loc::current(), "Unified optimization rejected physical edit batch: pass=", kCheckpoints[checkpoint_index]);
      if (!allLegal(*retained)) {
        return makeFailureSummary("unified_opt_materialization_failed:" + std::string(kCheckpoints[checkpoint_index]));
      }
      candidate.reset();
      if (pass.verify_placement && !verifyPlacement(*draft, manager.getWrapper()).valid) {
        return makeFailureSummary("unified_opt_final_placement_invalid");
      }
    }
    if (candidate == nullptr) {
      if (!allLegal(*retained)) {
        return makeFailureSummary("unified_opt_materialized_drv_unresolved");
      }
      report(*draft, *retained, checkpoint, monitor.getCPUSeconds(), 0U, true);
      continue;
    }
    auto old_balancing = std::exchange(facts->balancing_cells, std::move(balancing));
    ScopedFastStaContext next_context;
    auto next = collect(manager, *candidate, candidate_layout, *facts, next_context, retained_context.id());
    if (!next) {
      const auto pass_name = kCheckpoints[checkpoint_index];
      if (auto failure = RejectUnavailableCheckpoint(*retained, *facts, std::move(old_balancing), pass_name)) {
        return makeFailureSummary(std::move(*failure));
      }
      CTSLOG.warn(Loc::current(), "Unified optimization rejected unavailable physical checkpoint: pass=", pass_name);
      if (pass.verify_placement && !verifyPlacement(*draft, manager.getWrapper()).valid) {
        return makeFailureSummary("unified_opt_final_placement_invalid");
      }
      const double cpu = monitor.getCPUSeconds();
      report(*draft, *retained, checkpoint, cpu, 0U, false);
      report(*draft, *retained, checkpoint, cpu, 0U, true);
      continue;
    }
    if (pass.allow_electrical_repair && !allLegal(*next) && countViolations(*next) < countViolations(*retained)) {
      report(*candidate, *next, checkpoint, monitor.getCPUSeconds(), edits, false);
      const auto repaired = repairMaterializedViolations(*candidate, candidate_layout, *facts, *next, &pass_edited);
      if (!repaired || *repaired == 0U) {
        return makeFailureSummary("unified_opt_materialized_drv_unresolved");
      }
      repair_uses_second_delay_refresh = true;
      edits += *repaired;
      ScopedFastStaContext repaired_context;
      next = collect(manager, *candidate, candidate_layout, *facts, repaired_context, next_context.id() ? next_context.id() : retained_context.id());
      next_context = std::move(repaired_context);
      if (!next) {
        return makeFailureSummary("unified_opt_electrical_repair_checkpoint_unavailable");
      }
    }
    if (accept(checkpoint, *retained, *next, second_delay_area, delay_baseline, facts->environment.target_ns)) {
      draft = std::move(candidate);
      layout = std::move(candidate_layout);
      retained = std::move(next);
      retained_context = std::move(next_context);
      for (std::size_t clock = 0; clock < retained->size(); ++clock) {
        if (pass_edited[clock]) {
          clock_optimized[clock] = true;
        }
      }
    } else {
      report(*draft, *next, checkpoint, monitor.getCPUSeconds(), edits, false);
      facts->balancing_cells = std::move(old_balancing);
      next_context.reset();
      if (!allLegal(*retained)) {
        return makeFailureSummary("unified_opt_materialized_drv_unresolved");
      }
      edits = 0U;
      if (pass.refine) {
        candidate.reset();
        std::optional<std::vector<ClockSnapshot>> confirmed;
        edits = confirmRefinements(manager, draft, layout, *facts, retained_context, checkpoint, *retained, *next, batches, confirmed, &clock_optimized);
        if (confirmed) {
          retained = std::move(confirmed);
        }
      }
      if (pass.verify_placement && edits == 0U && !verifyPlacement(*draft, manager.getWrapper()).valid) {
        return makeFailureSummary("unified_opt_final_placement_invalid");
      }
    }
    accepted_edit_count += edits;
    report(*draft, *retained, checkpoint, monitor.getCPUSeconds(), edits, true);
  }
  auto clock_timing = reportOptimizationResult(*draft, *retained, initial_skews, facts->environment.target_ns);
  if (!writeCapacitance(statistics_dir / "clock_final_capacitance.tsv", *draft, layout, *retained)) {
    CTSLOG.warn(Loc::current(), "Unified optimization final capacitance report unavailable");
  }
  const auto optimized_clock_count = static_cast<std::size_t>(std::count(clock_optimized.begin(), clock_optimized.end(), true));
  return OptimizationSummary{
      .success = true,
      .optimized = true,
      .clock_count = retained->size(),
      .optimized_clock_count = optimized_clock_count,
      .accepted_edit_count = accepted_edit_count,
      .status = "optimized",
      .reason = "n/a",
      .clock_timing = std::move(clock_timing),
  };
}

}  // namespace icts::unified_opt
