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
#include "ClockTreeBuilder.hh"

#include <omp.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <exception>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ClusterSynthesizer.hh"
#include "FastSTA.hh"
#include "FastSTALiberty.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "config/Config.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"

namespace icts::clustering {
namespace {

struct BoundaryTiming
{
  explicit BoundaryTiming(const std::optional<FastStaClockGraph>& graph)
  {
    if (!graph) {
      return;
    }
    pins.reserve(graph->nodes.size());
    nodes.reserve(graph->nodes.size());
    children.reserve(graph->nodes.size());
    for (const auto& node : graph->nodes) {
      pins.emplace(node.name, &node);
      nodes.emplace(node.id, &node);
    }
    for (const auto& edge : graph->edges) {
      children[edge.from_node_id].push_back({edge.to_node_id, edge.cell_arc});
      parents[edge.to_node_id].push_back(edge.from_node_id);
    }
  }

  auto at(std::string_view name) const -> const FastStaClockGraphNode*
  {
    const auto found = pins.find(name);
    return found == pins.end() ? nullptr : found->second;
  }

  auto slew(const Pin& pin, double fallback, FastStaClockGraphAnalysis analysis = FastStaClockGraphAnalysis::kLate) const -> EdgeValues
  {
    std::array<std::optional<double>, 2U> resolved{};
    std::array<std::optional<double>, 2U> late_fallback{};
    if (const auto* node = at(Design::getPinFullName(&pin)); node != nullptr) {
      for (const auto& state : node->timing_states) {
        if (!std::isfinite(state.slew_ns)) {
          continue;
        }
        const auto edge = state.local_transition == FastStaClockGraphTransition::kRise ? 0U : 1U;
        if (state.analysis == FastStaClockGraphAnalysis::kLate) {
          late_fallback[edge] = late_fallback[edge].has_value() ? std::max(*late_fallback[edge], state.slew_ns) : state.slew_ns;
        }
        if (state.analysis == analysis) {
          if (analysis == FastStaClockGraphAnalysis::kEarly) {
            resolved[edge] = resolved[edge].has_value() ? std::min(*resolved[edge], state.slew_ns) : state.slew_ns;
          } else {
            resolved[edge] = resolved[edge].has_value() ? std::max(*resolved[edge], state.slew_ns) : state.slew_ns;
          }
        }
      }
    }
    return {
        resolved[0].value_or(late_fallback[0].value_or(fallback)),
        resolved[1].value_or(late_fallback[1].value_or(fallback)),
    };
  }

  auto hasDownstreamLoads(const FastStaClockGraphNode* node) const -> bool { return node != nullptr && children.contains(node->id); }

  // A summary uses absolute time within each source edge and analysis. When
  // a region publishes, its old fanout is cut at the priced reference pin.
  // Bottom-up construction resolves each remaining subtree only once.
  struct Window
  {
    double min_ns = std::numeric_limits<double>::infinity();
    double max_ns = -std::numeric_limits<double>::infinity();
    void include(double min, double max)
    {
      min_ns = std::min(min_ns, min);
      max_ns = std::max(max_ns, max);
    }
  };

  struct Summary
  {
    std::array<Window, 4U> events;
    std::size_t endpoints = 0;
    std::size_t max_depth = 0U;
    std::size_t generated_depth = 0U;
    std::size_t buffer_count = 0U;
    bool rebuilt = false;
  };

  struct Child
  {
    FastStaNodeId id;
    bool cell_arc;
  };

  static auto eventIndex(const FastStaClockGraphTimingState& state) -> std::size_t
  {
    return static_cast<std::size_t>(state.analysis == FastStaClockGraphAnalysis::kLate) * 2U
           + static_cast<std::size_t>(state.source_transition == FastStaClockGraphTransition::kFall);
  }

  static auto localEdge(const FastStaClockGraphTimingState& state) -> std::size_t
  {
    return static_cast<std::size_t>(state.local_transition == FastStaClockGraphTransition::kFall);
  }

  void publish(const Pin& pin, BoundaryArrivalWindow window)
  {
    if (const auto* node = at(Design::getPinFullName(&pin)); node != nullptr && !node->inactive) {
      built_windows.insert_or_assign(node->id, window);
      // A prior query can have cached the preserved prefix. Only its already
      // computed ancestors can contain the replaced window.
      std::vector<FastStaNodeId> dirty{node->id};
      for (std::size_t i = 0; i < dirty.size(); ++i) {
        if (summaries.erase(dirty[i]) != 0) {
          if (const auto found = parents.find(dirty[i]); found != parents.end()) {
            dirty.insert(dirty.end(), found->second.begin(), found->second.end());
          }
        }
      }
    }
  }

  struct DownstreamWindowResult
  {
    bool has_active_terminals = false;
    bool used_built_window = false;
  };

