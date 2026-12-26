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
#include <boost/intrusive_ptr.hpp>
#include <boost/smart_ptr/intrusive_ref_counter.hpp>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "routing/legalization/LocalLegalization.hh"
#include "synthesis/model/RouteEstimator.hh"

namespace icts {
class ClockRowRepair;
}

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
  std::array<double, 2U> late_arrival_sum{};
  std::array<std::size_t, 2U> late_samples{};
  std::size_t generated_depth = 0U;

  auto include(const TimingWindow& other, const TimingValues& offset) -> void;
  [[nodiscard]] auto latest() const -> double;
  [[nodiscard]] auto skew() const -> double;
  [[nodiscard]] auto preservesEarlyEdges(const TimingWindow& next) const -> bool;
  [[nodiscard]] auto firstDelaySkewBudgetViolation(const TimingWindow& next, bool allow_delay_gain = true) const -> std::optional<std::size_t>;
  [[nodiscard]] auto preservesDelaySkewBudget(const TimingWindow& next, bool allow_delay_gain = true) const -> bool;
  [[nodiscard]] auto acceptsFinalAreaRecovery(const TimingWindow& next, double target_ns, bool require_per_edge = false) const -> bool;
};

class BranchPlacement
{
 public:
  using Placement = LocalLegalization::CellPlacement;

  BranchPlacement() = default;
  BranchPlacement(Placement placement) : _value(std::make_shared<Placement>(std::move(placement))) {}
  BranchPlacement(std::nullopt_t) {}

  auto has_value() const -> bool { return static_cast<bool>(_value); }
  explicit operator bool() const { return has_value(); }
  auto reset() -> void { _value.reset(); }

  auto operator->() const -> const Placement* { return _value.get(); }
  auto operator*() const -> const Placement& { return *_value; }
  auto operator->() -> Placement*
  {
    if (_value && !_value.unique()) {
      _value = std::make_shared<Placement>(*_value);
    }
    return _value.get();
  }

 private:
  std::shared_ptr<Placement> _value;
};

class BranchPinLayers
{
 public:
  BranchPinLayers() = default;
  BranchPinLayers(std::vector<int32_t> layers) : BranchPinLayers(std::optional{std::move(layers)}) {}
  BranchPinLayers(std::optional<std::vector<int32_t>> layers)
  {
    if (layers) {
      _layers = std::make_shared<const std::optional<std::vector<int32_t>>>(std::move(layers));
    }
  }

  auto value() const -> const std::optional<std::vector<int32_t>>&
  {
    static const std::optional<std::vector<int32_t>> absent;
    return _layers ? *_layers : absent;
  }

 private:
  std::shared_ptr<const std::optional<std::vector<int32_t>>> _layers;
};

class BranchName
{
 public:
  using Table = std::unordered_set<std::string>;

  BranchName() = default;
  BranchName(const char* text) : BranchName(std::string(text)) {}
  BranchName(std::string text) : _name(text.empty() ? nullptr : std::make_shared<const std::string>(std::move(text))) {}

  static auto intern(const std::shared_ptr<Table>& names, std::string text) -> BranchName
  {
    BranchName result;
    if (!text.empty()) {
      result._name = std::shared_ptr<const std::string>(names, &*names->insert(std::move(text)).first);
    }
    return result;
  }

  auto value() const -> const std::string&
  {
    static const std::string empty;
    return _name ? *_name : empty;
  }
  auto empty() const -> bool { return !_name; }
  void clear() { _name.reset(); }

 private:
  std::shared_ptr<const std::string> _name;
};

struct BranchDriverData : boost::intrusive_ref_counter<BranchDriverData>
{
  BranchName net;
  BranchName instance;
  std::vector<NodeId> children;
  const FastStaLibertyCell* cell = nullptr;
  Point<int> output;
  BranchPinLayers output_layers;
  BranchPlacement placement;
  double cap_limit_pf = 0.0;
  std::optional<double> driver_cap_limit_pf = std::nullopt;
  double cap_pf = 0.0;
  double timing_cap_pf = 0.0;
  double full_track_trunk_load_pf = 0.0;
  double full_track_cap_floor_pf = 0.0;
  double route_load_reserve_pf = 0.0;
  double output_limit_ns = 0.0;
  std::array<double, 2> output_limit_by_edge_ns{0.0, 0.0};
  ElectricalSlew output_slew{};
  std::size_t fanout_limit = 0;
  bool driver_cap_forced = false;
  bool output_edge_limits_resolved = false;

  [[nodiscard]] auto fullTrackCapLimitPf() const -> double { return std::max(cap_limit_pf, full_track_cap_floor_pf); }
};

struct BranchInputData
{
  const FastStaLibertyCell* receiver_cell = nullptr;
  BranchPinLayers input_layers;
  double pin_cap_pf = 0.0;
  std::optional<double> receiver_cap_limit_pf = std::nullopt;
  double input_limit_ns = 0.0;
  std::array<double, 2> input_limit_by_edge_ns{0.0, 0.0};
  bool input_edge_limits_resolved = false;
};

struct Branch
{
  BranchName input_pin;
  NodeId parent = kNoNode;
  std::uint64_t timing_revision = 0U;
  Signal signal;  // Absolute at forest roots; incoming delay and input slew elsewhere.
  Point<int> input;
  std::shared_ptr<const TimingWindow> downstream_window;

  [[nodiscard]] auto driverData() const -> const BranchDriverData&
  {
    static const BranchDriverData empty;
    return _driver ? *_driver : empty;
  }
  auto editDriver() -> BranchDriverData&
  {
    if (!_driver || _driver->use_count() != 1U) {
      _driver.reset(new BranchDriverData(driverData()));
    }
    return *_driver;
  }

  [[nodiscard]] auto inputData() const -> const BranchInputData&
  {
    static const BranchInputData empty;
    return _input ? *_input : empty;
  }
  auto editInput() -> BranchInputData&
  {
    if (!_input || !_input.unique()) {
      _input = std::make_shared<BranchInputData>(inputData());
    }
    return *_input;
  }
  auto setInputData(std::shared_ptr<BranchInputData> input_data) -> void { _input = std::move(input_data); }

