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
/** @file ClockEvalState.hh @brief Bind unpublished synthesis geometry to a Tier-2 checkpoint. */
#pragma once

#include <array>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ClockTreeModel.hh"
#include "FastSTA.hh"
#include "FastSTALiberty.hh"
#include "data_manager/policy/ClockCellPolicy.hh"

namespace icts {
class Clock;
class Design;
class ClockLayout;
class ClockLayoutJournal;
class Config;
class Inst;
class Net;
class Pin;
class Wrapper;
}  // namespace icts

namespace icts::optimization {

struct Electrical
{
  struct Violation
  {
    std::string_view kind;
    std::string net;
    std::string pin;
    std::string driver_master;
    double measured;
    double limit;
    bool editable;
  };

  std::size_t cap = 0;
  std::size_t slew = 0;
  std::size_t fanout = 0;
  std::vector<NodeId> violating_nodes;
  std::vector<Violation> diagnostics;

  [[nodiscard]] auto total() const -> std::size_t { return cap + slew + fanout; }
};

struct ClockEvalState
{
  struct EditableSubtreeTiming
  {
    std::string root_instance;
    double skew_ns = 0.0;
    double latest_ns = 0.0;
  };

  std::vector<Branch> branches;
  TimingWindow endpoints;
  Electrical violations;
  std::array<std::size_t, 3> native_violations{};
  std::size_t route_cap_violations = 0U;
  std::size_t projected_slew_violations = 0U;
  std::optional<std::vector<std::string>> external_pad_cap_violations = std::nullopt;
  double late_rise_sum_ns = 0.0;
  std::size_t late_rise_sinks = 0;
  std::size_t buffers = 0;
  double area_um2 = 0.0;
  double slew_target_ns = 0.0;
  std::array<double, 2> slew_limit_by_edge_ns{0.0, 0.0};
  std::string clock_name = {};
  std::vector<ClockPathBudget> clock_paths;
  struct WindowViolation
  {
    double slack_ns = 0.0;
    double slack_at_zero_skew_ns = 0.0;
    NodeId late = kNoNode;
    NodeId early = kNoNode;
    FastStaTimingCheckKind kind = FastStaTimingCheckKind::kSetup;
    FastStaLaunchRole role = FastStaLaunchRole::kRegister;
    bool gate_check = false;
    bool raw_negative = false;
    bool asynchronous = false;
    std::uint8_t late_edge = 0;
    std::uint8_t early_edge = 0;
  };
  static_assert(sizeof(WindowViolation) == 40U);
  std::vector<WindowViolation> window_violations;
  std::vector<double> raw_slack;
  bool windows_complete = true;
  bool has_fixed_subtree_boundary = false;
  bool independent_routes = false;
  std::vector<EditableSubtreeTiming> editable_subtrees;
  [[nodiscard]] auto sharedBoundary() const -> bool { return !independent_routes && has_fixed_subtree_boundary; }
};

struct ClockWns
{
  double setup = 0.0;
  double hold = 0.0;
  bool valid = true;
};

auto EvaluateClockWindows(ClockEvalState& state, const FastStaClockPathLimits* paths) -> void;
auto MeasureClockWns(std::span<const ClockEvalState> clocks) -> ClockWns;
struct DelayConflict
{
  NodeId early;
  NodeId late;
};
auto PreservesClockWindows(const ClockEvalState& before, const ClockEvalState& after, Checkpoint checkpoint, double target_ns,
                           std::vector<DelayConflict>* conflicts = nullptr) -> bool;
auto PreservesMainRise(Checkpoint checkpoint, const ClockEvalState& before, const ClockEvalState& after, double target_ns,
                       std::vector<DelayConflict>* conflicts = nullptr) -> bool;
auto PreservesConnectedDelay(const ClockEvalState& before, const ClockEvalState& after, double target_ns, std::vector<DelayConflict>* conflicts = nullptr)
    -> bool;

struct ConnectedTimingSummary
{
  std::size_t connected_groups = 0U;
  std::size_t unpaired_leaves = 0U;
  double main_connected_leaf_skew_ns = 0.0;
};

auto lateRiseSkew(const ClockEvalState& clock) -> std::optional<double>;
auto reportConnectedTiming(const ClockEvalState& clock, double target_ns, std::string_view label = "Clock timing connectivity") -> ConnectedTimingSummary;

auto PreservesMaterializedElectrical(const ClockEvalState& before, const ClockEvalState& after) -> bool;
auto AcceptElectricalRepair(const ClockEvalState& before, const ClockEvalState& after) -> bool;
auto AcceptAreaBudgetedDelayReduction(const ClockEvalState& before, const ClockEvalState& after, double area_ceiling) -> bool;
auto ExceedsSkewTarget(const TimingWindow& endpoints, double target_ns) -> bool;
auto AcceptSkewBalance(const ClockEvalState& before, const ClockEvalState& after) -> bool;
auto AcceptEditableSubtreeSkewBalance(const ClockEvalState& before, const ClockEvalState& after, double target_ns) -> bool;
auto PreservesEditableSubtreeSkew(const ClockEvalState& before, const ClockEvalState& after, double target_ns) -> bool;
auto AcceptAreaRecovery(const ClockEvalState& before, const ClockEvalState& after, double delay_baseline_ns, double target_ns) -> bool;
auto AcceptFinalAreaRecovery(const ClockEvalState& before, const ClockEvalState& after, double target_ns) -> bool;
enum class SupplyTrace
{
  kNone,
  kElectrical,
  kWindow,
};

auto ExcludeRefinementCulprits(std::vector<ClockTreeEdit>& edits, const ClockEvalState& before, const ClockEvalState& after, double allowed_latest_ns,
                               double allowed_skew_ns, bool protects_clock_paths = false, double target_ns = 0.0,
                               std::span<const std::size_t> failed_checks = {}, std::span<const DelayConflict> conflicts = {},
                               SupplyTrace trace_supply = SupplyTrace::kNone) -> void;

using RouteLoads = std::unordered_map<std::string_view, double>;

struct ClockOptContext
{
  std::unique_ptr<icts::RouteEstimator> routing;
  std::vector<icts::DriverMaster> masters;
  std::shared_ptr<BranchName::Table> branch_names;
  std::unordered_map<std::string, FastStaLibertyCell> fixed_cells;
  FastStaReceiverCellCache receiver_cells;
  ScopedElectricalLimits electrical_limits;
  std::unordered_set<std::string> balancing_cells;
  ClockOptEnv environment;
  std::optional<icts::StageTimingModel> timing;
  std::unordered_map<std::string, double> unbuffered_port_cap_ceilings;
  std::map<std::pair<std::string, std::string>, FastStaClockPathLimits> path_limits;
  const Config* config = nullptr;
  const ClockCellPolicyResult* cell_policy = nullptr;
};

struct DesignNetOwnership
{
  std::unordered_map<const Net*, std::size_t> net_owners;
  std::unordered_set<const Net*> source_nets;
};

auto BuildDesignNetOwnership(const Design& design) -> DesignNetOwnership;
auto ClockSlewLimitByEdge(const Config& config, const SdcClockData& constraints, const std::string& clock_name) -> std::array<double, 2>;

auto EvaluateClockState(const Design& design, const Clock& clock, Wrapper& wrapper, ClockOptContext& facts, const FastSTA& sta, FastStaContextId timing,
                        double slew_target_ns, const std::array<double, 2>& hard_slew_limit_by_edge_ns, const DesignNetOwnership* ownership = nullptr,
                        const RouteLoads* unchanged_routed = nullptr, const std::unordered_set<std::string>* dirty_nets = nullptr)
    -> std::optional<ClockEvalState>;
class ClockPlacementJournal
{
 public:
  ClockPlacementJournal();
  ~ClockPlacementJournal();
  ClockPlacementJournal(const ClockPlacementJournal&) = delete;
  auto operator=(const ClockPlacementJournal&) -> ClockPlacementJournal& = delete;
  auto record(Inst& inst, Pin& input, Pin& output) -> void;
  auto record(Net& net) -> void;
  auto rebuild(Design& design) -> bool;
  auto rollback() noexcept -> void;
  auto commit() noexcept -> void;

