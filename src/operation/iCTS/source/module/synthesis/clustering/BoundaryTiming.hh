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
#pragma once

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

#include "ClockTreeBuilder.hh"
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

}  // namespace icts::clustering
