// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// ***************************************************************************************
/** @file ClockTreeModelDetails.hh @brief Shared clock-tree value types and timing helpers. */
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
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "routing/legalization/LocalLegalization.hh"
#include "synthesis/model/RouteEstimator.hh"

namespace icts::optimization {

using NodeId = std::size_t;
inline constexpr NodeId kNoNode = std::numeric_limits<NodeId>::max();
inline constexpr double kTimingEpsilonNs = 1e-6;
inline constexpr double kFigureOfMeritTolerance = 1e-9;
inline constexpr std::size_t kBranchObjectSizeLimit = 200U;
inline constexpr unsigned kClockPathEdgeMask = 5U;
inline constexpr std::size_t kClockPathBudgetSize = 72U;
inline constexpr double kSkewToleranceScale = 0.01;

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
  BranchName output_pin;
  TimingValues output_delay{};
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
  double route_load_pf = 0.0;
  [[nodiscard]] auto timingAtRoute(double projected) const -> double { return projected + (timing_cap_pf - route_load_pf); }
  double route_load_reserve_pf = 0.0;
  double output_limit_ns = 0.0;
  std::array<double, 2> output_limit_by_edge_ns{0.0, 0.0};
  ElectricalSlew output_slew{};
  std::size_t fanout_limit = 0;
  bool driver_cap_forced = false;
  bool output_edge_limits_resolved = false;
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
      auto copy = std::make_unique<BranchDriverData>(driverData());
      _driver.reset(copy.release());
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

static_assert(sizeof(Branch) <= kBranchObjectSizeLimit);

inline auto IsSupplyBranch(const Branch& branch, std::span<const Branch> nodes) -> bool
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

  FastStaLaunchRole role = FastStaLaunchRole::kRegister;
  bool gate_check = false;
  bool asynchronous = false;
  bool driver_exit = false;
  bool raw_negative = false;

  [[nodiscard]] auto arrivals(NodeId id, const TimingValues& input, const Branch& branch) const -> TimingValues
  {
    auto values = input;
    if (driver_exit && id == (kind == FastStaTimingCheckKind::kSetup ? late : early)) {
      for (std::size_t state = 0; state < values.size(); ++state) {
        values[state] += branch.driverData().output_delay[state];
      }
    }
    return values;
  }

  [[nodiscard]] auto sharedArrival(NodeId id, TimingValues arrival, const Branch& branch) const -> TimingValues
  {
    if (role == FastStaLaunchRole::kClockData && (driver_exit || (late != id && early != id))) {
      for (std::size_t i = 0; i < arrival.size(); ++i)
        arrival[i] += branch.driverData().output_delay[i];
    }
    return arrival;
  }

  [[nodiscard]] auto ordinarySetup() const -> bool
  {
    return kind == FastStaTimingCheckKind::kSetup && !gate_check && !asynchronous && role == FastStaLaunchRole::kRegister;
  }
  [[nodiscard]] auto maskGate(bool improves_sinks, double previous, double next) const -> bool
  {
    return improves_sinks && gate_check && previous > 0.0 && next > 0.0;
  }
  [[nodiscard]] auto connectsSinks() const -> bool { return role == FastStaLaunchRole::kRegister && late != kNoNode && early != kNoNode && late != early; }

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
    if (!driver_exit && late != kNoNode && late == early && late_edge == early_edge) {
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
    return late_edge == early_edge && (ancestor.valid & (kClockPathEdgeMask << late_edge)) == (kClockPathEdgeMask << late_edge)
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

static_assert(sizeof(ClockPathBudget) == kClockPathBudgetSize);

auto ClockSkewGroups(std::span<const ClockPathBudget> paths, std::size_t nodes) -> std::vector<NodeId>;
auto ImprovesConnectedClockPathSkew(std::span<const ClockPathBudget> before, std::span<const ClockPathBudget> after, std::span<const NodeId> groups,
                                    std::optional<double> improving_domain_target_ns, bool improves_sinks = false, std::vector<std::size_t>* failed = nullptr)
    -> bool;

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
  return kTimingEpsilonNs + std::min({0.001, kSkewToleranceScale * skew_gain_ns, skew_term});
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

}  // namespace icts::optimization
