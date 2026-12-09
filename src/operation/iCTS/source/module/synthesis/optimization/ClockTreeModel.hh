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
/** @file ClockTreeModel.hh @brief Checkpoint-anchored timing and bounded local clock edits. */
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "routing/legalization/LocalLegalization.hh"
#include "synthesis/model/RouteEstimator.hh"

namespace icts::optimization {

using NodeId = std::size_t;
inline constexpr NodeId kNoNode = std::numeric_limits<NodeId>::max();
inline constexpr double kTimingEpsilonNs = 1e-6;
inline constexpr double kFigureOfMeritTolerance = 1e-9;

using TimingValues = std::array<double, 4>;  // early rise/fall, late rise/fall, by source edge

struct ElectricalSlew
{
  std::array<double, 4> values{};  // early rise/fall, late rise/fall, by local edge
  unsigned valid = 0U;
  auto operator==(const ElectricalSlew&) const -> bool = default;

  auto include(std::size_t edge, double slew) -> void
  {
    values[edge] = std::max(values[edge], slew);
    valid |= 1U << edge;
  }
};

struct Signal
{
  TimingValues arrival{};
  TimingValues slew{};
  std::array<bool, 4> falling{};
  unsigned valid = 0U;
  ElectricalSlew worst_slew{};
  auto operator==(const Signal&) const -> bool = default;

  [[nodiscard]] auto electricalSlew() const -> ElectricalSlew
  {
    auto result = worst_slew;
    for (std::size_t state = 0; state < slew.size(); ++state) {
      if ((valid & (1U << state)) != 0U) {
        result.include((state & 2U) + static_cast<std::size_t>(falling[state]), slew[state]);
      }
    }
    return result;
  }
};

struct TimingWindow
{
  TimingValues min{};
  TimingValues max{};
  unsigned valid = 0U;
  std::size_t endpoints = 0U;
  std::size_t leaf_stages = 0U;

  auto include(const TimingWindow& other, const TimingValues& offset) -> void;
  [[nodiscard]] auto latest() const -> double;
  [[nodiscard]] auto skew() const -> double;
  [[nodiscard]] auto firstDelaySkewBudgetViolation(const TimingWindow& next, bool allow_delay_gain = true) const -> std::optional<std::size_t>;
  [[nodiscard]] auto preservesDelaySkewBudget(const TimingWindow& next, bool allow_delay_gain = true) const -> bool;
  [[nodiscard]] auto acceptsFinalAreaRecovery(const TimingWindow& next, double target_ns, bool require_per_edge = false) const -> bool;
};

struct Branch
{
  std::string net;
  std::string input_pin;
  std::string instance;
  NodeId parent = kNoNode;
  std::vector<NodeId> children;
  const FastStaLibertyCell* cell = nullptr;
  const FastStaLibertyCell* receiver_cell = nullptr;
  Signal signal;  // Absolute at forest roots; incoming delay and input slew elsewhere.
  TimingWindow window;
  Point<int> input;
  Point<int> output;
  std::optional<std::vector<int32_t>> input_layers = std::nullopt;
  std::optional<std::vector<int32_t>> output_layers = std::nullopt;
  std::optional<LocalLegalization::CellPlacement> placement;
  double pin_cap_pf = 0.0;
  double cap_limit_pf = 0.0;
  std::optional<double> driver_cap_limit_pf = std::nullopt;
  std::optional<double> receiver_cap_limit_pf = std::nullopt;
  bool driver_cap_forced = false;
  double cap_pf = 0.0;
  double timing_cap_pf = 0.0;
  double full_track_trunk_load_pf = 0.0;
  double route_load_reserve_pf = 0.0;
  double input_limit_ns = 0.0;
  double output_limit_ns = 0.0;
  std::array<double, 2> input_limit_by_edge_ns{0.0, 0.0};
  std::array<double, 2> output_limit_by_edge_ns{0.0, 0.0};
  bool input_edge_limits_resolved = false;
  bool output_edge_limits_resolved = false;
  ElectricalSlew output_slew{};