  [[nodiscard]] auto inputLimitNs(bool falling) const -> double
  {
    const double edge_limit = inputData().input_limit_by_edge_ns[falling ? 1U : 0U];
    return inputData().input_edge_limits_resolved || edge_limit > 0.0 ? edge_limit : inputData().input_limit_ns;
  }
  [[nodiscard]] auto outputLimitNs(bool falling) const -> double
  {
    const double edge_limit = driverData().output_limit_by_edge_ns[falling ? 1U : 0U];
    return driverData().output_edge_limits_resolved || edge_limit > 0.0 ? edge_limit : driverData().output_limit_ns;
  }
  [[nodiscard]] auto hasInputLimit() const -> bool
  {
    return inputData().input_edge_limits_resolved || inputData().input_limit_ns > 0.0 || inputData().input_limit_by_edge_ns[0] > 0.0
           || inputData().input_limit_by_edge_ns[1] > 0.0;
  }
  [[nodiscard]] auto hasOutputLimit() const -> bool
  {
    return driverData().output_edge_limits_resolved || driverData().output_limit_ns > 0.0 || driverData().output_limit_by_edge_ns[0] > 0.0
           || driverData().output_limit_by_edge_ns[1] > 0.0;
  }
  bool endpoint : 1 = false;
  bool macro : 1 = false;
  bool mux_output : 1 = false;
  bool clock_gate : 1 = false;
  bool active : 1 = true;
  bool generated : 1 = false;
  bool source_net : 1 = false;
  bool balancing : 1 = false;
  bool boundary_delay : 1 = false;
  bool resize : 1 = false;
  bool move : 1 = false;
  bool remove : 1 = false;
  bool reconnect : 1 = false;
  bool repair_reconnect : 1 = false;
  bool edit_net : 1 = false;
  bool new_buffer : 1 = false;
  bool materialized_input_drv : 1 = false;
  bool materialized_output_drv : 1 = false;
  bool conditional_output_repair : 1 = false;
  bool resized_chain_net : 1 = false;
  float virtual_delay_ns = 0.0F;

  [[nodiscard]] auto localWindow() const -> TimingWindow
  {
    if (downstream_window) {
      return *downstream_window;
    }
    if (!active || !endpoint || signal.valid == 0U) {
      return {};
    }
    const double vd = static_cast<double>(virtual_delay_ns);
    TimingValues v{};
    v.fill(vd);
    return TimingWindow{.min = v,
                        .max = v,
                        .valid = signal.valid,
                        .endpoints = 1U,
                        .late_arrival_sum = {(signal.valid & 4U) != 0U ? vd : 0.0, (signal.valid & 8U) != 0U ? vd : 0.0},
                        .late_samples = {(signal.valid & 4U) != 0U, (signal.valid & 8U) != 0U}};
  }

  auto setLocalWindow(TimingWindow window) -> void
  {
    // Terminal windows have zero local delay. Their only state is already
    // present in the endpoint flag and the incoming signal.
    downstream_window = !driverData().children.empty() || generated ? std::make_shared<const TimingWindow>(std::move(window)) : nullptr;
  }

  [[nodiscard]] auto driver() const -> bool { return !driverData().net.empty() || new_buffer; }
  [[nodiscard]] auto netName() const -> const std::string& { return driverData().net.value(); }
  [[nodiscard]] auto inputPinName() const -> const std::string& { return input_pin.value(); }

 private:
  boost::intrusive_ptr<BranchDriverData> _driver;
  std::shared_ptr<BranchInputData> _input;
};

static_assert(sizeof(Branch) <= 200U);

inline auto RequiresFullTrackCap(const Branch& branch, std::span<const Branch> nodes) -> bool
{
  return branch.source_net || branch.resized_chain_net
         || std::ranges::any_of(branch.driverData().children, [&](NodeId child) { return nodes[child].generated; });
}

inline auto DriverExteriorDbu(std::span<const Branch> nodes, NodeId id) -> double
{
  const auto& branch = nodes[id];
  const auto& driver = branch.driverData();
  if (!branch.generated || driver.children.empty()) {
    return 0.0;
  }
  auto low = nodes[driver.children.front()].input;
  auto high = low;
  for (const auto child : driver.children) {
    const auto& point = nodes[child].input;
    low = {std::min(low.get_x(), point.get_x()), std::min(low.get_y(), point.get_y())};
    high = {std::max(high.get_x(), point.get_x()), std::max(high.get_y(), point.get_y())};
  }
  return ManhattanDbu(driver.output, Rect<int>{low, high}.clamp(driver.output));
}

inline auto RequiresDetailedTrunkCap(const Branch& branch, std::span<const Branch> nodes) -> bool
{
  return !branch.clock_gate && !branch.mux_output && !branch.resized_chain_net
         && std::ranges::any_of(branch.driverData().children, [&](NodeId child) { return nodes[child].driver(); });
}

inline auto RequiresDetailedLeafCap(const Branch& branch, std::span<const Branch> nodes) -> bool
{
  return branch.generated && std::ranges::any_of(branch.driverData().children, [&](NodeId child) { return nodes[child].endpoint; });
}

inline auto DrivesOnlyTerminals(const Branch& branch, std::span<const Branch> nodes) -> bool
{
  return branch.generated && std::ranges::all_of(branch.driverData().children, [&](NodeId child) { return nodes[child].endpoint && !nodes[child].driver(); });
}

inline auto ProjectedRouteLoad(const Branch& branch, std::span<const Branch> nodes, const NetParasitics& route, bool independent_route) -> double
{
  return RouteEstimator::projectedDriverLoadPf(route, branch.driverData().cap_limit_pf, RequiresDetailedTrunkCap(branch, nodes),
                                               RequiresDetailedLeafCap(branch, nodes), independent_route);
}

auto DetailedOutputSlew(const Branch& driver, double nominal_load_pf, double projected_load_pf, const ElectricalSlew& nominal_slew)
    -> std::optional<ElectricalSlew>;

struct CouplingResponse
{
  double delay_penalty_ns{};
  double output_slew_ns{};
  TimingValues delay_by_state_ns{};
  double projected_delay_ns = 0.0;
};