  auto applyDownstreamWindow(const FastStaClockGraphNode* boundary, ClockLoad& load) -> DownstreamWindowResult
  {
    if (const auto built = built_windows.find(boundary->id); built != built_windows.end()) {
      load.arrival_min_ns = built->second.min_ns;
      load.arrival_max_ns = built->second.max_ns;
      load.sink_weight = built->second.endpoints;
      load.downstream_depth = built->second.max_depth;
      load.downstream_generated_depth = built->second.generated_depth;
      load.downstream_buffers = built->second.buffer_count;
      load.late_arrivals = built->second.late;
      return {true, true};
    }
    const auto& next = children.at(boundary->id);
    Window downstream;
    std::size_t endpoints = 0;
    std::size_t max_depth = 0U;
    std::size_t generated_depth = 0U;
    std::size_t buffer_count = 0U;
    bool rebuilt = false;
    for (const auto& [child, cell_arc] : next) {
      const auto& summary = summarize(child);
      endpoints += summary.endpoints;
      if (summary.endpoints != 0U) {
        max_depth = std::max(max_depth, summary.max_depth + cell_arc);
        generated_depth = std::max(generated_depth, summary.generated_depth);
      }
      buffer_count += summary.buffer_count;
      rebuilt |= summary.rebuilt;
      for (const auto& origin : boundary->timing_states) {
        const auto& event = summary.events[eventIndex(origin)];
        if (std::isfinite(origin.arrival_ns) && std::isfinite(event.max_ns) && event.max_ns >= origin.arrival_ns) {
          downstream.include(std::max(0.0, event.min_ns - origin.arrival_ns), event.max_ns - origin.arrival_ns);
          if (origin.analysis == FastStaClockGraphAnalysis::kLate) {
            const auto edge = localEdge(origin);
            auto& late = load.late_arrivals;
            late.min_ns[edge] = std::min(late.min_ns[edge], std::max(0.0, event.min_ns - origin.arrival_ns));
            late.max_ns[edge] = std::max(late.max_ns[edge], event.max_ns - origin.arrival_ns);
          }
        }
      }
    }
    if (endpoints == 0 || !std::isfinite(downstream.min_ns)) {
      return {};
    }
    load.arrival_min_ns = downstream.min_ns;
    load.arrival_max_ns = downstream.max_ns;
    load.sink_weight = endpoints;
    load.downstream_depth = max_depth;
    load.downstream_generated_depth = generated_depth;
    load.downstream_buffers = buffer_count;
    return {true, rebuilt};
  }

  auto summarize(FastStaNodeId root) -> const Summary&
  {
    std::vector<std::pair<FastStaNodeId, bool>> pending{{root, false}};
    while (!pending.empty()) {
      const auto [id, expanded] = pending.back();
      pending.pop_back();
      if (summaries.contains(id)) {
        continue;
      }
      const auto& node = *nodes.at(id);
      const auto built = built_windows.find(id);
      const auto next = children.find(id);
      if (!expanded && built == built_windows.end() && next != children.end()) {
        pending.emplace_back(id, true);
        for (const auto& [child, cell_arc] : next->second) {
          pending.emplace_back(child, false);
        }
        continue;
      }
      auto& result = summaries[id];
      if (built != built_windows.end()) {
        result.rebuilt = true;
        result.endpoints = built->second.endpoints;
        result.max_depth = built->second.max_depth;
        result.generated_depth = built->second.generated_depth;
        result.buffer_count = built->second.buffer_count;
        for (const auto& state : node.timing_states) {
          if (std::isfinite(state.arrival_ns)) {
            const auto& window = built->second;
            const auto edge = localEdge(state);
            const bool late = state.analysis == FastStaClockGraphAnalysis::kLate;
            result.events[eventIndex(state)].include(state.arrival_ns + (late ? window.late.min_ns[edge] : window.min_ns),
                                                     state.arrival_ns + (late ? window.late.max_ns[edge] : window.max_ns));
          }
        }
        continue;
      }
      if (node.sink && !node.inactive) {
        result.endpoints = 1;
        for (const auto& state : node.timing_states) {
          if (std::isfinite(state.arrival_ns)) {
            result.events[eventIndex(state)].include(state.arrival_ns, state.arrival_ns);
          }
        }
      }
      if (next != children.end()) {
        for (const auto& [child, cell_arc] : next->second) {
          const auto& downstream = summaries.at(child);
          result.endpoints += downstream.endpoints;
          if (downstream.endpoints != 0U) {
            result.max_depth = std::max(result.max_depth, downstream.max_depth + cell_arc);
            result.generated_depth = std::max(result.generated_depth, downstream.generated_depth);
          }
          result.buffer_count += downstream.buffer_count;
          result.rebuilt |= downstream.rebuilt;
          for (std::size_t event = 0; event < result.events.size(); ++event) {
            result.events[event].include(downstream.events[event].min_ns, downstream.events[event].max_ns);
          }
        }
      }
    }
    return summaries.at(root);
  }