  [[nodiscard]] auto inputLimitNs(bool falling) const -> double
  {
    const double edge_limit = input_limit_by_edge_ns[falling ? 1U : 0U];
    return input_edge_limits_resolved || edge_limit > 0.0 ? edge_limit : input_limit_ns;
  }
  [[nodiscard]] auto outputLimitNs(bool falling) const -> double
  {
    const double edge_limit = output_limit_by_edge_ns[falling ? 1U : 0U];
    return output_edge_limits_resolved || edge_limit > 0.0 ? edge_limit : output_limit_ns;
  }
  [[nodiscard]] auto hasInputLimit() const -> bool
  {
    return input_edge_limits_resolved || input_limit_ns > 0.0 || input_limit_by_edge_ns[0] > 0.0 || input_limit_by_edge_ns[1] > 0.0;
  }
  [[nodiscard]] auto hasOutputLimit() const -> bool
  {
    return output_edge_limits_resolved || output_limit_ns > 0.0 || output_limit_by_edge_ns[0] > 0.0 || output_limit_by_edge_ns[1] > 0.0;
  }
  std::size_t fanout_limit = 0;
  bool endpoint = false;
  bool macro = false;
  bool mux_output = false;
  bool clock_gate = false;
  bool active = true;
  bool generated = false;
  bool balancing = false;
  bool resize = false;
  bool move = false;
  bool remove = false;
  bool reconnect = false;
  bool edit_net = false;
  bool new_buffer = false;

  [[nodiscard]] auto driver() const -> bool { return !net.empty() || new_buffer; }
};

struct CouplingResponse
{
  double delay_penalty_ns{};
  double output_slew_ns{};
  TimingValues delay_by_state_ns{};
};

struct CoupledTimingWindows
{
  TimingWindow clock;
  std::vector<TimingWindow> branch_windows;
  std::vector<TimingWindow> padding_limits;
};

struct ClockPathTiming
{
  double skew_ns = 0.0;
  double slack_ns = 0.0;

  [[nodiscard]] auto preserves(const ClockPathTiming& next, double target_ns) const -> bool
  {
    return next.skew_ns <= target_ns + kTimingEpsilonNs
           || (next.skew_ns <= skew_ns + kTimingEpsilonNs && next.slack_ns >= std::min(0.0, slack_ns) - kTimingEpsilonNs);
  }
};

struct ClockPathBudget
{
  NodeId late = kNoNode;
  NodeId early = kNoNode;
  std::size_t late_edge = 0;
  std::size_t early_edge = 0;
  double slack_at_zero_skew_ns = 0.0;
  ClockPathTiming timing;
  double fork_bound_ns = 0.0;

  [[nodiscard]] auto measure(const TimingValues& from, const TimingValues& to) const -> ClockPathTiming
  {
    // The clock skew target compares insertions in the same analysis. Setup
    // and hold use opposite analyses, with the vulnerable end oriented first.
    return {.skew_ns = std::max(from[late_edge] - to[early_edge], from[2U + late_edge] - to[2U + early_edge]),
            .slack_ns = slack_at_zero_skew_ns - (from[2U + late_edge] - to[early_edge])};
  }

  [[nodiscard]] auto preservesAtCheckpoint(const ClockPathBudget& next, double target_ns) const -> bool
  {
    if (!timing.preserves(next.timing, target_ns)) {
      return false;
    }
    if (next.fork_bound_ns <= target_ns + kTimingEpsilonNs) {
      return true;
    }
    // A wide fork has no routing headroom in this direction. Its nominal
    // clock pair can still sit below target while a physical edit worsens
    // both the directed skew and the data path's projected setup/hold slack.
    return next.timing.slack_ns >= std::min(0.0, timing.slack_ns) - kTimingEpsilonNs
           && (next.timing.skew_ns <= timing.skew_ns + kTimingEpsilonNs || next.timing.slack_ns >= timing.slack_ns - kTimingEpsilonNs);
  }
};

struct ClockOptEnv
{
  const icts::RouteEstimator* routing = nullptr;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> placement;
  std::span<const icts::DriverMaster> masters;
  const icts::StageTimingModel* timing = nullptr;
  double cap_limit_pf = 0.0;
  double slew_limit_ns = 0.0;
  double slew_target_ns = 0.0;
  std::array<double, 2> slew_limit_by_edge_ns{0.0, 0.0};
  double robust_slew_limit_ns = std::numeric_limits<double>::infinity();
  double nominal_slew_ns = std::numeric_limits<double>::infinity();
  double min_stage_delay_ns = 0.0;
  std::size_t fanout_limit = 0;
  double target_ns = 0.0;
  const ScopedElectricalLimits* electrical_limits = nullptr;
  const Wrapper* wrapper = nullptr;
  std::string_view clock_name = {};
  std::optional<double> design_slew_limit_ns = std::nullopt;
  std::optional<double> design_cap_limit_pf = std::nullopt;