auto DetailedRouteDelay(const Branch& branch, double reserve_pf) -> TimingValues;
auto DetailedRouteWireDelay(const ClockRouteSegmentRc& rc, const Branch& driver, const Branch& receiver, double reserve_pf) -> double;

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
    return next.slack_ns >= std::min(0.0, slack_ns) - kTimingEpsilonNs && next.skew_ns <= std::max(target_ns, skew_ns) + kTimingEpsilonNs;
  }

  // A measured edit may move a routed edge by a track relative to its
  // local estimate. This only applies to already over-target pairs with
  // positive reserve. It never funds a new violation or a negative slack.
  [[nodiscard]] auto coversRoutedDrift(const ClockPathTiming& next, double ceiling, double target, double track_delay) const -> bool
  {
    return skew_ns > target && slack_ns > 0.0 && next.slack_ns > 0.0 && track_delay > 0.0 && std::isfinite(track_delay) && next.skew_ns - skew_ns <= track_delay
           && slack_ns - next.slack_ns <= track_delay && next.slack_ns >= next.skew_ns - ceiling;
  }

  [[nodiscard]] auto preservesWithWideFork(const ClockPathTiming& next) const -> bool
  {
    return next.slack_ns >= std::min(0.0, slack_ns) - kTimingEpsilonNs
           && (next.skew_ns <= skew_ns + kTimingEpsilonNs || next.slack_ns >= slack_ns - kTimingEpsilonNs);
  }

  [[nodiscard]] auto coversForkSpread(double fork_bound_ns, double target_ns) const -> bool
  {
    // Keep the directed pair within target and cover the pessimistic
    // difference between its measured skew and the whole fork.
    return skew_ns <= target_ns + kTimingEpsilonNs && slack_ns >= fork_bound_ns - skew_ns + kTimingEpsilonNs;
  }
};

struct ClockFork
{
  NodeId ancestor = kNoNode;
  NodeId late_leg = kNoNode;
  NodeId early_leg = kNoNode;
};

template <typename Parent>
[[nodiscard]] inline auto FindClockForkByParent(NodeId late, std::size_t late_depth, NodeId early, std::size_t early_depth, Parent parent) -> ClockFork
{
  ClockFork fork;
  while (late != early) {
    const bool up_late = late_depth >= early_depth;
    const bool up_early = early_depth >= late_depth;
    if (up_late) {
      fork.late_leg = late;
      late = parent(late);
      --late_depth;
    }
    if (up_early) {
      fork.early_leg = early;
      early = parent(early);
      --early_depth;
    }
  }
  fork.ancestor = late;
  return fork;
}

[[nodiscard]] inline auto FindClockFork(std::span<const Branch> branches, NodeId late, std::size_t late_depth, NodeId early, std::size_t early_depth)
    -> ClockFork
{
  return FindClockForkByParent(late, late_depth, early, early_depth, [&](NodeId id) { return branches[id].parent; });
}

struct ClockPathBudget
{
  NodeId late = kNoNode;
  NodeId early = kNoNode;
  std::uint8_t late_edge = 0U;
  std::uint8_t early_edge = 0U;
  double slack_at_zero_skew_ns = 0.0;
  ClockPathTiming timing;
  double fork_bound_ns = 0.0;
  FastStaTimingCheckKind kind = FastStaTimingCheckKind::kSetup;

  [[nodiscard]] auto connectsSinks() const -> bool { return late != kNoNode && early != kNoNode && late != early; }

  [[nodiscard]] auto needsBalance(const ClockPathTiming& current, double target_ns) const -> bool
  {
    return connectsSinks()
           && (current.skew_ns > target_ns + kTimingEpsilonNs || (kind == FastStaTimingCheckKind::kHold && current.slack_ns < -kTimingEpsilonNs));
  }

  NodeId common_ancestor = kNoNode;
  [[nodiscard]] auto measure(const TimingValues& from, const TimingValues& to, const TimingValues* common = nullptr) const -> ClockPathTiming
  {
    // The clock skew target compares insertions in the same analysis. Setup
    // and hold use opposite analyses, with the vulnerable end oriented first.
    const auto late_state = 2U + late_edge;
    if (late != kNoNode && late == early && late_edge == early_edge) {
      return {.slack_ns = slack_at_zero_skew_ns};
    }
    double cross_skew = from[late_state] - to[early_edge];
    if (common != nullptr && (*common)[late_state] > (*common)[early_edge]) {
      // Subtract the shared prefix from each arrival before comparing the
      // divergent legs. A same-edge check at one pin has no divergent leg.
      cross_skew = (from[late_state] - (*common)[late_state]) - (to[early_edge] - (*common)[early_edge]);
    }
    return {.skew_ns = std::max(from[late_edge] - to[early_edge], from[2U + late_edge] - to[2U + early_edge]), .slack_ns = slack_at_zero_skew_ns - cross_skew};
  }

  [[nodiscard]] auto sharesTransition(const Signal& ancestor) const -> bool
  {
    // Timing states are indexed by source edge. The stored falling flags
    // carry the local polarity through every inverting arc.
    return late_edge == early_edge && (ancestor.valid & (5U << late_edge)) == (5U << late_edge)
           && ancestor.falling[2U + late_edge] == ancestor.falling[early_edge];
  }

  [[nodiscard]] auto preservesAtCheckpoint(const ClockPathBudget& next, double target_ns, bool use_fork_slack = false) const -> bool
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
    return timing.preservesWithWideFork(next.timing) || (use_fork_slack && next.timing.coversForkSpread(next.fork_bound_ns, target_ns));
  }
};

auto ClockSkewGroups(std::span<const ClockPathBudget> paths, std::size_t nodes) -> std::vector<NodeId>;
auto ImprovesConnectedClockPathSkew(std::span<const ClockPathBudget> before, std::span<const ClockPathBudget> after, std::span<const NodeId> groups,
                                    std::optional<double> improving_domain_target_ns) -> bool;

// Allow an already-negative setup check to relinquish accidental useful-skew
// bonus from an unbalanced initial clock tree down to its zero-skew timing
// budget minus the effective skew target, without ever worsening global setup
// WNS or creating a new violation on an already-passing path.
[[nodiscard]] inline auto BalancedSetupSlackFloor(double retained_slack_ns, double slack_at_zero_skew_ns, double setup_wns_floor_ns, double skew_target_ns)
    -> double
{
  if (retained_slack_ns >= 0.0) {
    return 0.0;
  }
  const double balanced = std::min(0.0, slack_at_zero_skew_ns - skew_target_ns);
  return std::max(setup_wns_floor_ns, std::min(retained_slack_ns, balanced));
}

// Absorb sub-picosecond physical route-reextraction jitter on pre-existing
// negative hold paths when global skew improves on independent clock routes,
// without relaxing passing hold checks (>= 0) or tolerating real regressions.
[[nodiscard]] inline auto NegativeHoldReextractionToleranceNs(bool independent_routes, double before_slack_ns, double skew_gain_ns, double reference_skew_ns,
                                                              double track_delay_ns = 0.0) -> double
{
  if (!independent_routes || !(before_slack_ns < 0.0) || !(skew_gain_ns > kTimingEpsilonNs)) {
    return kTimingEpsilonNs;
  }
  const double skew_term = std::max(track_delay_ns, 0.005 * std::max(0.0, reference_skew_ns));
  return kTimingEpsilonNs + std::min({0.001, 0.01 * skew_gain_ns, skew_term});
}