  std::unordered_map<std::string_view, const FastStaClockGraphNode*> pins;
  std::unordered_map<FastStaNodeId, const FastStaClockGraphNode*> nodes;
  std::unordered_map<FastStaNodeId, std::vector<Child>> children;
  std::unordered_map<FastStaNodeId, std::vector<FastStaNodeId>> parents;
  std::unordered_map<FastStaNodeId, BoundaryArrivalWindow> built_windows;
  std::unordered_map<FastStaNodeId, Summary> summaries;
};

auto clockOwner(const Design& design, const Net* net) -> const Clock*
{
  const auto clocks = design.get_clocks();
  const auto owner = std::ranges::find_if(clocks, [&](const Clock* clock) { return net != nullptr && clock != nullptr && clock->containsNet(net); });
  return owner == clocks.end() ? nullptr : *owner;
}

auto failure(std::string reason) -> ClockBuildResult
{
  ClockBuildResult result;
  result.summary.failure_reason = std::move(reason);
  return result;
}

}  // namespace

struct ClockTreeBuilder::TimingSnapshot
{
  TimingSnapshot(const FastSTA& sta, FastStaContextId id, const FastStaClockPathLimits* paths)
      : authority(&sta), context_id(id), graph(sta.collectClockGraph(id)), boundary(graph)
  {
    if (paths) {
      indexPaths(*paths);
    }
  }

  const FastSTA* authority;
  FastStaContextId context_id;

  const std::optional<FastStaClockGraph> graph;
  BoundaryTiming boundary;

  // The logic graph can be deferred. Resolve directed checks lazily once
  // per input clock, only if a retained boundary could need alignment.
  auto timedEarlyLoads(std::span<const ClockLoad> loads, std::size_t late) -> std::vector<bool>
  {
    std::vector<bool> eligible(loads.size());
    const auto resolve = [&](const ClockLoad& load) { return load.pin ? boundary.at(Design::getPinFullName(load.pin)) : nullptr; };
    const auto* reference = resolve(loads[late]);
    if (!reference) {
      return eligible;
    }
    // Use the original fanout for both sides, including branches already rebuilt.
    const auto& original = std::as_const(boundary);
    using Pins = std::vector<const FastStaClockGraphNode*>;
    const auto descendants = [&](Pins pins) {
      std::vector<bool> seen(graph->nodes.size());
      for (const auto* node : pins) {
        seen[node->id] = true;
      }
      for (std::size_t i = 0; i < pins.size(); ++i) {
        if (const auto found = original.children.find(pins[i]->id); found != original.children.end()) {
          for (const auto& edge : found->second) {
            if (!seen[edge.id]) {
              seen[edge.id] = true;
              pins.push_back(&graph->nodes[edge.id]);
            }
          }
        }
      }
      return pins;
    };
    const auto references = descendants({reference});
    std::unique_lock lock(index_mutex);
    if (!indexed) {
      Pins candidates;
      for (std::size_t i = 0; i < loads.size(); ++i) {
        if (const auto* pin = resolve(loads[i]); i != late && pin) {
          candidates.push_back(pin);
        }
      }
      if (candidates.empty()) {
        return eligible;
      }
      const auto paths = authority->collectClockPathLimits(context_id, references, descendants(std::move(candidates)));
      if (!paths) {
        // A disconnected boundary says nothing about other boundaries of the clock.
        return eligible;
      }
      indexPaths(*paths);
    }
    lock.unlock();
    std::unordered_set<FastStaNodeId> early;
    // A gate-enable check is timed at the boundary input itself. Its
    // capture edge does not traverse the rebuilt subtree. Keep that
    // check in the timing index, but never use it to justify padding
    // a direct sink to the arrival of a downstream endpoint.
    for (const auto* node : references) {
      if (node == reference && loads[late].kind == LoadKind::kExistingClockBranch && original.children.contains(node->id))
        continue;
      for (const auto& pair : std::ranges::equal_range(paths_by_late, node->id, {}, &Path::first)) {
        early.insert(pair.second);
      }
    }
    std::vector<FastStaNodeId> pending(early.begin(), early.end());
    for (std::size_t i = 0; i < pending.size(); ++i) {
      if (const auto found = original.parents.find(pending[i]); found != original.parents.end()) {
        for (const auto parent : found->second) {
          if (early.insert(parent).second) {
            pending.push_back(parent);
          }
        }
      }
    }
    for (std::size_t id = 0; id < loads.size(); ++id) {
      if (const auto* node = resolve(loads[id]); id != late && node != nullptr) {
        eligible[id] = early.contains(node->id);
      }
    }
    return eligible;
  }

