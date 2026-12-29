// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// ***************************************************************************************
/** @file ClockEvalStateWindows.cc @brief Clock path window evaluation helpers. */
#include <omp.h>

#include <algorithm>
#include <boost/unordered/unordered_flat_map.hpp>
#include <cmath>
#include <exception>
#include <limits>
#include <queue>
#include <ranges>
#include <vector>

#include "ClockEvalState.hh"
#include "FastSTALiberty.hh"
#include "Logger.hh"
#include "io/Wrapper.hh"

namespace icts::optimization {
namespace {
constexpr unsigned kEdgeMask = 5U;
// Absolute endpoint windows let a directed fork bound cancel a shared
// clock prefix in the same analysis. Roots in separate trees have no prefix.
struct ClockForkWindows
{
  std::vector<std::size_t> levels;
  std::vector<TimingWindow> windows;

  explicit ClockForkWindows(const std::vector<Branch>& branches) : levels(branches.size()), windows(branches.size())
  {
    std::vector<NodeId> order;
    for (NodeId id = 0; id < branches.size(); ++id) {
      const auto& branch = branches[id];
      if (branch.parent == kNoNode) {
        order.push_back(id);
      }
      if (branch.endpoint) {
        const auto& point = branch.signal;
        windows[id] = {.min = point.arrival, .max = point.arrival, .valid = point.valid, .endpoints = 1U};
      }
    }
    for (std::size_t i = 0; i < order.size(); ++i) {
      const auto id = order[i];
      for (const auto child : branches[id].driverData().children) {
        levels[child] = levels[id] + 1U;
        order.push_back(child);
      }
    }
    for (const auto id : order | std::views::reverse) {
      const auto parent = branches[id].parent;
      if (parent != kNoNode) {
        windows[parent].include(windows[id], {});
      }
    }
  }