template <typename Depth>
auto ClockForkLegs(const ClockPathBudget& path, std::span<const Branch> branches, Depth depth) -> std::pair<NodeId, NodeId>
{
  const auto fork = FindClockFork(branches, path.late, depth(path.late), path.early, depth(path.early));
  return {fork.late_leg, fork.early_leg};
}

template <typename Depth, typename Window>
auto ClockForkBound(const ClockPathBudget& path, std::span<const Branch> branches, const TimingValues& late_arrival, const TimingValues& early_arrival,
                    Depth depth, Window window) -> double
{
  const auto [high_leg, low_leg] = ClockForkLegs(path, branches, depth);
  const auto latest = high_leg == kNoNode ? late_arrival : window(high_leg, true);
  const auto earliest = low_leg == kNoNode ? early_arrival : window(low_leg, false);
  return std::max(latest[path.late_edge] - earliest[path.early_edge], latest[2U + path.late_edge] - earliest[2U + path.early_edge]);
}

enum class Checkpoint : unsigned
{
  kInitial,
  kElectricalClosure,
  kDelayReduction,
  kPowerAreaRecovery,
  kSkewBalance,
  kPolish,
};

inline constexpr std::array kCheckpointPlan{Checkpoint::kElectricalClosure, Checkpoint::kDelayReduction, Checkpoint::kPowerAreaRecovery,
                                            Checkpoint::kSkewBalance, Checkpoint::kPolish};

auto PreservesCheckpointTiming(Checkpoint checkpoint, const TimingWindow& before, const TimingWindow& after,
                               std::optional<double> skew_target_ns = std::nullopt) -> bool;

struct ClockOptEnv
{
  const icts::RouteEstimator* routing = nullptr;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> placement;
  ClockRowRepair* row_repair = nullptr;
  std::span<const icts::DriverMaster> masters;
  const icts::StageTimingModel* timing = nullptr;
  double cap_limit_pf = 0.0;
  double slew_limit_ns = 0.0;
  double slew_target_ns = 0.0;
  std::array<double, 2> slew_limit_by_edge_ns{0.0, 0.0};
  double robust_slew_limit_ns = std::numeric_limits<double>::infinity();
  double nominal_slew_ns = std::numeric_limits<double>::infinity();
  double min_stage_delay_ns = 0.0;
  double unit_buffer_delay_ns = 0.0;
  std::size_t fanout_limit = 0;
  double target_ns = 0.0;
  const ScopedElectricalLimits* electrical_limits = nullptr;
  const Wrapper* wrapper = nullptr;
  std::string_view clock_name = {};
  std::optional<double> design_slew_limit_ns = std::nullopt;
  std::optional<double> design_cap_limit_pf = std::nullopt;
  std::optional<double> padding_skew_bound_ns = std::nullopt;
  std::optional<std::size_t> padding_depth_limit = std::nullopt;
  bool allow_slack_funded_forks = false;
  bool preserve_closure_depth = false;
  bool compact_repaired_trunks = false;
  bool independent_routes = false;
  bool has_fixed_subtree_boundary = false;
  Checkpoint checkpoint = Checkpoint::kInitial;

  [[nodiscard]] auto slewLimitNs(std::size_t edge) const -> double { return slew_limit_by_edge_ns[edge] > 0.0 ? slew_limit_by_edge_ns[edge] : slew_limit_ns; }
};

enum class Objective
{
  kMargin,
  kMaterializedMargin,
  kSlewMargin,
  kLoadedSlewMargin,
  kCriticalMargin,
  kDelay,
  kCriticalDelay,
  kTrunkSizing,
  kTrunkHeadroom,
  kTrunkRecenter,
  kDownsize,
  kEarlyDownsize,
  kFinalDownsize,
  kSlewFundingDownsize,
  kRecovery,
  kFinalMerge,
  kRepeaterCollapse,
  kLateSubtree,
  kBalance,
  kPadding,
  kCoalesce,
  kStraighten,
  kPolish,
  kPinAccess,
  kSourceLoad,
};

enum class EditKind
{
  kResize,
  kResizeBatch,
  kReparent,
  kDistributeLeaf,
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
  bool before_skew_balance = false;
  std::vector<std::size_t> batch_masters = {};
  bool delay_cut = false;
  bool coupling_recovery = false;
};

struct ClockEvalState;

class ClockTreeModel
{
 public:
  ClockTreeModel(const ClockOptEnv& environment, std::vector<Branch> nodes, double area_ceiling = std::numeric_limits<double>::infinity());
  [[nodiscard]] auto nodes() const -> const std::vector<Branch>& { return _nodes; }
  [[nodiscard]] auto takeNodes() && -> std::vector<Branch> { return std::move(_nodes); }
  [[nodiscard]] auto environment() const -> const ClockOptEnv& { return *_environment; }
  [[nodiscard]] auto window(NodeId id) const -> TimingWindow;
  [[nodiscard]] auto window() const -> TimingWindow;
  [[nodiscard]] auto depth(NodeId id) const -> std::size_t;
  [[nodiscard]] auto canPadToDepth(NodeId child, std::size_t late_leg_depth) const -> bool;
  [[nodiscard]] auto generatedDepth(NodeId id) const -> std::size_t;
  [[nodiscard]] auto lateLegDepth(NodeId subtree) const -> std::size_t;
  [[nodiscard]] auto area() const -> double { return _area; }
  auto retainSkewBound(double skew_ns) -> void
  {
    _retained_skew_bound_ns = skew_ns;
    _rejected_late_sizes.clear();
  }
  [[nodiscard]] auto utilization(NodeId id, bool include_robust_slew = true) const -> double;
  [[nodiscard]] auto lateOutputSlew(NodeId id) const -> double;
  [[nodiscard]] auto couplingResponse(NodeId id, const FastStaLibertyCell& cell) const -> std::optional<CouplingResponse>;
  // Borrowed until a tree edit or journal rollback.
  [[nodiscard]] auto coupledTimingWindows() const -> const CoupledTimingWindows&;
  [[nodiscard]] auto routeExposedSubtree(NodeId id) const -> TimingWindow;
  auto coupledPaddingWindows(std::span<const NodeId> ids, std::vector<TimingWindow>& limits) const -> std::vector<TimingWindow>;
  [[nodiscard]] auto independentRouteSkew() const -> double;
  [[nodiscard]] auto coupledClockWindow() const -> TimingWindow;
  [[nodiscard]] auto routeLoadResponse(NodeId id, const FastStaLibertyCell& cell) const -> std::optional<CouplingResponse>;
  [[nodiscard]] auto wireDominates(NodeId id, double cap_pf) const -> bool;
  [[nodiscard]] auto stageSlewLimit(NodeId id) const -> double;
  [[nodiscard]] auto loadedSlewLimit(double late_slack_ns) const -> double;
  [[nodiscard]] auto leaf(NodeId id) const -> bool;
  [[nodiscard]] auto adjacentPinAccessCrossingUm(NodeId id, Point<int> output) const -> double;
  [[nodiscard]] auto generatedOverlaps(NodeId excluded, const LocalLegalization::CellPlacement& pose) const -> std::size_t;
  [[nodiscard]] auto stageIds() const -> std::vector<NodeId>;
  [[nodiscard]] auto changed() const -> bool { return _edits != 0U; }
  [[nodiscard]] auto hasTopologyEdits() const -> bool { return _topology_edited; }
  [[nodiscard]] auto edits() const -> std::size_t { return _edits; }
  auto trackSizingEdits() -> void { _track_sizing_edits = true; }
  [[nodiscard]] auto sizingEdits() const -> std::size_t { return _sizing_edits; }
  auto captureEdits() -> void { _capture_edits = true; }
  [[nodiscard]] auto takeCapturedEdits() -> std::vector<ClockTreeEdit>;
  auto replayEdit(const ClockTreeEdit& saved_edit, const TimingWindow* baseline) -> bool;