  [[nodiscard]] auto slewLimitNs(std::size_t edge) const -> double { return slew_limit_by_edge_ns[edge] > 0.0 ? slew_limit_by_edge_ns[edge] : slew_limit_ns; }
};

enum class Objective
{
  kMargin,
  kSlewMargin,
  kLoadedSlewMargin,
  kCriticalMargin,
  kDelay,
  kCriticalDelay,
  kDownsize,
  kEarlyDownsize,
  kFinalDownsize,
  kSlewFundingDownsize,
  kRecovery,
  kFinalMerge,
  kRepeaterCollapse,
  kBalance,
  kPadding,
  kCoalesce,
  kStraighten,
  kPolish,
  kSourceLoad,
};

enum class EditKind
{
  kResize,
  kMove,
  kMoveChain,
  kBypass,
  kBypassWithParentRecenter,
  kMerge,
};

using SourceLoadMoveScore = std::tuple<double, double, double, double>;  // Source cap, adjacent wire cap, skew, latest.

struct ClockTreeEdit
{
  EditKind kind;
  Objective objective;
  NodeId target;
  NodeId keeper = kNoNode;
  std::size_t master_index = kNoNode;
  Point<int> desired_output;
  std::vector<Point<int>> chain_outputs;
  std::optional<CellOrientation> orientation = std::nullopt;
  bool use_baseline = false;
  std::vector<NodeId> direct_nodes;
  NodeId upstream_parent;
};

class ClockTreeModel
{
 public:
  ClockTreeModel(const ClockOptEnv& environment, std::vector<Branch> nodes, double area_ceiling = std::numeric_limits<double>::infinity());
  [[nodiscard]] auto nodes() const -> const std::vector<Branch>& { return _nodes; }
  [[nodiscard]] auto environment() const -> const ClockOptEnv& { return *_environment; }
  [[nodiscard]] auto window(NodeId id) const -> TimingWindow;
  [[nodiscard]] auto window() const -> TimingWindow;
  [[nodiscard]] auto depth(NodeId id) const -> std::size_t;
  [[nodiscard]] auto area() const -> double { return _area; }
  [[nodiscard]] auto utilization(NodeId id, bool include_robust_slew = true) const -> double;
  [[nodiscard]] auto lateOutputSlew(NodeId id) const -> double;
  [[nodiscard]] auto couplingResponse(NodeId id, const FastStaLibertyCell& cell) const -> std::optional<CouplingResponse>;
  [[nodiscard]] auto coupledTimingWindows() const -> CoupledTimingWindows;
  [[nodiscard]] auto independentRouteSkew() const -> double;
  [[nodiscard]] auto routeLoadResponse(NodeId id, const FastStaLibertyCell& cell) const -> std::optional<CouplingResponse>;
  [[nodiscard]] auto wireDominates(NodeId id, double cap_pf) const -> bool;
  [[nodiscard]] auto loadedSlewLimit(double late_slack_ns) const -> double;
  [[nodiscard]] auto leaf(NodeId id) const -> bool;
  [[nodiscard]] auto stageIds() const -> std::vector<NodeId>;
  [[nodiscard]] auto changed() const -> bool { return _edits != 0U; }
  [[nodiscard]] auto edits() const -> std::size_t { return _edits; }
  auto trackSizingEdits() -> void { _track_sizing_edits = true; }
  [[nodiscard]] auto sizingEdits() const -> std::size_t { return _sizing_edits; }
  auto captureEdits() -> void { _capture_edits = true; }
  [[nodiscard]] auto takeCapturedEdits() -> std::vector<ClockTreeEdit>;
  auto replayEdit(const ClockTreeEdit& saved_edit, const TimingWindow* baseline) -> bool;