  [[nodiscard]] auto bound(const ClockPathBudget& path, const std::vector<Branch>& branches, const TimingValues& high_pin, const TimingValues& low_pin) const
      -> double
  {
    return ClockForkBound(
        path, branches, high_pin, low_pin, [&](NodeId id) { return levels[id] + 1U; },
        [&](NodeId id, bool take_max) { return take_max ? windows[id].max : windows[id].min; });
  }
};

}  // namespace

namespace {

struct WindowWitness
{
  std::uint32_t ref;
  double offset;
  double lower;
  auto operator<(const WindowWitness& other) const -> bool { return lower > other.lower; }
};

auto queueWindowMerge(std::uint32_t ref, const std::vector<double>& raw, std::vector<std::uint32_t>& work) -> bool
{
  if ((ref & CompactLaunchMerge::kMerge) && std::isnan(raw[ref ^ CompactLaunchMerge::kMerge])) {
    work.push_back(ref ^ CompactLaunchMerge::kMerge);
    return true;
  }
  return false;
}

auto resolveWindowPin(ClockEvalState& eval_state, const std::vector<Branch>& branches, const std::vector<NodeId>& pins, std::uint32_t pin, std::uint8_t edge)
    -> NodeId
{
  const auto id = pins[pin];
  const unsigned mask = 5U << edge;
  if (id == kNoNode || (branches[id].signal.valid & mask) != mask) {
    eval_state.windows_complete = false;
    return kNoNode;
  }
  const auto& arrival = branches[id].signal.arrival;
  if (!std::isfinite(arrival[edge]) || !std::isfinite(arrival[edge + 2U]) || arrival[edge] > arrival[edge + 2U]) {
    eval_state.windows_complete = false;
    return kNoNode;
  }
  return id;
}

auto evaluateWindowChecks(ClockEvalState& eval_state, const FastStaClockPathLimits& paths, const std::vector<NodeId>& pins, const ClockForkWindows& forks)
    -> void
{
  const auto output_exit = [&](std::size_t pin) { return pins[pin] != kNoNode && paths.pins[pin] != eval_state.branches[pins[pin]].inputPinName(); };
  constexpr auto tag = CompactLaunchMerge::kMerge;
  std::vector<double> raw(paths.window_merges.size(), std::numeric_limits<double>::quiet_NaN());
  std::vector<bool> refined(paths.window_merges.size());
  std::vector<std::uint32_t> work;
  const auto& branches = eval_state.branches;
  eval_state.window_violations.reserve(paths.windows.size());
  eval_state.raw_slack.resize(paths.windows.size() + paths.checks.size());
  for (const auto& check : paths.windows) {
    const bool setup = check.kind == FastStaTimingCheckKind::kSetup;
    const auto launch_edge = static_cast<std::uint8_t>(check.launch_edge == FastStaTransition::kFall);
    const auto capture_edge = static_cast<std::uint8_t>(check.capture_edge == FastStaTransition::kFall);
    const NodeId capture = check.output_delay ? kNoNode : resolveWindowPin(eval_state, branches, pins, check.capture, capture_edge);
    const double reference = capture == kNoNode ? 0.0 : (setup ? 1.0 : -1.0) * branches[capture].signal.arrival[capture_edge + (setup ? 0U : 2U)];
    const auto bound = [&](std::uint32_t ref, double offset) -> double {
      if (ref & tag) {
        return offset + raw[ref ^ tag];
      }
      const auto launch = resolveWindowPin(eval_state, branches, pins, ref, launch_edge);
      if (launch == kNoNode) {
        return -std::numeric_limits<double>::infinity();
      }
      const auto state = launch_edge + (setup ? 2U : 0U);
      const auto& node = branches[launch];
      return offset + (setup ? -1.0 : 1.0) * (node.signal.arrival[state] + (output_exit(ref) ? node.driverData().output_delay[state] : 0.0));
    };
    queueWindowMerge(check.launch_ref, raw, work);
    while (!work.empty()) {
      const auto id = work.back();
      const auto& merge = paths.window_merges[id];
      if (queueWindowMerge(merge.left_ref, raw, work) || queueWindowMerge(merge.right_ref, raw, work)) {
        continue;
      }
      raw[id] = std::min(bound(merge.left_ref, merge.left_offset_ns), bound(merge.right_ref, merge.right_offset_ns));
      work.pop_back();
    }
    auto& violation = eval_state.window_violations.emplace_back();
    violation.kind = check.kind;
    violation.role = check.role;
    violation.gate_check = check.gate_check;
    violation.asynchronous = check.asynchronous;
    violation.late_edge = setup ? launch_edge : capture_edge;
    violation.early_edge = setup ? capture_edge : launch_edge;
    auto& slack = violation.slack_ns;
    std::priority_queue<WindowWitness> pending;
    const auto enqueue = [&](std::uint32_t ref, double step, double offset) -> void {
      const double lower = reference + offset + bound(ref, step);
      if (lower < slack) {
        pending.push({ref, offset + step, lower});
      }
    };
    enqueue(check.launch_ref, check.offset_ns, 0.0);
    violation.raw_negative = !pending.empty();
    if (!pending.empty())
      eval_state.raw_slack[eval_state.window_violations.size() - 1] = pending.top().lower;
    while (eval_state.windows_complete && !pending.empty() && pending.top().lower < slack) {
      const auto witness = pending.top();
      pending.pop();
      if (check.output_delay) {
        slack = witness.lower;
        break;
      }
      if (witness.ref & tag) {
        const auto id = witness.ref ^ tag;
        if (!refined[id]) {
          refined[id] = true;
          work.push_back(id);
          const auto& merge = paths.window_merges[id];
          enqueue(merge.left_ref, merge.left_offset_ns, witness.offset);
          enqueue(merge.right_ref, merge.right_offset_ns, witness.offset);
        }
        continue;
      }
      const auto launch = pins[witness.ref];
      const ClockPathBudget path{.late = setup ? launch : capture,
                                 .early = setup ? capture : launch,
                                 .late_edge = setup ? launch_edge : capture_edge,
                                 .early_edge = setup ? capture_edge : launch_edge,
                                 .slack_at_zero_skew_ns = witness.offset,
                                 .timing = {},
                                 .kind = check.kind,
                                 .role = check.role,
                                 .gate_check = check.gate_check,
                                 .asynchronous = check.asynchronous,
                                 .driver_exit = output_exit(witness.ref)};
      const auto fork = FindClockFork(branches, launch, forks.levels[launch] + 1U, capture, forks.levels[capture] + 1U);
      const auto* common = fork.ancestor == kNoNode ? nullptr : &branches[fork.ancestor].signal;
      const auto prefix = common ? path.sharedArrival(fork.ancestor, common->arrival, branches[fork.ancestor]) : TimingValues{};
      const auto measured = path.measure(path.arrivals(path.late, branches[path.late].signal.arrival, branches[path.late]),
                                         path.arrivals(path.early, branches[path.early].signal.arrival, branches[path.early]),
                                         common != nullptr && path.sharesTransition(*common) ? &prefix : nullptr);
      if (violation.late == kNoNode) {
        violation.late = path.late;
        violation.early = path.early;
      }
      if (measured.slack_ns < slack) {
        slack = measured.slack_ns;
        violation.slack_at_zero_skew_ns = witness.offset;
        violation.late = path.late;
        violation.early = path.early;
      }
    }
    for (const auto id : work) {
      refined[id] = false;
    }
    work.clear();
    eval_state.windows_complete &= std::isfinite(slack);
  }
}

auto evaluateClockPath(ClockEvalState& eval_state, const FastStaClockPathLimits& paths, const std::vector<NodeId>& pins, const ClockForkWindows& forks,
                       std::size_t index) -> void
{
  const auto& branches = eval_state.branches;
  const auto& check = paths.checks[index];
  const auto late = pins[check.late_pin];
  const auto early = pins[check.early_pin];
  if (late == kNoNode || early == kNoNode) {
    return;
  }
  const auto& late_signal = branches[late].signal;
  const auto& early_signal = branches[early].signal;
  const auto high = static_cast<std::uint8_t>(check.late_edge == FastStaTransition::kFall);
  const auto low = static_cast<std::uint8_t>(check.early_edge == FastStaTransition::kFall);
  const auto has_edge = [](const Signal& point, std::size_t edge) -> bool { return (point.valid & (kEdgeMask << edge)) == (kEdgeMask << edge); };
  if (!has_edge(late_signal, high) || !has_edge(early_signal, low)) {
    return;
  }
  const auto output_exit = [&](std::size_t pin) { return pins[pin] != kNoNode && paths.pins[pin] != branches[pins[pin]].inputPinName(); };
  auto& path = eval_state.clock_paths[index];
  path = {.late = late,
          .early = early,
          .late_edge = high,
          .early_edge = low,
          .slack_at_zero_skew_ns = check.slack_at_zero_skew_ns,
          .timing = {},
          .kind = check.kind,
          .role = check.role,
          .gate_check = check.gate_check || branches[late].clock_gate || branches[early].clock_gate,
          .asynchronous = check.asynchronous,
          .driver_exit = output_exit(check.kind == FastStaTimingCheckKind::kSetup ? check.late_pin : check.early_pin)};
  const auto fork = FindClockFork(branches, late, forks.levels[late] + 1U, early, forks.levels[early] + 1U);
  path.common_ancestor = fork.ancestor;
  const auto* common = fork.ancestor == kNoNode ? nullptr : &branches[fork.ancestor].signal;
  // FastSTA removes its raw clock skew when extracting the zero-skew
  // budget. Apply common-path removal here for both checkpoints.
  const auto prefix = common ? path.sharedArrival(fork.ancestor, common->arrival, branches[fork.ancestor]) : TimingValues{};
  const auto from = path.arrivals(late, late_signal.arrival, branches[late]);
  const auto to = path.arrivals(early, early_signal.arrival, branches[early]);
  path.timing = path.measure(from, to, common != nullptr && path.sharesTransition(*common) ? &prefix : nullptr);
  const double slack = check.slack_at_zero_skew_ns - (from[2U + high] - to[low]);
  path.raw_negative = slack < 0;
  eval_state.raw_slack[paths.windows.size() + index] = std::min(0.0, slack);
  path.fork_bound_ns = forks.bound(path, eval_state.branches, late_signal.arrival, early_signal.arrival);
}

auto evaluateClockPaths(ClockEvalState& eval_state, const FastStaClockPathLimits& paths, const std::vector<NodeId>& pins, const ClockForkWindows& forks) -> void
{
  eval_state.clock_paths.assign(paths.checks.size(), {});
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
  std::exception_ptr path_exception;
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && paths.checks.size() >= 4096U)
  for (std::ptrdiff_t index = 0; index < std::ssize(paths.checks); ++index) {
    try {
      evaluateClockPath(eval_state, paths, pins, forks, static_cast<std::size_t>(index));
    } catch (...) {
#pragma omp critical
      if (!path_exception) {
        path_exception = std::current_exception();
      }
    }
  }
  if (path_exception) {
    std::rethrow_exception(path_exception);
  }
}

}  // namespace