  [[nodiscard]] auto canReconnect(NodeId child, NodeId parent) const -> bool;
  [[nodiscard]] auto canResize(NodeId id, const icts::DriverMaster& master) const -> bool;
  [[nodiscard]] auto lastDownsizeReason() const -> std::string_view { return _downsize_reason; }
  auto resize(NodeId id, const icts::DriverMaster& master, Objective objective, const TimingWindow* recovery_baseline = nullptr) -> bool;
  auto resizeLateSubtree(NodeId id, const icts::DriverMaster& master) -> bool;
  auto resizeEarlyTrunk(NodeId id, const icts::DriverMaster& master, const Point<int>& anchor) -> bool;
  auto sizeCriticalTrunks(std::string_view clock = {}, unsigned checkpoint = 0U) -> bool;
  auto strengthenDelayCuts(std::string_view clock = {}, unsigned checkpoint = 0U) -> void;
  auto sizeDetailedRouteTrunks(double area_ceiling) -> void;
  auto trimLateBoundaryDelay() -> void;
  [[nodiscard]] auto operatingUpgradeArea() const -> double;
  auto recoverCouplingSensitivity(double area_ceiling = std::numeric_limits<double>::infinity()) -> double;
  void recoverTrunkHeadroom();
  struct PathArrival
  {
    TimingValues values{};
    std::size_t depth = 0U;
    std::array<double, 2> route_delay{};

    [[nodiscard]] auto projected() const -> TimingValues { return {values[0], values[1], values[2] + route_delay[0], values[3] + route_delay[1]}; }
  };
  [[nodiscard]] auto pathArrival(NodeId id) const -> PathArrival;
  // The affected forest must be supplied in parent-before-child order.
  auto propagatePathArrivals(std::span<const NodeId> changed, std::span<PathArrival> samples) const -> void;
  auto protectConnectedDelay(const ClockEvalState& before) -> bool;
  auto protectClockPaths(std::span<const ClockPathBudget> paths, double target_ns, std::span<const double> slack_reserve = {},
                         std::span<const ClockPathBudget> retained_paths = {}) -> void;
  [[nodiscard]] auto hasDirectedSkewProgress(const ClockEvalState& before) const -> bool;
  [[nodiscard]] auto hasConnectedClockPaths() const -> bool { return _clock_paths && !_clock_paths->sink_groups.empty(); }
  [[nodiscard]] auto skewCandidates(std::size_t budget, bool require_padding_depth = false) const -> std::vector<ClockPathBudget>;
  struct ClockPathWork
  {
    std::size_t trials = 0U;
    std::size_t checks = 0U;
    std::size_t late_trials = 0U;
    std::size_t late_accepted = 0U;
    std::size_t late_paths = 0U;
    std::size_t late_cap = 0U;
    std::size_t late_slew = 0U;
    std::size_t late_pruned = 0U;
    std::size_t directed_repairs = 0U;
    std::chrono::steady_clock::duration selection{};
    std::chrono::steady_clock::duration verification{};
  };
  [[nodiscard]] auto clockPathWork() const -> const ClockPathWork& { return _path_work; }
  auto beginPaddingJournal() -> void;
  auto keepPaddingPrefix() -> void;
  auto finishPaddingJournal(bool keep) -> void;
  [[nodiscard]] auto preservesPaddedClockPaths() const -> bool;
  using PlacementCheck = std::function<bool(const LocalLegalization::CellPlacement&)>;
  auto move(NodeId id, const Point<int>& desired_output, std::optional<CellOrientation> orientation, Objective objective,
            const PlacementCheck& placement_check = {}) -> bool;
  auto moveChain(std::span<const NodeId> chain, std::span<const Point<int>> desired_outputs, Objective objective) -> bool;
  [[nodiscard]] auto scoreSourceLoadMove(NodeId id, const Point<int>& desired_output) -> std::optional<SourceLoadMoveScore>;
  [[nodiscard]] auto medianAnchor(NodeId parent, std::span<const NodeId> children) const -> Point<int>;
  auto bypass(NodeId id, Objective objective = Objective::kCriticalDelay) -> bool;
  auto bypassWithParentRecenter(NodeId id, Objective objective) -> bool;
  auto downsizeTrunkReceiver(NodeId focus) -> bool;
  auto pullTrunkReceiver(NodeId focus) -> bool;
  auto moveReceiverForElectricalClosure(NodeId receiver, const Point<int>& desired_output) -> bool;
  auto distributeUnderfilledLeaf(NodeId donor, std::span<const NodeId> expected = {}) -> bool;
  auto merge(NodeId donor, NodeId keeper, Objective objective, const TimingWindow* recovery_baseline = nullptr) -> bool;
  auto mergeTrunksAt(NodeId donor, NodeId keeper, const Point<int>& anchor) -> bool;
  auto reparent(NodeId child, NodeId to, Objective objective = Objective::kBalance, std::optional<Point<int>> anchor = std::nullopt) -> bool;
  auto exchangeReceiversForElectricalClosure(NodeId first, NodeId second) -> bool;
  auto exchangeDriveForSkew(NodeId early, NodeId late) -> bool;
  // A trial observer reads the accepted insertion before the dirty edit is undone.
  using InsertionObserver = std::function<void(const ClockTreeModel&, double)>;

