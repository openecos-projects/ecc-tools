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
      children[edge.from_node_id].push_back(edge.to_node_id);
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
    bool rebuilt = false;
  };

  static auto eventIndex(const FastStaClockGraphTimingState& state) -> std::size_t
  {
    return static_cast<std::size_t>(state.analysis == FastStaClockGraphAnalysis::kLate) * 2U
           + static_cast<std::size_t>(state.source_transition == FastStaClockGraphTransition::kFall);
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
      return {true, true};
    }
    const auto& next = children.at(boundary->id);
    Window downstream;
    std::size_t endpoints = 0;
    bool rebuilt = false;
    for (const auto child : next) {
      const auto& summary = summarize(child);
      endpoints += summary.endpoints;
      rebuilt |= summary.rebuilt;
      for (const auto& origin : boundary->timing_states) {
        const auto& event = summary.events[eventIndex(origin)];
        if (std::isfinite(origin.arrival_ns) && std::isfinite(event.max_ns) && event.max_ns >= origin.arrival_ns) {
          downstream.include(std::max(0.0, event.min_ns - origin.arrival_ns), event.max_ns - origin.arrival_ns);
        }
      }
    }
    if (endpoints == 0 || !std::isfinite(downstream.min_ns)) {
      return {};
    }
    load.arrival_min_ns = downstream.min_ns;
    load.arrival_max_ns = downstream.max_ns;
    load.sink_weight = endpoints;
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
        for (const auto child : next->second) {
          pending.emplace_back(child, false);
        }
        continue;
      }
      auto& result = summaries[id];
      if (built != built_windows.end()) {
        result.rebuilt = true;
        result.endpoints = built->second.endpoints;
        for (const auto& state : node.timing_states) {
          if (std::isfinite(state.arrival_ns)) {
            result.events[eventIndex(state)].include(state.arrival_ns + built->second.min_ns, state.arrival_ns + built->second.max_ns);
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
        for (const auto child : next->second) {
          const auto& downstream = summaries.at(child);
          result.endpoints += downstream.endpoints;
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
  std::unordered_map<FastStaNodeId, std::vector<FastStaNodeId>> children;
  std::unordered_map<FastStaNodeId, std::vector<FastStaNodeId>> parents;
  std::unordered_map<FastStaNodeId, BoundaryArrivalWindow> built_windows;
  std::unordered_map<FastStaNodeId, Summary> summaries;
};

auto failure(std::string reason) -> ClockBuildResult
{
  ClockBuildResult result;
  result.summary.failure_reason = std::move(reason);
  return result;
}

}  // namespace

struct ClockTreeBuilder::TimingSnapshot
{
  TimingSnapshot(const FastSTA& sta, FastStaContextId id) : authority(&sta), context_id(id), graph(sta.collectClockGraph(id)), boundary(graph) {}

  const FastSTA* authority;
  FastStaContextId context_id;

  const std::optional<FastStaClockGraph> graph;
  BoundaryTiming boundary;
};

auto ClockTreeBuilder::buildForNet(const ClockBuildRequest& request) -> ClockBuildResult
{
  if (request.root_net == nullptr || request.wrapper == nullptr || request.config == nullptr || request.fast_sta == nullptr
      || request.timing_owner == nullptr) {
    return failure("unified clock domain dependencies are unavailable");
  }
  const auto* source = request.root_net->get_driver();
  if (source == nullptr || request.sinks.empty()) {
    return failure("unified clock domain has no driver or loads");
  }
  Monitor monitor;
  std::unique_lock preparation_lock(*_preparation_lock);
  if (request.timing_context
      && (_timing_snapshot == nullptr || _timing_snapshot->context_id != *request.timing_context || _timing_snapshot->authority != request.fast_sta)) {
    _timing_snapshot = std::make_shared<TimingSnapshot>(*request.fast_sta, *request.timing_context);
  }
  BoundaryTiming empty_boundary(std::nullopt);
  auto& boundary = !request.timing_context ? empty_boundary : _timing_snapshot->boundary;
  const auto* source_arc = request.timing_owner->findPropagationArc(source);
  if (source_arc != nullptr && (source_arc->output_pin != source || source_arc->origin != ClockPropagationOrigin::kTracedInput)) {
    source_arc = nullptr;
  }
  struct LoadPin
  {
    Pin* pin;
    std::string name;
    const LoadLibraryFacts* library;
  };
  std::vector<LoadPin> pins;
  pins.reserve(request.root_net->get_loads().size());
  const auto& config = *request.config;
  const auto sdc_max_tran = config.has_sdc_max_transition() ? std::optional<double>{config.get_sdc_max_transition_ns()} : std::nullopt;
  const std::array transition_limits{config.get_max_sink_tran(), config.get_max_buf_tran()};
  const std::string empty_master;
  std::map<std::pair<std::string, std::string>, LoadLibraryFacts> port_facts;
  for (auto* pin : request.root_net->get_loads()) {
    if (pin == nullptr || pin->get_net() != request.root_net) {
      continue;
    }
    const auto* inst = pin->get_inst();
    const auto& master = inst == nullptr ? empty_master : inst->get_cell_master();
    auto& library_facts = pin->is_io() ? port_facts : _library_facts;
    auto [found, inserted] = library_facts.try_emplace({master, pin->get_name()});
    auto& facts = found->second;
    if (inserted) {
      facts.capacitance = request.wrapper->queryPinCapacitance(pin);
      for (std::size_t role = 0; role < transition_limits.size(); ++role) {
        facts.slew_limits[role]
            = request.wrapper->queryPinSlewLimit({.pin = pin, .configured_max_sink_tran_ns = transition_limits[role], .sdc_max_transition_ns = sdc_max_tran});
      }
      facts.electrical = &request.wrapper->queryLibertyElectricalPin(master, pin->get_name());
      facts.receiver = inst == nullptr ? nullptr : _receiver_cells.get(*request.wrapper, master);
    }
    pins.push_back({pin, Design::getPinFullName(pin), &facts});
  }
  std::ranges::sort(pins, {}, &LoadPin::name);
  const auto& clock_name = request.timing_owner->get_clock_name();
  const auto clock_tran = config.get_sdc_clock_transition_ns(clock_name);
  const bool has_clock_tran_budget = clock_tran.has_value() && std::isfinite(*clock_tran) && *clock_tran > 0.0;
  std::vector<ClockLoad> loads(pins.size());
  std::vector<std::exception_ptr> errors(pins.size());
  std::vector<unsigned char> unavailable(pins.size());
  int clock_tran_tightened_load = 0;
  std::size_t rebuilt_boundary_loads = 0U;
  const auto prepare_load = [&](std::size_t index, int& tightened) {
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
    tightened |= has_clock_tran_budget && *clock_tran < *slew;
    const auto electrical = _limits.clockPin({entry.name, master, pin->get_name(), pin->is_io()}, *entry.library->electrical, clock_name,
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
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && pins.size() > 1024U) \
    reduction(| : clock_tran_tightened_load)
  for (std::ptrdiff_t index = 0; index < std::ssize(pins); ++index) {
    try {
      prepare_load(index, clock_tran_tightened_load);
    } catch (...) {
      errors[index] = std::current_exception();
    }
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
  }
  const double port_slew = request.config->get_root_input_slew();
  const auto* arrival_reference = source;
  std::string preparation_failure;
  const auto build_with = [&](const std::vector<ClockLoad>& attempt_loads, bool use_slew_target, ClusterSynthMetrics& out_metrics,
                              DriverAnchorPullStats& out_pulls) -> std::optional<ClockBuildResult> {
    auto input = ClusterSynthesizer::prepare(*request.wrapper, *request.config, *request.root_net, attempt_loads, {port_slew, port_slew}, request.name_prefix,
                                             _limits, clock_name, use_slew_target, _preparation, &preparation_failure);
    if (!input) {
      return std::nullopt;
    }
    input->concise = request.concise;
    input->defer_connections = request.defer_connections;
    input->report_failure = !use_slew_target;
    const auto set_source_slews = [&](const Pin& slew_pin) -> void {
      input->source.slew_ns = boundary.slew(slew_pin, port_slew, FastStaClockGraphAnalysis::kLate);
      auto early_slew = boundary.slew(slew_pin, port_slew, FastStaClockGraphAnalysis::kEarly);
      if (source_arc != nullptr && source_arc->input_pin == &slew_pin && request.design != nullptr) {
        const auto* upstream = slew_pin.get_net();
        const auto* driver = upstream == nullptr ? nullptr : upstream->get_driver();
        const auto* driver_arc = driver == nullptr ? nullptr : request.timing_owner->findPropagationArc(driver);
        const bool built_upstream = driver_arc != nullptr && driver_arc->output_pin == driver && driver_arc->origin == ClockPropagationOrigin::kSynthesized;
        const bool boundary_driver = driver_arc != nullptr && driver_arc->output_pin == driver && driver_arc->kind != ClockPropagationKind::kBuffer
                                     && driver_arc->kind != ClockPropagationKind::kInverter;
        const bool oversized_tree = driver_arc != nullptr && driver_arc->output_pin == driver
                                    && (driver_arc->kind == ClockPropagationKind::kBuffer || driver_arc->kind == ClockPropagationKind::kInverter)
                                    && upstream->get_loads().size() + upstream->get_ignore_loads().size() > config.get_max_fanout();
        // A boundary's input is priced before its upstream region is built.
        // Only use the CTS delivery budget on a net that CTS will drive.
        if (upstream != nullptr && request.timing_owner->containsNet(upstream)
            && (built_upstream || boundary_driver || oversized_tree || upstream == request.timing_owner->get_clock_source_net())
            && !request.timing_owner->isExternalPadBoundaryNet(*upstream) && !request.design->dont_touch_nets().contains(upstream->get_name())
            && !request.wrapper->isPreexistingRoutedNet(upstream->get_name())) {
          const auto budget = request.wrapper->queryPinSlewLimit(
              {.pin = &slew_pin, .configured_max_sink_tran_ns = config.get_max_buf_tran(), .sdc_max_transition_ns = sdc_max_tran});
          const auto& master = slew_pin.get_inst()->get_cell_master();
          const auto limits
              = _limits.clockPin({Design::getPinFullName(&slew_pin), master, slew_pin.get_name(), slew_pin.is_io()},
                                 request.wrapper->queryLibertyElectricalPin(master, slew_pin.get_name()), clock_name, budget, std::nullopt, sdc_max_tran);
          for (std::size_t edge = 0U; edge < early_slew.size(); ++edge) {
            double limit = budget.value_or(std::numeric_limits<double>::infinity());
            limit = std::min(limit, limits.slew_ns[edge].value_or(limit));
            if (use_slew_target && has_clock_tran_budget) {
              limit = std::min(limit, *clock_tran);
            }
            input->source.slew_ns[edge] = std::min(input->source.slew_ns[edge], limit);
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
      set_source_slews(*arrival_reference);
    } else if (input->source.liberty && source->get_inst() != nullptr) {
      for (const auto* pin : source->get_inst()->get_pins()) {
        if (pin->get_name() == input->source.liberty->input_port) {
          set_source_slews(*pin);
          break;
        }
      }
    } else {
      set_source_slews(*source);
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
  const double hard_slew = config.has_sdc_max_transition() ? config.get_sdc_max_transition_ns() : config.get_max_buf_tran();
  if (has_clock_tran_budget && (clock_tran_tightened_load || *clock_tran < hard_slew)) {
    auto budget_loads = loads;
    for (auto& load : budget_loads) {
      load.slew_limit_ns = std::min(load.slew_limit_ns, *clock_tran);
      for (auto& edge : load.electrical.slew_ns) {
        edge = std::min(edge.value_or(*clock_tran), *clock_tran);
      }
    }
    DriverAnchorPullStats budget_pulls;
    build_result = build_with(budget_loads, true, metrics, budget_pulls);
    if (build_result && build_result->summary.success) {
      accepted_pulls = budget_pulls;
    } else {
      metrics = {};
      build_result = build_with(loads, false, metrics, accepted_pulls);
    }
  } else {
    build_result = build_with(loads, false, metrics, accepted_pulls);
  }
  if (!build_result) {
    return failure(std::move(preparation_failure));
  }
  auto result = std::move(*build_result);
  _driver_pulls += accepted_pulls;
  const auto publish = [&](const Pin& pin, BoundaryArrivalWindow window) {
    if (request.defer_connections) {
      _pending_windows[request.name_prefix].emplace_back(&pin, window);
    } else {
      boundary.publish(pin, window);
    }
  };
  if (result.summary.success) {
    publish(*arrival_reference, {metrics.arrival_min_ns, metrics.arrival_max_ns, metrics.terminal_count});
    if (arrival_reference != source) {
      const double post_min = std::max(0.0, metrics.arrival_min_ns - metrics.source_cell_delay_min_ns);
      const double post_max = std::max(post_min, metrics.arrival_max_ns - metrics.source_cell_delay_max_ns);
      publish(*source, {post_min, post_max, metrics.terminal_count});
    }
  }
  CTSLOG.info(Loc::current(), "Unified clock clustering: clock=", request.timing_owner->get_clock_name(), ", root=", Design::getPinFullName(source),
              ", loads=", loads.size(), ", endpoints=", metrics.terminal_count, ", rebuilt_boundary_loads=", rebuilt_boundary_loads,
              ", downstream_window_max_ns=", downstream_window_max_ns, ", buffers=", result.output.inserted_insts.size(),
              ", checked_nets=", metrics.checked_net_count, ", preparation_cpu_s=", preparation_cpu_s, ", clustering_cpu_s=", build_monitor.getCPUSeconds(),
              ", clustering_wall_s=", build_monitor.getElapsedSeconds(), ", success=", result.summary.success);
  return result;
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