auto EvaluateClockWindows(ClockEvalState& eval_state, const FastStaClockPathLimits* capture_limits) -> void
{
  eval_state.window_violations.clear();
  eval_state.raw_slack.clear();
  eval_state.windows_complete = capture_limits != nullptr;
  if (!capture_limits) {
    eval_state.clock_paths.clear();
    return;
  }
  const auto& paths = *capture_limits;
  boost::unordered_flat_map<std::string_view, NodeId> endpoints;
  endpoints.reserve(paths.pins.size());
  for (NodeId id = 0; id < eval_state.branches.size(); ++id) {
    const auto& branch = eval_state.branches[id];
    if (branch.endpoint || branch.clock_gate) {
      endpoints.emplace(branch.input_pin.value(), id);
    }
    if (branch.driver() && !branch.driverData().output_pin.value().empty()) {
      endpoints.emplace(branch.driverData().output_pin.value(), id);
    }
  }
  std::vector<NodeId> pins;
  pins.reserve(paths.pins.size());
  for (const auto& name : paths.pins) {
    const auto endpoint = endpoints.find(name);
    pins.push_back(endpoint == endpoints.end() ? kNoNode : endpoint->second);
  }
  const ClockForkWindows forks(eval_state.branches);
  evaluateWindowChecks(eval_state, paths, pins, forks);
  evaluateClockPaths(eval_state, paths, pins, forks);
}