  auto insert(NodeId parent, std::span<const NodeId> children, const Point<int>& anchor, Objective objective, double area_ceiling,
              std::span<const TimingWindow> padding_limits = {}, std::vector<NodeId>* late_overflow = nullptr, const InsertionObserver* observe = nullptr)
      -> bool;
  auto splitBranch(NodeId donor, std::span<const NodeId> children, const Point<int>& anchor, Objective objective = Objective::kMargin) -> bool;

 private:
  friend auto DetailedRouteDelay(const Branch& branch, double reserve_pf) -> TimingValues;
  [[nodiscard]] auto masterTiming(const Branch& branch) const -> const MasterTiming*;
  auto addRouteDelay(NodeId id, TimingWindow& timing) const -> void;
  [[nodiscard]] auto exposedLateWindow(NodeId id) const -> TimingWindow;
  [[nodiscard]] auto routeExposedBranchWindow(NodeId id) const -> TimingWindow;
  [[nodiscard]] auto buildCoupledTimingWindows() const -> CoupledTimingWindows;
  [[nodiscard]] auto stageRouteDelay(NodeId id) const -> TimingValues;
  [[nodiscard]] static auto loadResponse(const Branch& stage, const FastStaLibertyCell& cell, double from_pf, double to_pf) -> std::optional<CouplingResponse>;

  struct NetTiming
  {
    double cap_pf = 0.0;
    double timing_cap_pf = 0.0;
    double full_track_load_pf = 0.0;
    double exposed_trunk_load_pf = 0.0;
    double projected_load_pf = 0.0;
    double operating_load_pf = 0.0;
    double operating_slew_ns = 0.0;
    double full_track_wire_cap_pf = 0.0;

    auto projectedTrunkLoadPf(double hard_cap_pf) const -> double
    {
      return full_track_wire_cap_pf > hard_cap_pf / 2.0 ? exposed_trunk_load_pf : full_track_load_pf;
    }
    double route_load_reserve_pf = 0.0;
    double wire_cap_pf = 0.0;
    double wirelength_um = 0.0;
    std::size_t pin_access_detours = 0U;
    ElectricalSlew output_slew{};
    ElectricalSlew projected_output_slew{};
    ElectricalSlew distributed_projected_slew{};
    std::vector<Signal> children;
  };

  struct CachedNet
  {
    const FastStaLibertyCell* cell;
    Signal signal;
    Point<int> output;
    std::optional<std::vector<int32_t>> output_layers;
    std::vector<icts::ClockLoad> loads;
    std::shared_ptr<const NetTiming> timing;
  };
  struct RoutePrice
  {
    std::optional<NetParasitics> parasitics;
    FastStaPiModel pi;
    std::size_t pin_access_detours = 0U;
  };
  struct CachedRoute
  {
    Point<int> output;
    std::optional<std::vector<int32_t>> output_layers;
    std::vector<ClockLoad> loads;
    RoutePrice price;
  };
  struct NetPrices
  {
    std::array<std::optional<CachedNet>, 2> waveforms;
    std::array<std::optional<CachedRoute>, 2> routes;
  };
  enum class EditRejection
  {
    kNone,
    kPlacement,
    kArea,
    kBeforeTiming,
    kAfterTiming,
    kNet,
    kRoute,
    kTrunkCap,
    kCap,
    kOutputSlew,
    kInputSlew,
    kRecovery,
    kObjective,
    kClockPaths,
    kCount,
  };
  auto repairDriverPair(NodeId focus) -> bool;
  auto editChain(std::span<const NodeId> chain, std::span<const Point<int>> desired_outputs, Objective objective, std::span<const DriverMaster* const> masters)
      -> bool;
  friend auto RepairClockDrv(ClockTreeModel& tree, std::span<const NodeId> materialized_violating_nodes, bool measured_only,
                             const std::unordered_set<std::string>* skip_nets, std::unordered_set<std::string>* stalled_nets_out) -> void;
  std::array<std::size_t, static_cast<std::size_t>(EditRejection::kCount)> _repair_rejections{};
  struct SlewRejection
  {
    NodeId driver = kNoNode;
    NodeId node = kNoNode;
    std::size_t edge = 0U;
    double before_ns = 0.0;
    double after_ns = 0.0;
    double limit_ns = 0.0;
    double modeled_ns = 0.0;
  };
  struct SizingCache
  {
    SlewRejection* slew_rejection = nullptr;
    bool capture_resize_group = false;
    NodeId rejected_trunk = kNoNode;
    NodeId rejected_late = kNoNode;
    NodeId rejected_early = kNoNode;
    std::optional<std::size_t> verify_path_first;
    std::optional<std::size_t> rejected_path;
    double rejected_path_excess_ns = 0.0;
    bool rejected_hold = false;
    EditRejection rejection = EditRejection::kNone;
    std::size_t price_queries = 0U;
    std::size_t price_hits = 0U;
    std::size_t route_hits = 0U;
    std::chrono::steady_clock::duration route_time{};
  };