  [[nodiscard]] auto canResize(NodeId id, const icts::DriverMaster& master) const -> bool;
  auto resize(NodeId id, const icts::DriverMaster& master, Objective objective, const TimingWindow* recovery_baseline = nullptr) -> bool;
  auto strengthenDelayCuts(std::string_view clock = {}, unsigned checkpoint = 0U) -> void;
  auto recoverCouplingSensitivity() -> double;
  auto protectClockPaths(std::span<const ClockPathBudget> paths, double target_ns) -> void;
  auto move(NodeId id, const Point<int>& desired_output, std::optional<CellOrientation> orientation, Objective objective) -> bool;
  auto moveChain(std::span<const NodeId> chain, std::span<const Point<int>> desired_outputs, Objective objective) -> bool;
  [[nodiscard]] auto scoreSourceLoadMove(NodeId id, const Point<int>& desired_output) -> std::optional<SourceLoadMoveScore>;
  [[nodiscard]] auto medianAnchor(NodeId parent, std::span<const NodeId> children) const -> Point<int>;
  auto bypass(NodeId id, Objective objective = Objective::kCriticalDelay) -> bool;
  auto bypassWithParentRecenter(NodeId id, Objective objective) -> bool;
  auto merge(NodeId donor, NodeId keeper, Objective objective, const TimingWindow* recovery_baseline = nullptr) -> bool;
  auto reparent(NodeId child, NodeId to, Objective objective = Objective::kBalance) -> bool;
  auto insert(NodeId parent, std::span<const NodeId> children, const Point<int>& anchor, Objective objective, double area_ceiling,
              std::span<const TimingWindow> padding_limits = {}, std::vector<NodeId>* late_overflow = nullptr) -> bool;
  auto splitLeaf(NodeId donor, std::span<const NodeId> children, const Point<int>& anchor, Objective objective = Objective::kMargin) -> bool;

 private:
  auto addRouteDelay(NodeId id, TimingWindow& timing) const -> void;
  [[nodiscard]] auto exposedLateWindow(NodeId id) const -> TimingWindow;
  [[nodiscard]] auto loadResponse(NodeId id, const FastStaLibertyCell& cell, double from_pf, double to_pf) const -> std::optional<CouplingResponse>;

  struct NetTiming
  {
    double cap_pf = 0.0;
    double timing_cap_pf = 0.0;
    double full_track_load_pf = 0.0;
    double route_load_reserve_pf = 0.0;
    double wire_cap_pf = 0.0;
    double wirelength_um = 0.0;
    std::size_t pin_access_detours = 0U;
    ElectricalSlew output_slew{};
    std::vector<Signal> children;
  };

  struct CachedNet
  {
    const FastStaLibertyCell* cell;
    Signal signal;
    Point<int> output;
    std::optional<std::vector<int32_t>> output_layers;
    std::vector<icts::ClockLoad> loads;
    NetTiming timing;
  };
  struct SizingCache
  {
    // Keep both the incumbent and a speculative price across trial rollback.
    std::unordered_map<NodeId, std::array<std::optional<CachedNet>, 2>> nets;
    NodeId rejected_trunk = kNoNode;
  };