 private:
  // Keep the evidence for direct sinks separate from a boundary's
  // aggregate eligibility. A finite check in one direction does not
  // justify padding every sibling on the root net.
  auto reportRootChecks(const FastStaClockPathLimits& paths, const std::vector<FastStaNodeId>& pins) const -> void
  {
    if (!graph)
      return;
    std::vector<FastStaNodeId> direct;
    std::vector<FastStaNodeId> downstream;
    for (const auto root : graph->root_node_ids) {
      if (const auto found = boundary.children.find(root); found != boundary.children.end()) {
        for (const auto [id, cell] : found->second) {
          if (cell || graph->nodes[id].inactive)
            continue;
          if (boundary.children.contains(id))
            downstream.push_back(id);
          else if (graph->nodes[id].sink)
            direct.push_back(id);
        }
      }
    }
    if (direct.empty() || downstream.empty())
      return;
    const std::unordered_set<FastStaNodeId> entries(downstream.begin(), downstream.end());
    std::vector<bool> behind(graph->nodes.size());
    for (std::size_t i = 0; i < downstream.size(); ++i) {
      if (const auto found = boundary.children.find(downstream[i]); found != boundary.children.end()) {
        for (const auto& child : found->second) {
          if (!behind[child.id] && !graph->nodes[child.id].inactive) {
            behind[child.id] = true;
            downstream.push_back(child.id);
          }
        }
      }
    }
    std::vector<bool> on_root(graph->nodes.size());
    for (auto id : direct)
      on_root[id] = true;
    std::unordered_set<FastStaNodeId> early;
    std::unordered_set<FastStaNodeId> late;
    std::unordered_set<FastStaNodeId> boundary_checks;
    for (const auto& check : paths.checks) {
      const auto from = pins.at(check.late_pin);
      const auto to = pins.at(check.early_pin);
      if (from == kInvalidFastStaNodeId || to == kInvalidFastStaNodeId || !std::isfinite(check.slack_at_zero_skew_ns))
        continue;
      if ((on_root[to] && entries.contains(from)) || (on_root[from] && entries.contains(to))) {
        const auto sink = on_root[to] ? to : from;
        if (boundary_checks.insert(sink).second && boundary_checks.size() == 1U) {
          CTSLOG.info(Loc::current(), "Root input check: clock=", graph->clock_name, ", late=", graph->nodes[from].name, ", early=", graph->nodes[to].name,
                      ", kind=", check.kind == FastStaTimingCheckKind::kSetup ? "setup" : "hold", ", zero_skew_ns=", check.slack_at_zero_skew_ns);
        }
      }
      if ((on_root[to] && behind[from] && early.insert(to).second) || (on_root[from] && behind[to] && late.insert(from).second)) {
        if ((on_root[to] && early.size() > 1U) || (on_root[from] && late.size() > 1U))
          continue;
        CTSLOG.info(Loc::current(), "Root boundary witness: clock=", graph->clock_name, ", late=", graph->nodes[from].name, ", early=", graph->nodes[to].name,
                    ", kind=", check.kind == FastStaTimingCheckKind::kSetup ? "setup" : "hold", ", zero_skew_ns=", check.slack_at_zero_skew_ns);
      }
    }
    CTSLOG.info(Loc::current(), "Root boundary checks: clock=", graph->clock_name, ", direct=", direct.size(), ", checked_at_input=", boundary_checks.size(),
                ", timed_early=", early.size(), ", timed_late=", late.size());
  }

  auto indexPaths(const FastStaClockPathLimits& paths) -> void
  {
    std::vector<FastStaNodeId> pins;
    pins.reserve(paths.pins.size());
    for (const auto& pin : paths.pins) {
      const auto* endpoint = boundary.at(pin);
      pins.push_back(endpoint && !endpoint->inactive ? endpoint->id : kInvalidFastStaNodeId);
    }
    reportRootChecks(paths, pins);
    for (const auto& check : paths.checks) {
      const auto from = pins.at(check.late_pin);
      const auto to = pins.at(check.early_pin);
      if (from != kInvalidFastStaNodeId && to != kInvalidFastStaNodeId && from != to && std::isfinite(check.slack_at_zero_skew_ns)) {
        paths_by_late.emplace_back(from, to);
      }
    }
    std::ranges::sort(paths_by_late);
    paths_by_late.erase(std::unique(paths_by_late.begin(), paths_by_late.end()), paths_by_late.end());
    indexed = true;
  }