namespace {

struct Arrival
{
  NodeId id;
  TimingValues times;
  unsigned valid;
};

auto markArrivalViolation(std::span<const Branch> nodes, const TimingWindow& timing, double allowed_latest_ns, double allowed_skew_ns, const Arrival& arrival,
                          std::vector<bool>& result) -> void
{
  const auto& node = nodes[arrival.id];
  if (!node.endpoint) {
    return;
  }
  for (std::size_t state = 2U; state < arrival.times.size(); ++state) {
    const double eff_t = arrival.times[state] + node.virtual_delay_ns;
    if ((timing.valid & arrival.valid & (1U << state)) == 0U || (eff_t <= allowed_latest_ns && eff_t >= timing.max[state] - allowed_skew_ns)) {
      continue;
    }
    for (auto id = arrival.id; id != kNoNode && !result[id]; id = nodes[id].parent) {
      result[id] = true;
    }
    return;
  }
}

auto childArrival(std::span<const Branch> nodes, const Arrival& parent, NodeId child) -> Arrival
{
  auto times = parent.times;
  for (std::size_t state = 2U; state < times.size(); ++state) {
    times[state] += nodes[child].signal.arrival[state];
  }
  return {child, times, parent.valid & nodes[child].signal.valid};
}

auto markTimingViolations(std::span<const Branch> nodes, const TimingWindow& timing, double allowed_latest_ns, double allowed_skew_ns) -> std::vector<bool>
{
  std::vector<bool> result(nodes.size(), false);
  if (timing.latest() <= allowed_latest_ns && timing.skew() <= allowed_skew_ns) {
    return result;
  }
  std::vector<Arrival> pending;
  for (NodeId id = 0; id < nodes.size(); ++id) {
    if (nodes[id].parent == kNoNode) {
      pending.push_back({id, nodes[id].signal.arrival, nodes[id].signal.valid});
    }
  }
  while (!pending.empty()) {
    const auto arrival = pending.back();
    pending.pop_back();
    markArrivalViolation(nodes, timing, allowed_latest_ns, allowed_skew_ns, arrival, result);
    for (const auto child : nodes[arrival.id].driverData().children) {
      pending.push_back(childArrival(nodes, arrival, child));
    }
  }
  return result;
}

}  // namespace