  struct Trial;
  struct EditContext;
  struct ClockPathIndex
  {
    std::vector<ClockPathBudget> paths;
    std::vector<std::vector<std::size_t>> by_endpoint;
    std::array<bool, 4> edge_pairs{};
    double target_ns = 0.0;
  };
  [[nodiscard]] auto preservesClockPaths(const Trial& trial, const TimingWindow& clock) const -> bool;
  struct CutTrial
  {
    std::optional<TimingWindow> after;
    double area_um2 = 0.0;
    std::string_view rejection = "electrical_or_length";
    bool observe_only = false;
  };
  struct InsertionTrial
  {
    std::span<const NodeId> padded;
    std::span<const TimingWindow> padding_limits;
    std::vector<NodeId> late_overflow;
    bool electrically_legal = false;
    bool above_robust_slew = false;
  };
  [[nodiscard]] auto stageCouplingDelay(NodeId id) const -> TimingValues;
  [[nodiscard]] auto price(NodeId id, SizingCache* cache = nullptr) const -> std::optional<NetTiming>;
  [[nodiscard]] auto recalculate(NodeId id) const -> TimingWindow;
  [[nodiscard]] auto root(NodeId id) const -> NodeId;
  [[nodiscard]] auto pose(const icts::DriverMaster& master, const Point<int>& output, std::optional<CellOrientation> orientation) const
      -> std::optional<LocalLegalization::CellPlacement>;
  [[nodiscard]] auto resizeReplacement(NodeId id, const icts::DriverMaster& master, Objective objective) const -> std::optional<Branch>;
  auto applyResize(NodeId id, const icts::DriverMaster& master, Objective objective, const TimingWindow* recovery_baseline, SizingCache* cache) -> bool;
  [[nodiscard]] auto canReconnect(NodeId child, NodeId parent) const -> bool;
  [[nodiscard]] auto hasBalancingHeadroom(NodeId child, std::size_t before, std::size_t after) const -> bool;
  [[nodiscard]] auto balancingAncestors(NodeId id) const -> std::size_t;
  [[nodiscard]] auto newInputPhase(NodeId id) const -> std::array<bool, 4>;
  auto moveImpl(NodeId id, const Point<int>& desired_output, std::optional<CellOrientation> orientation, Objective objective,
                SourceLoadMoveScore* source_load_trial) -> bool;
  auto bypassImpl(NodeId id, Objective objective, bool recenter_parent) -> bool;
  auto recenterBypassParent(std::vector<std::pair<NodeId, Branch>>& changes, NodeId parent, Objective objective) -> bool;
  auto indexRoot(NodeId id, bool add) -> void;
  [[nodiscard]] auto objectiveValue(NodeId id, NodeId source, Objective objective, bool repair) const -> std::optional<double>;
  auto collectAffectedNets(const std::vector<std::pair<NodeId, Branch>>& replacements, Objective objective, Trial& trial, std::set<NodeId>& primary,
                           std::set<NodeId>& affected) const -> void;
  [[nodiscard]] auto repriceAffectedNets(EditContext& ctx, Trial& trial) -> bool;
  auto recomputeDirtyWindows(const EditContext& ctx, Trial& trial) -> void;
  [[nodiscard]] auto evaluateEditAcceptance(const EditContext& ctx, const TimingWindow& after) -> bool;
  auto edit(const std::vector<std::pair<NodeId, Branch>>& replacements, NodeId focus, Objective objective, InsertionTrial* insertion = nullptr,
            const TimingWindow* recovery_baseline = nullptr, CutTrial* cut = nullptr, SourceLoadMoveScore* source_load_trial = nullptr,
            SizingCache* sizing_cache = nullptr) -> bool;
  auto insertStage(std::vector<std::pair<NodeId, Branch>>& changes, NodeId focus, const Point<int>& anchor, Objective objective, double area_ceiling,
                   std::span<const NodeId> padded = {}, std::span<const TimingWindow> padding_limits = {}, std::vector<NodeId>* late_overflow = nullptr)
      -> bool;
  auto mergeImpl(NodeId donor, NodeId keeper, Objective objective, const TimingWindow* recovery_baseline, std::optional<std::size_t> forced_master) -> bool;

  const ClockOptEnv* _environment;
  std::vector<Branch> _nodes;
  std::array<std::multiset<double>, 4> _minima;
  std::array<std::multiset<double>, 4> _maxima;
  double _area_ceiling;
  double _area = 0.0;
  std::size_t _edits = 0U;
  bool _track_sizing_edits = false;
  std::size_t _sizing_edits = 0U;
  bool _capture_edits = false;
  std::vector<ClockTreeEdit> _captured_edits;
  std::shared_ptr<const ClockPathIndex> _clock_paths;
};

auto RepairClockDrv(ClockTreeModel& tree) -> void;
struct CouplingSizingResult
{
  std::size_t funding_downsizes = 0U;
  double freed_area_um2 = 0.0;
  std::size_t sensitivity_upsizes = 0U;
  double spent_area_um2 = 0.0;
  double sensitivity_reduced_ns = 0.0;
};

auto OptimizeClockDelay(ClockTreeModel& tree, bool size_for_coupling = false, std::string_view clock = {}, unsigned checkpoint = 0U) -> CouplingSizingResult;
auto RecoverCouplingMargin(ClockTreeModel& tree) -> CouplingSizingResult;
auto FundLoadedSlewRecovery(ClockTreeModel& tree) -> void;
auto DownsizeEarlyBranch(ClockTreeModel& tree, NodeId id) -> void;
auto RecoverClockArea(ClockTreeModel& tree, bool final_recovery = false) -> void;
auto BalanceClockSkew(ClockTreeModel& tree, double area_ceiling, std::string_view clock_name = {}, unsigned checkpoint = 0U) -> void;
auto StraightenClockChains(ClockTreeModel& tree, Objective objective, std::span<const std::uint8_t> touched_nodes = {}) -> void;
auto RefineClockTree(ClockTreeModel& tree) -> void;

}  // namespace icts::optimization