 private:
  struct Edit;
  struct Reconnection;
  struct Graph;
  std::vector<Edit> _edits;
  std::vector<Reconnection> _connections;
  std::unordered_set<Net*> _recorded_nets;
  std::unique_ptr<Graph> _graph;
};

// A materialization view lets a checkpoint release all pricing scratch
// before submitting the independently proposed clocks to FastSTA.
struct ClockEditView
{
  const std::vector<Branch>& nodes;
  const Wrapper* wrapper;
  bool topology;
};

auto ApplyClockTreeEdits(Design& design, ClockLayout& layout, std::size_t clock_index, unsigned checkpoint, ClockEditView view,
                         std::unordered_set<std::string>& inserted_balancing, ClockPlacementJournal* placement_undo = nullptr,
                         std::unordered_set<std::string>* edited_nets = nullptr, ClockLayoutJournal* layout_undo = nullptr) -> bool;
auto ApplyClockTreeEdits(Design& design, ClockLayout& layout, std::size_t clock_index, unsigned checkpoint, const ClockTreeModel& tree,
                         std::unordered_set<std::string>& inserted_balancing, ClockPlacementJournal* placement_undo = nullptr,
                         std::unordered_set<std::string>* edited_nets = nullptr, ClockLayoutJournal* layout_undo = nullptr) -> bool;

}  // namespace icts::optimization