auto ExcludeRefinementCulprits(std::vector<ClockTreeEdit>& edits, const ClockEvalState& before, const ClockEvalState& after, double allowed_latest_ns,
                               double allowed_skew_ns, bool protects_clock_paths, double target_ns, std::span<const std::size_t> failed_checks,
                               std::span<const DelayConflict> conflicts, SupplyTrace trace_supply) -> void
{
  const auto& nodes = after.branches;
  const auto timing_path = markTimingViolations(nodes, after.endpoints, allowed_latest_ns, allowed_skew_ns);
  std::unordered_set<std::string_view> violating_names;
  const auto mark_branch = [&](const Branch& branch) -> void {
    for (const auto* name : {&branch.driverData().net, &branch.driverData().instance, &branch.input_pin}) {
      if (!name->empty()) {
        violating_names.insert(name->value());
      }
    }
  };
  const auto mark = [&](NodeId id) -> void { mark_branch(nodes[id]); };
  // The measured branch names map back to the pre-edit journal even when
  // materialization renumbered nodes.
  const auto depth = [&](NodeId id) {
    std::size_t result = 0;
    for (; id != kNoNode; id = nodes[id].parent) {
      ++result;
    }
    return result;
  };
  const bool shared_supply = trace_supply == SupplyTrace::kWindow && !conflicts.empty();
  const bool supply_conflict = trace_supply == SupplyTrace::kElectrical && !after.violations.violating_nodes.empty();
  std::vector<bool> traced(shared_supply || supply_conflict ? nodes.size() : 0U);
  const auto trace = [&](NodeId id) -> void {
    for (; id < nodes.size() && !traced[id]; id = nodes[id].parent) {
      traced[id] = true;
      mark(id);
    }
  };
  for (const auto& [early, late] : conflicts) {
    if (shared_supply) {
      trace(early);
      trace(late);
      continue;
    }
    const auto fork = FindClockFork(nodes, late, depth(late), early, depth(early)).ancestor;
    for (auto id : {early, late}) {
      for (; id != fork && id != kNoNode; id = nodes[id].parent) {
        mark(id);
      }
    }
    if (fork != kNoNode) {
      mark(fork);
    }
  }
  if ((protects_clock_paths || !failed_checks.empty()) && before.clock_paths.size() == after.clock_paths.size()) {
    std::vector<bool> visited_before(before.branches.size()), visited_after(nodes.size());
    const auto mark_ancestors = [&](const std::vector<Branch>& tree, NodeId start) -> void {
      auto& visited = &tree == &nodes ? visited_after : visited_before;
      for (auto id = start; id < tree.size() && !visited[id]; id = tree[id].parent) {
        visited[id] = true;
        mark_branch(tree[id]);
      }
    };
    for (std::size_t i = 0U; i < before.clock_paths.size(); ++i) {
      const auto& prev = before.clock_paths[i];
      const auto& next = after.clock_paths[i];
      if (prev.late == kNoNode) {
        continue;
      }
      if ((protects_clock_paths && (next.late == kNoNode || !prev.preservesAtCheckpoint(next, target_ns))) || std::ranges::binary_search(failed_checks, i)) {
        mark_ancestors(before.branches, prev.late);
        mark_ancestors(before.branches, prev.early);
        if (next.late != kNoNode) {
          mark_ancestors(nodes, next.late);
          mark_ancestors(nodes, next.early);
        }
      }
    }
  }
  // A receiver may see the waveform of a changed ancestor through
  // unchanged repeaters. Trace the measured supply cone, whose IDs can
  // differ from the journal after reparenting or removing a stage.
  for (auto id : after.violations.violating_nodes) {
    if (!supply_conflict) {
      mark(id);
      continue;
    }
    trace(id);
  }
  for (NodeId id = 0; id < timing_path.size(); ++id) {
    if (timing_path[id]) {
      mark(id);
    }
  }
  const auto matches = [&](NodeId id) -> bool {
    if (id >= before.branches.size()) {
      return false;
    }
    const auto& branch = before.branches[id];
    return violating_names.contains(branch.driverData().net.value()) || violating_names.contains(branch.driverData().instance.value())
           || violating_names.contains(branch.input_pin.value());
  };
  if (!failed_checks.empty() || supply_conflict || shared_supply) {
    // A sibling's input move or resize changes the same supply net even
    // if the sibling is outside the failed path itself.
    const auto implicated
        = [&](NodeId id) -> bool { return matches(id) || (shared_supply && id < before.branches.size() && matches(before.branches[id].parent)); };
    std::erase_if(edits, [&](const auto& edit) -> bool { return matches(edit.upstream_parent) || std::ranges::any_of(edit.direct_nodes, implicated); });
    return;
  }
  if (std::erase_if(edits, [&](const auto& edit) -> bool { return std::ranges::any_of(edit.direct_nodes, matches); }) > 0U) {
    return;
  }
  const auto upstream = [&](const ClockTreeEdit& edit) -> bool { return matches(edit.upstream_parent); };
  const auto count = std::ranges::count_if(edits, upstream);
  if (count != 0 && (edits.size() == 1U || static_cast<std::size_t>(count) < edits.size())) {
    std::erase_if(edits, upstream);
  }
}

}  // namespace icts::optimization