  using Path = std::pair<FastStaNodeId, FastStaNodeId>;
  std::mutex index_mutex;
  bool indexed = false;
  std::vector<Path> paths_by_late;
};

static const auto buildForNetImpl
    = [](ClockTreeBuilder& self, const ClockBuildRequest& request, const ClockTreeBuilder::SourceSizing& size_source) -> ClockBuildResult {
  if (request.root_net == nullptr || request.wrapper == nullptr || request.config == nullptr || request.fast_sta == nullptr || request.timing_owner == nullptr)
    return failure("unified clock domain dependencies are unavailable");
  const auto* source = request.root_net->get_driver();
  if (source == nullptr || request.sinks.empty())
    return failure("unified clock domain has no driver or loads");
  Monitor monitor;
  std::unique_lock preparation_lock(*self._preparation_lock);
  if (request.timing_context
      && (self._timing_snapshot == nullptr || self._timing_snapshot->context_id != *request.timing_context
          || self._timing_snapshot->authority != request.fast_sta)) {
    self._timing_snapshot = std::make_shared<ClockTreeBuilder::TimingSnapshot>(*request.fast_sta, *request.timing_context, self._paths);
  }
  BoundaryTiming empty_boundary(std::nullopt);
  auto& boundary = !request.timing_context ? empty_boundary : self._timing_snapshot->boundary;
  const auto* source_arc = request.timing_owner->findPropagationArc(source);
  if (source_arc != nullptr && (source_arc->output_pin != source || source_arc->origin != ClockPropagationOrigin::kTracedInput)) {
    source_arc = nullptr;
  }
  struct LoadPin
  {
    Pin* pin;
    std::string name;
    const ClockTreeBuilder::LoadLibraryFacts* library;
  };
  std::vector<LoadPin> pins;
  pins.reserve(request.root_net->get_loads().size());
  const auto& config = *request.config;
  const auto sdc_max_tran = config.has_sdc_max_transition() ? std::optional<double>{config.get_sdc_max_transition_ns()} : std::nullopt;
  const std::array transition_limits{config.get_max_sink_tran(), config.get_max_buf_tran()};
  const std::string empty_master;
  std::map<std::pair<std::string, std::string>, ClockTreeBuilder::LoadLibraryFacts> port_facts;
  for (auto* pin : request.root_net->get_loads()) {
    if (pin == nullptr || pin->get_net() != request.root_net) {
      continue;
    }
    const auto* inst = pin->get_inst();
    const auto& master = inst == nullptr ? empty_master : inst->get_cell_master();
    auto& library_facts = pin->is_io() ? port_facts : self._library_facts;
    auto [found, inserted] = library_facts.try_emplace({master, pin->get_name()});
    auto& facts = found->second;
    if (inserted) {
      facts.capacitance = request.wrapper->queryPinCapacitance(pin);
      for (std::size_t role = 0; role < transition_limits.size(); ++role) {
        facts.slew_limits[role]
            = request.wrapper->queryPinSlewLimit({.pin = pin, .configured_max_sink_tran_ns = transition_limits[role], .sdc_max_transition_ns = sdc_max_tran});
      }
      facts.electrical = &request.wrapper->queryLibertyElectricalPin(master, pin->get_name());
      facts.receiver = inst == nullptr ? nullptr : self._receiver_cells.get(*request.wrapper, master);
    }
    pins.push_back({pin, Design::getPinFullName(pin), &facts});
  }
  std::ranges::sort(pins, {}, &LoadPin::name);
  const auto& clock_name = request.timing_owner->get_clock_name();
  std::vector<ClockLoad> loads(pins.size());
  std::vector<std::exception_ptr> errors(pins.size());
  std::exception_ptr parallel_error;
  std::mutex parallel_error_mutex;
  std::vector<unsigned char> unavailable(pins.size());
  std::size_t rebuilt_boundary_loads = 0U;
  const auto prepare_load = [&](std::size_t index) {
    const auto& entry = pins[index];
    auto* pin = entry.pin;
    const auto* inst = pin->get_inst();
    const auto& master = inst == nullptr ? empty_master : inst->get_cell_master();
    const auto* arc = request.timing_owner->findPropagationArc(pin);
    const bool traced = arc != nullptr && arc->input_pin == pin && arc->origin == ClockPropagationOrigin::kTracedInput;
    const auto* graph_node = boundary.at(entry.name);
    const bool buffer_role = traced || (graph_node != nullptr && graph_node->kind != FastStaClockPointKind::kSink);
    const double configured_tran = transition_limits[buffer_role];
    const auto& cap = entry.library->capacitance;
    const auto& slew = entry.library->slew_limits[buffer_role];
    if (!cap || !slew) {
      unavailable[index] = true;
      return;
    }
    const auto electrical
        = self._limits.clockPin({entry.name, master, pin->get_name(), pin->is_io()}, *entry.library->electrical, clock_name,
                                pin->is_io() ? std::nullopt : UsableElectricalLimit(configured_tran), std::nullopt,
                                UsableElectricalLimit(config.get_sdc_max_transition_ns()), UsableElectricalLimit(config.get_sdc_max_cap_pf()));
    auto kind = inst != nullptr && inst->is_macro_block() ? LoadKind::kSinkMacro : LoadKind::kSinkFF;
    if (traced) {
      kind = LoadKind::kExistingClockBranch;
    }
    auto& load = loads[index];
    load = ClockLoad{
        .kind = kind,
        .access_geom = {.point = pin->get_location()},
        .pin_cap_pf = *cap,
        .slew_limit_ns = *slew,
        .pin = pin,
        .receiver_cell = entry.library->receiver,
        .electrical = electrical,
    };
  };
  const auto workers = static_cast<int>(Wrapper::queryParallelWorkerCount());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && pins.size() > 1024U)
  for (std::ptrdiff_t index = 0; index < std::ssize(pins); ++index) {
    try {
      prepare_load(static_cast<std::size_t>(index));
    } catch (...) {
      errors[index] = std::current_exception();
      std::scoped_lock lock(parallel_error_mutex);
      if (!parallel_error) {
        parallel_error = errors[index];
      }
    }
  }
  if (parallel_error) {
    std::rethrow_exception(parallel_error);
  }
  for (std::size_t index = 0; index < pins.size(); ++index) {
    if (errors[index]) {
      std::rethrow_exception(errors[index]);
    }
    if (unavailable[index]) {
      return failure("missing Liberty clock load facts for " + pins[index].name);
    }
  }
  double downstream_window_max_ns = 0.0;
  for (std::size_t index = 0; index < pins.size(); ++index) {
    auto& load = loads[index];
    if (const auto* node = boundary.at(pins[index].name); boundary.hasDownstreamLoads(node)) {
      const auto window = boundary.applyDownstreamWindow(node, load);
      rebuilt_boundary_loads += window.used_built_window;
      const auto* arc = request.timing_owner->findPropagationArc(load.pin);
      if (window.has_active_terminals && (arc == nullptr || arc->input_pin != load.pin || arc->origin != ClockPropagationOrigin::kTracedInput)) {
        load.kind = LoadKind::kExistingClockBranch;
      }
      downstream_window_max_ns = std::max(downstream_window_max_ns, load.arrival_max_ns);
    }
    if (config.has_sink_latency_offsets() && (load.kind == LoadKind::kSinkFF || load.kind == LoadKind::kSinkMacro)) {
      const double virt_ns = config.virtualSinkDelayNs(pins[index].name);
      if (virt_ns > 0.0) {
        load.arrival_min_ns += virt_ns;
        load.arrival_max_ns += virt_ns;
        for (std::size_t edge = 0U; edge < load.late_arrivals.min_ns.size(); ++edge) {
          if (std::isfinite(load.late_arrivals.min_ns[edge])) {
            load.late_arrivals.min_ns[edge] += virt_ns;
          }
          if (std::isfinite(load.late_arrivals.max_ns[edge])) {
            load.late_arrivals.max_ns[edge] += virt_ns;
          }
        }
        downstream_window_max_ns = std::max(downstream_window_max_ns, load.arrival_max_ns);
      }
    }
  }
  const double port_slew = request.config->get_root_input_slew();
  const auto* arrival_reference = source;
  bool root_cell_modeled = false;
  std::string preparation_failure;
  const auto build = [&](ClusterSynthMetrics& out_metrics, DriverAnchorPullStats& out_pulls) -> std::optional<ClockBuildResult> {
    auto input = ClusterSynthesizer::prepare(*request.wrapper, *request.config, *request.root_net, loads, {port_slew, port_slew}, request.name_prefix,
                                             self._limits, clock_name, false, self._preparation, &preparation_failure);
    if (!input) {
      return std::nullopt;
    }
    input->concise = request.concise;
    input->defer_connections = request.defer_connections;
    input->report_failure = true;
    input->source.preserved_cell = source_arc != nullptr;
    input->single_gate_tier
        = source_arc && source_arc->kind == ClockPropagationKind::kClockGate && request.timing_owner->get_propagation_arcs().size() <= input->max_fanout;
    const auto* clock_source = request.timing_owner->get_clock_source_net();
    input->align_boundary_latency = input->source.preserved_cell || request.root_net == clock_source;
    if (input->align_boundary_latency && request.timing_context && self._timing_snapshot) {
      input->timed_early_loads
          = [snapshot = self._timing_snapshot](std::span<const ClockLoad> loads, std::size_t late) { return snapshot->timedEarlyLoads(loads, late); };
    }
    if (source_arc != nullptr && source_arc->input_pin != nullptr) {
      const auto* upstream = source_arc->input_pin->get_net();
      input->source.feeds_parent_region = upstream != nullptr && upstream != clock_source && request.timing_owner->containsNet(upstream);
      if (input->source.feeds_parent_region && upstream->get_driver() != nullptr) {
        if (const auto* enclosing = boundary.at(Design::getPinFullName(upstream->get_driver())); enclosing != nullptr) {
          input->source.enclosing_generated_depth = boundary.summarize(enclosing->id).generated_depth;
        }
      }
    }
    const auto set_source_slews = [&](const Pin& slew_pin, const Clock& input_owner, bool root_cell_input) -> void {
      input->source.slew_ns = boundary.slew(slew_pin, port_slew, FastStaClockGraphAnalysis::kLate);
      auto early_slew = boundary.slew(slew_pin, port_slew, FastStaClockGraphAnalysis::kEarly);
      if (root_cell_input && request.design != nullptr) {
        const auto* upstream = slew_pin.get_net();
        const auto* driver = upstream == nullptr ? nullptr : upstream->get_driver();
        const auto* driver_arc = driver == nullptr ? nullptr : input_owner.findPropagationArc(driver);
        const bool built_upstream = driver_arc != nullptr && driver_arc->output_pin == driver && driver_arc->origin == ClockPropagationOrigin::kSynthesized;
        const bool boundary_driver = driver_arc != nullptr && driver_arc->output_pin == driver && driver_arc->kind != ClockPropagationKind::kBuffer
                                     && driver_arc->kind != ClockPropagationKind::kInverter;
        const bool oversized_tree = driver_arc != nullptr && driver_arc->output_pin == driver
                                    && (driver_arc->kind == ClockPropagationKind::kBuffer || driver_arc->kind == ClockPropagationKind::kInverter)
                                    && upstream->get_loads().size() + upstream->get_ignore_loads().size() > config.get_max_fanout();
        // A boundary's input is priced before its upstream region is built.
        // Only use the CTS delivery budget on a net that CTS will drive.
        if (upstream != nullptr && input_owner.containsNet(upstream)
            && (built_upstream || boundary_driver || oversized_tree || upstream == input_owner.get_clock_source_net())
            && !input_owner.isExternalPadBoundaryNet(*upstream) && !request.design->dont_touch_nets().contains(upstream->get_name())
            && !request.wrapper->isPreexistingRoutedNet(upstream->get_name())) {
          const auto budget = request.wrapper->queryPinSlewLimit(
              {.pin = &slew_pin, .configured_max_sink_tran_ns = config.get_max_buf_tran(), .sdc_max_transition_ns = sdc_max_tran});
          const auto& master = slew_pin.get_inst()->get_cell_master();
          const auto limits = self._limits.clockPin({Design::getPinFullName(&slew_pin), master, slew_pin.get_name(), slew_pin.is_io()},
                                                    request.wrapper->queryLibertyElectricalPin(master, slew_pin.get_name()), input_owner.get_clock_name(),
                                                    budget, std::nullopt, sdc_max_tran);
          for (std::size_t edge = 0U; edge < early_slew.size(); ++edge) {
            double limit = budget.value_or(std::numeric_limits<double>::infinity());
            limit = std::min(limit, limits.slew_ns[edge].value_or(limit));
            if (source_arc && source_arc->kind == ClockPropagationKind::kClockGate && input->timing && std::isfinite(limit)) {
              if (!input->source.input_limit_ns) {
                input->source.input_limit_ns = input->source.slew_ns;
              }
              (*input->source.input_limit_ns)[edge] = limit;
              input->source.slew_ns[edge] = std::min(input->timing->referenceSlew()[edge], limit);
              early_slew[edge] = std::min(early_slew[edge], input->source.slew_ns[edge]);
            } else {
              input->source.slew_ns[edge] = std::min(input->source.slew_ns[edge], limit);
            }
            if (early_slew[edge] > limit) {
              early_slew[edge] = input->source.slew_ns[edge];
            }
          }
        }
      }
      if (early_slew != input->source.slew_ns) {
        input->source.early_slew_ns = early_slew;
      }
    };
    if (source_arc != nullptr && source_arc->input_pin != nullptr) {
      if (!input->source.liberty) {
        FastStaLibertyCell resolved;
        if (request.timing_context && source_arc->inst != nullptr
            && request.fast_sta->resolveClockArcCell(*request.timing_context, source_arc->inst->get_name(), source_arc->inst->get_cell_master(),
                                                     source_arc->input_pin->get_name(), source->get_name(), resolved)) {
          input->source.liberty = std::move(resolved);
        } else if (source_arc->inst != nullptr) {
          auto model
              = FastStaLiberty::extractCellArc(*request.wrapper, source_arc->inst->get_cell_master(), source_arc->input_pin->get_name(), source->get_name());
          if (model && !model->timing_arc.conditional && model->timing_arc.positive_unate != model->timing_arc.negative_unate) {
            input->source.liberty = std::move(model);
          }
        }
      }
      // The closure's arrival is relative to the exact pin whose waveform it priced.
      arrival_reference = input->source.liberty ? source_arc->input_pin : source;
      set_source_slews(*arrival_reference, *request.timing_owner, arrival_reference != source);
    } else if (input->source.liberty && source->get_inst() != nullptr) {
      for (const auto* pin : source->get_inst()->get_pins()) {
        if (pin->get_name() == input->source.liberty->input_port) {
          set_source_slews(*pin, *request.timing_owner, false);
          break;
        }
      }
    } else {
      // A generated clock starts at a cell that another clock drives. Its
      // propagated output slew describes the net before buffering, so price
      // the cell itself on the load this tree gives it.
      auto root_cell = request.timing_context ? request.fast_sta->resolveClockRootCell(*request.timing_context, Design::getPinFullName(source)) : std::nullopt;
      const auto* input_pin = root_cell && request.design != nullptr ? request.design->findPin(root_cell->input_pin) : nullptr;
      const auto* input_owner = input_pin == nullptr ? nullptr : clockOwner(*request.design, input_pin->get_net());
      if (input_owner != nullptr) {
        input->source.liberty = std::move(root_cell->cell);
        root_cell_modeled = true;
        set_source_slews(*input_pin, *input_owner, true);
      } else {
        set_source_slews(*source, *request.timing_owner, false);
      }
    }
    if (size_source && input->source.liberty) {
      if (auto selected = size_source(*input, self._limits, out_metrics, out_pulls))
        return selected;
    }
    preparation_lock.unlock();
    auto result = ClusterSynthesizer::build(*input, &out_metrics, &out_pulls);
    preparation_lock.lock();
    return result;
  };
  const double preparation_cpu_s = monitor.getCPUSeconds();
  Monitor build_monitor;
  ClusterSynthMetrics metrics;
  std::optional<ClockBuildResult> build_result;
  DriverAnchorPullStats accepted_pulls;
  build_result = build(metrics, accepted_pulls);
  if (!build_result) {
    return failure(std::move(preparation_failure));
  }
  auto result = std::move(*build_result);
  self._driver_pulls += accepted_pulls;
  const auto publish = [&](const Pin& pin, BoundaryArrivalWindow window) {
    if (request.defer_connections) {
      self._pending_windows[request.name_prefix].emplace_back(&pin, window);
    } else {
      boundary.publish(pin, window);
    }
  };
  if (result.summary.success) {
    std::size_t buffer_count = result.output.inserted_insts.size();
    for (const auto& load : loads) {
      buffer_count += load.downstream_buffers;
    }
    const EdgeArrivalWindow late{metrics.edge_arrival_min_ns, metrics.edge_arrival_max_ns};
    const auto reference_depth = metrics.max_path_depth + static_cast<std::size_t>(arrival_reference != source);
    // The cell driving a generated root belongs to its master clock's tree.
    // Only the arrivals after that cell describe this root.
    if (!root_cell_modeled) {
      publish(*arrival_reference,
              {metrics.arrival_min_ns, metrics.arrival_max_ns, metrics.terminal_count, reference_depth, buffer_count, late, metrics.max_generated_depth});
    }
    if (arrival_reference != source || root_cell_modeled) {
      const double post_min = std::max(0.0, metrics.arrival_min_ns - metrics.source_cell_delay_min_ns);
      const double post_max = std::max(post_min, metrics.arrival_max_ns - metrics.source_cell_delay_max_ns);
      EdgeArrivalWindow post;
      for (std::size_t edge = 0U; edge < post.min_ns.size(); ++edge) {
        const auto upstream = edge ^ static_cast<std::size_t>(metrics.source_inverts);
        const auto arc_delay = metrics.source_cell_late_delay_ns[edge];
        post.min_ns[edge] = std::max(0.0, late.min_ns[upstream] - arc_delay);
        post.max_ns[edge] = std::max(post.min_ns[edge], late.max_ns[upstream] - arc_delay);
      }
      publish(*source, {post_min, post_max, metrics.terminal_count, metrics.max_path_depth, buffer_count, post, metrics.max_generated_depth});
    }
  }
  CTSLOG.info(Loc::current(), "Unified clock clustering: clock=", request.timing_owner->get_clock_name(), ", root=", Design::getPinFullName(source),
              ", loads=", loads.size(), ", endpoints=", metrics.terminal_count, ", rebuilt_boundary_loads=", rebuilt_boundary_loads,
              ", downstream_window_max_ns=", downstream_window_max_ns, ", buffers=", result.output.inserted_insts.size(),
              ", delay_stages=", metrics.boundary_delay_stages, ", checked_nets=", metrics.checked_net_count, ", preparation_cpu_s=", preparation_cpu_s,
              ", clustering_cpu_s=", build_monitor.getCPUSeconds(), ", clustering_wall_s=", build_monitor.getElapsedSeconds(),
              ", success=", result.summary.success);
  return result;
};

