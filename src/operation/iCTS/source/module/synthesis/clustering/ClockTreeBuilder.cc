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

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <span>
#include <string>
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
    for (const auto& node : graph->nodes) {
      pins.emplace(node.name, &node);
      nodes.emplace(node.id, &node);
    }
    for (const auto& edge : graph->edges) {
      children[edge.from_node_id].push_back(edge.to_node_id);
    }
  }

  auto at(const Pin& pin) const -> const FastStaClockGraphNode*
  {
    const auto found = pins.find(Design::getPinFullName(&pin));
    return found == pins.end() ? nullptr : found->second;
  }

  auto slew(const Pin& pin, double fallback, FastStaClockGraphAnalysis analysis = FastStaClockGraphAnalysis::kLate) const -> EdgeValues
  {
    std::array<std::optional<double>, 2U> resolved{};
    std::array<std::optional<double>, 2U> late_fallback{};
    if (const auto* node = at(pin); node != nullptr) {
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

  struct DownstreamWindowResult
  {
    bool has_active_terminals = false;
    bool used_built_window = false;
  };

  auto hasDownstreamLoads(const Pin& pin) const -> bool
  {
    const auto* boundary = at(pin);
    return boundary != nullptr && children.contains(boundary->id);
  }

  // A traced branch retains its own inversion. Match each endpoint with
  // the same originating edge at the boundary to price its downstream delay.
  auto applyDownstreamWindow(const Pin& pin, const std::unordered_map<std::string, BoundaryArrivalWindow>& built_windows, ClockLoad& load) const
      -> DownstreamWindowResult
  {
    DownstreamWindowResult status;
    const auto* boundary = at(pin);
    if (boundary == nullptr || !children.contains(boundary->id)) {
      return status;
    }
    std::vector<FastStaNodeId> pending{boundary->id};
    std::size_t terminals = 0U;
    std::optional<double> early;
    std::optional<double> late;
    const auto accumulate = [&](const FastStaClockGraphNode& endpoint, double min_ns, double max_ns) -> bool {
      bool found = false;
      for (const auto& state : endpoint.timing_states) {
        for (const auto& origin : boundary->timing_states) {
          if (origin.source_transition != state.source_transition || origin.analysis != state.analysis) {
            continue;
          }
          const double delay = state.arrival_ns - origin.arrival_ns;
          if (std::isfinite(delay) && delay >= 0.0) {
            early = std::min(early.value_or(delay + min_ns), delay + min_ns);
            late = std::max(late.value_or(delay + max_ns), delay + max_ns);
            found = true;
          }
        }
      }
      return found;
    };
    std::unordered_set<FastStaNodeId> visited;
    for (std::size_t i = 0U; i < pending.size(); ++i) {
      const auto id = pending[i];
      if (!visited.insert(id).second) {
        continue;
      }
      const auto* endpoint = nodes.at(id);
      const auto built = built_windows.find(endpoint->name);
      if (built != built_windows.end() && !endpoint->inactive && accumulate(*endpoint, built->second.min_ns, built->second.max_ns)) {
        terminals += built->second.endpoints;
        status.used_built_window = true;
        continue;
      }
      if (const auto next = children.find(id); next != children.end()) {
        pending.insert(pending.end(), next->second.begin(), next->second.end());
      }
      if (id == boundary->id || !endpoint->sink || endpoint->inactive) {
        continue;
      }
      ++terminals;
      accumulate(*endpoint, 0.0, 0.0);
    }
    if (terminals > 0U && early && late) {
      load.arrival_min_ns = *early;
      load.arrival_max_ns = *late;
      load.sink_weight = terminals;
      status.has_active_terminals = true;
    }
    return status;
  }

  std::unordered_map<std::string, const FastStaClockGraphNode*> pins;
  std::unordered_map<FastStaNodeId, const FastStaClockGraphNode*> nodes;
  std::unordered_map<FastStaNodeId, std::vector<FastStaNodeId>> children;
};

auto failure(std::string reason) -> ClockBuildResult
{
  ClockBuildResult result;
  result.summary.failure_reason = std::move(reason);
  return result;
}

}  // namespace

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
  const auto graph = request.timing_context ? request.fast_sta->collectClockGraph(*request.timing_context) : std::nullopt;
  const BoundaryTiming boundary(graph);
  std::unordered_map<const Pin*, const ClockPropagationArc*> traced_inputs;
  const ClockPropagationArc* source_arc = nullptr;
  for (const auto& arc : request.timing_owner->get_propagation_arcs()) {
    if (arc.origin == ClockPropagationOrigin::kTracedInput) {
      traced_inputs.emplace(arc.input_pin, &arc);
      if (arc.output_pin == source) {
        source_arc = &arc;
      }
    }
  }
  std::vector<Pin*> pins;
  for (auto* pin : request.root_net->get_loads()) {
    if (pin != nullptr && pin->get_net() == request.root_net) {
      pins.push_back(pin);
    }
  }
  std::ranges::sort(pins, {}, Design::getPinFullName);
  const auto& clock_name = request.timing_owner->get_clock_name();
  const auto clock_tran = request.config->get_sdc_clock_transition_ns(clock_name);
  const bool has_clock_tran_budget = clock_tran.has_value() && std::isfinite(*clock_tran) && *clock_tran > 0.0;
  std::vector<ClockLoad> loads;
  loads.reserve(pins.size());
  bool clock_tran_tightened_load = false;
  std::size_t rebuilt_boundary_loads = 0U;
  for (auto* pin : pins) {
    const auto* inst = pin->get_inst();
    const bool traced = traced_inputs.contains(pin);
    const auto* graph_node = boundary.at(*pin);
    const bool downstream = !traced && boundary.hasDownstreamLoads(*pin);
    const bool buffer_role = traced || (graph_node != nullptr && graph_node->kind != FastStaClockPointKind::kSink);
    const double configured_tran = buffer_role ? request.config->get_max_buf_tran() : request.config->get_max_sink_tran();
    const auto cap = request.wrapper->queryPinCapacitance(pin);
    const auto slew = request.wrapper->queryPinSlewLimit(Wrapper::PinSlewLimitInput{
        .pin = pin,
        .configured_max_sink_tran_ns = configured_tran,
        .sdc_max_transition_ns = request.config->has_sdc_max_transition() ? std::optional<double>{request.config->get_sdc_max_transition_ns()} : std::nullopt,
    });
    if (!cap || !slew) {
      return failure("missing Liberty clock load facts for " + Design::getPinFullName(pin));
    }
    if (has_clock_tran_budget && *clock_tran < *slew) {
      clock_tran_tightened_load = true;
    }
    const auto name = Design::getPinFullName(pin);
    const auto master = inst == nullptr ? std::string{} : inst->get_cell_master();
    const auto electrical
        = _limits.clockPin({name, master, pin->get_name(), pin->is_io()}, request.wrapper->queryLibertyElectricalPin(master, pin->get_name()), clock_name,
                           pin->is_io() ? std::nullopt : UsableElectricalLimit(configured_tran), std::nullopt,
                           UsableElectricalLimit(request.config->get_sdc_max_transition_ns()), UsableElectricalLimit(request.config->get_sdc_max_cap_pf()));
    auto kind = inst != nullptr && inst->is_macro_block() ? LoadKind::kSinkMacro : LoadKind::kSinkFF;
    if (traced) {
      kind = LoadKind::kExistingClockBranch;
    }
    auto& load = loads.emplace_back(ClockLoad{
        .kind = kind,
        .access_geom = {.point = pin->get_location()},
        .pin_cap_pf = *cap,
        .slew_limit_ns = *slew,
        .pin = pin,
        .receiver_cell = inst == nullptr ? nullptr : _receiver_cells.get(*request.wrapper, inst->get_cell_master()),
        .electrical = electrical,
    });
    if (traced || downstream) {
      const auto window = boundary.applyDownstreamWindow(*pin, _built_windows, load);
      if (downstream && window.has_active_terminals) {
        load.kind = LoadKind::kExistingClockBranch;
      }
      if (window.used_built_window) {
        ++rebuilt_boundary_loads;
      }
    }
  }
  const double port_slew = request.config->get_root_input_slew();
  const auto* arrival_reference = source;
  const auto build_with = [&](const std::vector<ClockLoad>& attempt_loads, bool use_slew_target, ClusterSynthMetrics& out_metrics,
                              DriverAnchorPullStats& out_pulls) -> std::optional<ClockBuildResult> {
    auto input = ClusterSynthesizer::prepare(*request.wrapper, *request.config, *request.root_net, attempt_loads, {port_slew, port_slew}, request.name_prefix,
                                             _limits, clock_name, use_slew_target);
    if (!input) {
      return std::nullopt;
    }
    const auto set_source_slews = [&](const Pin& slew_pin, bool clamp_to_pin_limit) -> void {
      if (const auto synthesized = _built_load_slews.find(Design::getPinFullName(&slew_pin)); synthesized != _built_load_slews.end()) {
        input->source.slew_ns = synthesized->second.late_ns;
        if (synthesized->second.early_ns && *synthesized->second.early_ns != input->source.slew_ns) {
          input->source.early_slew_ns = *synthesized->second.early_ns;
        }
        return;
      }
      input->source.slew_ns = boundary.slew(slew_pin, port_slew, FastStaClockGraphAnalysis::kLate);
      auto early_slew = boundary.slew(slew_pin, port_slew, FastStaClockGraphAnalysis::kEarly);
      if (clamp_to_pin_limit && !slew_pin.is_io()) {
        const double configured_tran = request.config->get_max_buf_tran();
        const auto pin_slew = request.wrapper->queryPinSlewLimit(Wrapper::PinSlewLimitInput{
            .pin = &slew_pin,
            .configured_max_sink_tran_ns = configured_tran,
            .sdc_max_transition_ns = request.config->has_sdc_max_transition() ? std::optional<double>{request.config->get_sdc_max_transition_ns()} : std::nullopt,
        });
        const auto* inst = slew_pin.get_inst();
        const auto master = inst == nullptr ? std::string{} : inst->get_cell_master();
        const auto pin_elec = _limits.clockPin(
            {Design::getPinFullName(&slew_pin), master, slew_pin.get_name(), slew_pin.is_io()},
            request.wrapper->queryLibertyElectricalPin(master, slew_pin.get_name()), clock_name, UsableElectricalLimit(configured_tran), std::nullopt,
            UsableElectricalLimit(request.config->get_sdc_max_transition_ns()), UsableElectricalLimit(request.config->get_sdc_max_cap_pf()));
        for (std::size_t edge = 0U; edge < input->source.slew_ns.size(); ++edge) {
          double upper = pin_slew.value_or(configured_tran);
          if (pin_elec.slew_ns[edge].has_value()) {
            upper = std::min(upper, *pin_elec.slew_ns[edge]);
          }
          if (use_slew_target && has_clock_tran_budget) {
            upper = std::min(upper, *clock_tran);
          }
          if (std::isfinite(upper) && upper > 0.0) {
            input->source.slew_ns[edge] = std::min(input->source.slew_ns[edge], upper);
            early_slew[edge] = std::min(early_slew[edge], input->source.slew_ns[edge]);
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
      set_source_slews(*arrival_reference, arrival_reference == source_arc->input_pin);
    } else if (input->source.liberty && source->get_inst() != nullptr) {
      for (const auto* pin : source->get_inst()->get_pins()) {
        if (pin->get_name() == input->source.liberty->input_port) {
          set_source_slews(*pin, true);
          break;
        }
      }
    } else {
      set_source_slews(*source, false);
    }
    return ClusterSynthesizer::build(*input, &out_metrics, &out_pulls);
  };
  const double preparation_cpu_s = monitor.getCPUSeconds();
  Monitor build_monitor;
  ClusterSynthMetrics metrics;
  std::optional<ClockBuildResult> build_result;
  const auto& config = *request.config;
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
      _driver_pulls += budget_pulls;
    } else {
      metrics = {};
      build_result = build_with(loads, false, metrics, _driver_pulls);
    }
  } else {
    build_result = build_with(loads, false, metrics, _driver_pulls);
  }
  if (!build_result) {
    return failure("unified clock domain could not resolve placement, RC or driver masters");
  }
  auto result = std::move(*build_result);
  if (result.summary.success) {
    if (metrics.load_slews_ns.size() == loads.size()) {
      const bool has_early = metrics.load_early_slews_ns.size() == loads.size();
      for (std::size_t i = 0U; i < loads.size(); ++i) {
        if (loads[i].pin == nullptr) {
          continue;
        }
        std::optional<EdgeValues> early;
        if (has_early && metrics.load_early_slews_ns[i] != metrics.load_slews_ns[i]) {
          early = metrics.load_early_slews_ns[i];
        }
        _built_load_slews.insert_or_assign(Design::getPinFullName(loads[i].pin), SynthesizedPinSlew{metrics.load_slews_ns[i], early});
      }
    }
    _built_windows.insert_or_assign(Design::getPinFullName(arrival_reference),
                                    BoundaryArrivalWindow{metrics.arrival_min_ns, metrics.arrival_max_ns, metrics.terminal_count});
    if (arrival_reference != source) {
      const double post_min = std::max(0.0, metrics.arrival_min_ns - metrics.source_cell_delay_min_ns);
      const double post_max = std::max(post_min, metrics.arrival_max_ns - metrics.source_cell_delay_max_ns);
      _built_windows.insert_or_assign(Design::getPinFullName(source), BoundaryArrivalWindow{post_min, post_max, metrics.terminal_count});
    }
  }
  CTSLOG.info(Loc::current(), "Unified clock clustering: clock=", request.timing_owner->get_clock_name(), ", root=", Design::getPinFullName(source),
              ", loads=", loads.size(), ", endpoints=", metrics.terminal_count, ", rebuilt_boundary_loads=", rebuilt_boundary_loads,
              ", buffers=", result.output.inserted_insts.size(), ", checked_nets=", metrics.checked_net_count, ", preparation_cpu_s=", preparation_cpu_s,
              ", clustering_cpu_s=", build_monitor.getCPUSeconds(), ", clustering_wall_s=", build_monitor.getElapsedSeconds(),
              ", success=", result.summary.success);
  return result;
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