  [[nodiscard]] auto extendPathArrival(NodeId id, PathArrival prefix) const -> PathArrival;
  struct Trial;
  struct EditContext;
  struct ClockPathIndex
  {
    std::vector<ClockPathBudget> paths;
    std::vector<double> slack_reserve;
    std::vector<NodeId> sink_groups;
    std::vector<double> group_skew_ceiling_ns;
    std::vector<double> projected_group_skew_ceiling_ns;
    std::vector<std::pair<NodeId, NodeId>> fork_legs;
    std::vector<std::size_t> fork_offsets;
    std::vector<std::uint32_t> fork_paths;
    std::vector<PathArrival> initial_arrivals;
    std::vector<std::size_t> endpoint_offsets;
    std::vector<std::uint32_t> endpoint_paths;
    std::array<bool, 4> edge_pairs{};
    double target_ns = 0.0;
    double hold_floor_ns = -std::numeric_limits<double>::infinity();
    double projected_hold_floor_ns = -std::numeric_limits<double>::infinity();
    double setup_wns_floor_ns = 0.0;
    double projected_setup_wns_floor_ns = 0.0;
  };
  [[nodiscard]] auto preservesClockPaths(Trial* trial, const TimingWindow& clock, Objective objective, std::vector<std::size_t>* newly_drifted = nullptr,
                                         std::vector<NodeId>* padding_blocked = nullptr, SizingCache* sizing_cache = nullptr,
                                         bool improves_domain_skew = false) const -> bool;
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
    const InsertionObserver* observe = nullptr;
  };
  struct CoupledArrival
  {
    TimingValues values;
    TimingValues route_delay;
    unsigned valid;
    auto operator==(const CoupledArrival&) const -> bool = default;
  };
  struct CoupledWindowCache
  {
    std::uint64_t revision = 0U;
    CoupledArrival arrival{};
    TimingWindow window;
  };
  struct PaddingArrival
  {
    TimingValues values{};
    TimingValues exposure{};
    TimingValues route_delay{};
    unsigned valid = 0U;
    auto operator==(const PaddingArrival&) const -> bool = default;
  };
  struct PaddingWindowCache
  {
    std::uint64_t revision = 0U;
    PaddingArrival arrival;
    TimingWindow exposed;
    TimingWindow quiet;
  };
  struct RouteWindowCache
  {
    std::uint64_t revision = 0U;
    TimingWindow window;
    double skew = 0.0;
  };
  [[nodiscard]] auto paddingArrival(NodeId parent, NodeId child, const PaddingArrival& arrival, bool spatial) const -> PaddingArrival;
  [[nodiscard]] auto paddingSubtree(NodeId id, const PaddingArrival& arrival, bool spatial) const -> const PaddingWindowCache&;
  [[nodiscard]] auto coupledSubtree(NodeId id, const CoupledArrival& arrival, bool spatial) const -> TimingWindow;
  [[nodiscard]] auto independentSubtree(NodeId id) const -> const RouteWindowCache&;
  [[nodiscard]] auto stageCouplingDelay(NodeId id) const -> TimingValues;
  [[nodiscard]] auto price(NodeId id, SizingCache* cache = nullptr) const -> std::shared_ptr<const NetTiming>;
  [[nodiscard]] auto price(NodeId id, NetPrices& prices, SizingCache* cache) const -> std::shared_ptr<const NetTiming>;
  [[nodiscard]] auto recalculate(NodeId id) const -> TimingWindow;
  [[nodiscard]] auto root(NodeId id) const -> NodeId;
  mutable std::optional<LocalLegalization::OccupiedRows> _occupied;
  [[nodiscard]] auto occupied() const -> const LocalLegalization::OccupiedRows&;
  [[nodiscard]] auto placeEdit(LocalLegalization::CellProblem problem, std::span<const NodeId> moving) const -> LocalLegalization::CellOutput;
  [[nodiscard]] auto pose(const icts::DriverMaster& master, const Point<int>& output, std::optional<CellOrientation> orientation,
                          std::span<const NodeId> moving = {}) const -> std::optional<LocalLegalization::CellPlacement>;
  [[nodiscard]] auto resizeReplacement(NodeId id, const icts::DriverMaster& master, Objective objective) const -> std::optional<Branch>;
  auto repairSkewPaths(std::vector<std::pair<NodeId, Branch>> edits, NodeId focus, SizingCache witness, Objective objective) -> bool;
  auto applyResize(NodeId id, const icts::DriverMaster& master, Objective objective, const TimingWindow* recovery_baseline, SizingCache* cache,
                   bool before_skew_balance = false) -> bool;
  [[nodiscard]] auto hasBalancingHeadroom(NodeId child, std::size_t before, std::size_t after) const -> bool;
  [[nodiscard]] auto balancingAncestors(NodeId id) const -> std::size_t;
  [[nodiscard]] auto newInputPhase(NodeId id) const -> std::array<bool, 4>;
  auto moveImpl(NodeId id, const Point<int>& desired_output, std::optional<CellOrientation> orientation, Objective objective,
                SourceLoadMoveScore* source_load_trial, NodeId repair_driver = kNoNode, const PlacementCheck& placement_check = {}) -> bool;
  auto bypassImpl(NodeId id, Objective objective, bool recenter_parent) -> bool;
  auto recenterBypassParent(std::vector<std::pair<NodeId, Branch>>& changes, NodeId parent, Objective objective) -> bool;
  [[nodiscard]] static auto improvesEarlyBranchSkew(Objective objective, const TimingWindow& before, const TimingWindow& after) -> bool;
  [[nodiscard]] auto totalLateArrival() const -> double;
  auto indexRoot(NodeId id, bool add) -> void;
  [[nodiscard]] auto objectiveValue(NodeId id, NodeId source, Objective objective, bool repair) const -> std::optional<double>;
  auto collectAffectedNets(const std::vector<std::pair<NodeId, Branch>>& replacements, Objective objective, Trial& trial, std::set<NodeId>& primary,
                           std::set<NodeId>& affected) const -> void;
  [[nodiscard]] auto repriceAffectedNets(EditContext& ctx, Trial& trial) -> EditRejection;
  auto recomputeDirtyWindows(const EditContext& ctx, Trial& trial) -> void;
  [[nodiscard]] auto evaluateEditAcceptance(const EditContext& ctx, const TimingWindow& after, const Branch& old_stage) -> bool;
  auto edit(const std::vector<std::pair<NodeId, Branch>>& replacements, NodeId focus, Objective objective, InsertionTrial* insertion = nullptr,
            const TimingWindow* recovery_baseline = nullptr, CutTrial* cut = nullptr, SourceLoadMoveScore* source_load_trial = nullptr,
            SizingCache* sizing_cache = nullptr, double* sizing_gain = nullptr, bool before_skew_balance = false, bool probe_trunk_sizing = false) -> bool;
  auto insertStage(std::vector<std::pair<NodeId, Branch>>& changes, NodeId focus, const Point<int>& anchor, Objective objective, double area_ceiling,
                   std::span<const NodeId> padded = {}, std::span<const TimingWindow> padding_limits = {}, std::vector<NodeId>* late_overflow = nullptr,
                   const InsertionObserver* observe = nullptr) -> bool;
  auto mergeImpl(NodeId donor, NodeId keeper, Objective objective, const TimingWindow* recovery_baseline, std::optional<std::size_t> forced_master,
                 std::optional<Point<int>> anchor = std::nullopt) -> bool;

  mutable std::string_view _downsize_reason;
  const ClockOptEnv* _environment;
  std::vector<Branch> _nodes;
  std::set<NodeId> _active_roots;
  std::uint64_t _timing_revision = 1U;
  struct CoupledSnapshot
  {
    std::size_t edits;
    std::vector<std::pair<NodeId, std::uint64_t>> roots;
    CoupledTimingWindows windows;
  };
  mutable std::shared_ptr<const CoupledSnapshot> _coupled_snapshot;
  mutable std::vector<CoupledWindowCache> _coupled_windows;
  mutable std::vector<PaddingWindowCache> _padding_windows;
  mutable std::vector<RouteWindowCache> _route_windows;
  struct StageExposure
  {
    std::uint64_t revision = 0U;
    TimingValues delay{};
  };
  mutable std::unordered_map<NodeId, StageExposure> _route_exposure;
  mutable std::unordered_map<NodeId, StageExposure> _coupling_exposure;
  std::array<std::multiset<double>, 4> _minima;
  std::array<std::multiset<double>, 4> _maxima;
  double _area_ceiling;
  std::optional<double> _retained_skew_bound_ns;
  double _area = 0.0;
  std::size_t _edits = 0U;
  bool _topology_edited = false;
  bool _track_sizing_edits = false;
  std::size_t _sizing_edits = 0U;
  bool _capture_edits = false;
  std::vector<ClockTreeEdit> _captured_edits;
  struct SavedWindow
  {
    NodeId id;
    std::shared_ptr<const TimingWindow> window;
    std::uint64_t revision;
    auto restore(Branch& branch) const -> void
    {
      branch.downstream_window = window;
      branch.timing_revision = revision;
    }
  };
  struct PaddingEdit
  {
    std::size_t node_count;
    std::vector<std::pair<NodeId, Branch>> nodes;
    std::vector<SavedWindow> windows;
    std::set<NodeId> roots;
    std::vector<std::size_t> drifted_paths;
    std::size_t captured_count;
    std::size_t sizing_count;
    double area;
    bool topology_edited;
  };
  std::optional<std::vector<PaddingEdit>> _padding_journal;
  std::shared_ptr<const ClockPathIndex> _clock_paths;
  // Pricing scratch belongs to this proposal and is released before
  // materialized timing. No worker retains a design-sized allocation.
  struct PathScratch
  {
    std::vector<PathArrival> arrivals;
    std::vector<std::uint64_t> sampled;
    std::uint64_t sample_epoch = 0U;
    std::vector<NodeId> prefix;
    std::vector<std::uint32_t> checked;
    std::uint32_t check_epoch = 0U;
  };
  mutable PathScratch _path_scratch;
  std::vector<std::uint32_t> _pending_children;
  std::vector<NodeId> _dirty_nodes;
  std::vector<NodeId> _ready_nodes;
  // Subtree windows are relative to the node input. Only the forest
  // aggregate includes the insertion delay of every root.
  std::vector<bool> _main_sinks;
  std::vector<TimingWindow> _main_windows;
  std::vector<NodeId> _main_slots;
  std::vector<TimingWindow> _main_trial;
  TimingWindow _main_current;
  double _main_skew_limit = 0.0;
  [[nodiscard]] auto mainWindow(NodeId id) const -> TimingWindow;
  auto proposeMainWindow() -> TimingWindow;
  [[nodiscard]] auto preservesMainWindow(const TimingWindow& next, Objective objective) const -> bool;
  std::vector<std::ptrdiff_t> _saved_slots;
  mutable ClockPathWork _path_work;
  std::set<std::pair<NodeId, const FastStaLibertyCell*>> _rejected_late_sizes;
  std::vector<bool> _changed_path_arrivals;
  std::vector<PathArrival> _retained_path_arrivals;
  std::vector<TimingValues> _path_route_delays;
  std::unordered_set<std::size_t> _drifted_clock_paths;
  std::vector<bool> _fork_path_topology_changed;
  std::unordered_set<std::size_t> _drifted_forks_with_new_ancestors;
  bool _retained_wide_forks_verified = false;
  // Keep incumbent and speculative prices across trial rollback. Tree
  // copies share this memo because its keys describe the physical inputs.
  std::shared_ptr<std::unordered_map<NodeId, NetPrices>> _net_prices = std::make_shared<std::unordered_map<NodeId, NetPrices>>();
};