auto ClockTreeBuilder::buildForNet(const ClockBuildRequest& request, const SourceSizing& size_source) -> ClockBuildResult
{
  return buildForNetImpl(*this, request, size_source);
}

void ClockTreeBuilder::publishBoundaryWindows()
{
  if (_timing_snapshot != nullptr) {
    for (const auto& [prefix, windows] : _pending_windows) {
      for (const auto& [pin, window] : windows) {
        _timing_snapshot->boundary.publish(*pin, window);
      }
    }
  }
  _pending_windows.clear();
}

auto ClockTreeBuilder::logDriverPulls(const std::string& clock_name) const -> void
{
  const auto& pulls = _driver_pulls;
  CTSLOG.info(Loc::current(), "UnifiedCluster driver pulls: clock=", clock_name, ", leaf_offered=", pulls.leaf.offered, ", leaf_accepted=", pulls.leaf.accepted,
              ", trunk_offered=", pulls.trunk.offered, ", trunk_accepted=", pulls.trunk.accepted,
              ", no_legal_pose_or_larger_master=", pulls.no_legal_pose_or_larger_master, ", leg_not_shorter=", pulls.leg_not_shorter,
              ", partial_accepted=", pulls.partial_accepted, ", hub_arrival_later=", pulls.hub_arrival_later, ", hub_skew_wider=", pulls.hub_skew_wider,
              ", not_pareto=", pulls.not_pareto, ", hub_recentered=", pulls.hub_recentered, ", closure_guarded_hubs=", pulls.closure_protected_hubs,
              ", closure_guarded_wire_um=", pulls.closure_protected_wire_um, ", trunk_hub_wire_um=", pulls.trunk_hub_wire_um);
}

}  // namespace icts::clustering