auto RepairClockDrv(ClockTreeModel& tree, std::span<const NodeId> materialized_violating_nodes = {}, bool measured_only = false,
                    const std::unordered_set<std::string>* skip_nets = nullptr, std::unordered_set<std::string>* stalled_nets_out = nullptr) -> void;
struct CouplingSizingResult
{
  std::size_t funding_downsizes = 0U;
  double freed_area_um2 = 0.0;
  std::size_t sensitivity_upsizes = 0U;
  double spent_area_um2 = 0.0;
  double sensitivity_reduced_ns = 0.0;
};

auto OptimizeClockDelay(ClockTreeModel& tree, bool size_for_coupling = false, std::string_view clock = {}, unsigned checkpoint = 0U) -> CouplingSizingResult;
auto RecoverCouplingMargin(ClockTreeModel& tree, double area_ceiling = std::numeric_limits<double>::infinity()) -> CouplingSizingResult;
auto FundLoadedSlewRecovery(ClockTreeModel& tree, double required_area = std::numeric_limits<double>::infinity()) -> void;
auto DownsizeEarlyBranch(ClockTreeModel& tree, NodeId id) -> void;
auto RecoverClockArea(ClockTreeModel& tree, bool final_recovery = false, bool coupling_recovered = false) -> void;
auto BalanceClockSkew(ClockTreeModel& tree, double area_ceiling, std::string_view clock_name = {}, unsigned checkpoint = 0U, bool hidden_minimum = false)
    -> void;
struct LateSubtreeSearch
{
  bool exhausted = false;
};

auto AccelerateLateSubtrees(ClockTreeModel& tree, std::string_view clock_name = {}, LateSubtreeSearch* search = nullptr) -> void;
auto BalanceUnpaddedClockFrontier(ClockTreeModel& tree, std::string_view clock_name, LateSubtreeSearch* search = nullptr, bool hidden_minimum = false) -> void;
auto CollectDownsizeSubtreeStages(std::span<const Branch> branches, NodeId root, std::vector<NodeId>& stages) -> void;
auto StraightenClockChains(ClockTreeModel& tree, Objective objective, std::span<const std::uint8_t> touched_nodes = {}) -> void;
auto CompactClosedRoutes(ClockTreeModel& tree) -> void;
auto RefineClockTree(ClockTreeModel& tree) -> void;
auto RefineClockPinAccess(ClockTreeModel& tree) -> void;

}  // namespace icts::optimization
