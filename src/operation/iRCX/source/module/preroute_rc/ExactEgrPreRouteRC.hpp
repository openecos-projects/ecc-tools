// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ExactEgr.hpp"
#include "PreRouteRCContext.hpp"

namespace ircx {

inline PreRouteRCGrid preRouteGrid(const irt::ExactEgrGridInfo& grid)
{
  return {grid.micron_dbu, grid.x_edges, grid.y_edges, grid.all_layer_names, grid.bottom_active_layer};
}

namespace detail {
inline const irt::ExactEgrGridInfo& validatedExactEgrGrid(const PreRouteRCContext& ctx, const irt::ExactEgrSession& session)
{
  const auto& grid = session.gridInfo();
  if (grid.micron_dbu != ctx.gridInfo().micron_dbu || grid.all_layer_names != ctx.gridInfo().all_layer_names) {
    throw std::invalid_argument("Incompatible RC and routing units or layers");
  }
  return grid;
}

inline std::vector<PreRouteSegment> exactEgrSegments(const irt::ExactEgrNetRouteView& route)
{
  std::vector<PreRouteSegment> segments;
  segments.reserve(route.num_edges);
  for (int32_t i = 0; i < route.num_edges; ++i) {
    const auto& edge = route.edges[i];
    if (edge.kind == 0) {
      const auto& a = route.vertices[edge.from];
      const auto& b = route.vertices[edge.to];
      segments.push_back({a.layer, a.x_dbu, a.y_dbu, b.x_dbu, b.y_dbu});
    }
  }
  return segments;
}

inline ViaRC pinAccessViaRC(const PreRouteRCContext& ctx, std::string_view net, int32_t cut, bool active)
{
  return active ? ctx.viaRCForNet(net, cut) : ctx.estimator().viaRC(ctx.viaIdForLayer(cut), 1);
}
}  // namespace detail

inline PreRouteNetRC estimateExactEgrNetRC(const PreRouteRCContext& ctx, const irt::ExactEgrSession& session, int32_t net_id,
                                           bool include_pin_access_vias = true, std::optional<bool> shielded_override = std::nullopt)
{
  const auto& grid = detail::validatedExactEgrGrid(ctx, session);
  const auto route = session.getNetRoute(net_id);
  if (route.num_vertices <= 0 || route.status == irt::ExactEgrNetStatus::kUnrouted || route.status == irt::ExactEgrNetStatus::kExcluded) {
    return {};
  }
  const auto sampler = session.makeUtilizationSampler(net_id);
  const auto segments = detail::exactEgrSegments(route);
  auto result = ctx.estimateRoute(route.name, segments, {}, sampler, shielded_override);
  for (int32_t i = 0; i < route.num_edges; ++i) {
    const auto& edge = route.edges[i];
    if (edge.kind != 0)
      result.addVia(ctx.viaRCForNet(route.name, std::min(route.vertices[edge.from].layer, route.vertices[edge.to].layer)));
  }
  if (include_pin_access_vias) {
    // ExactEgr counts below-active access cuts per pin and shared active cuts per vertex.
    std::set<std::pair<int32_t, int32_t>> seen;
    for (const auto& pin : route.pins) {
      for (int32_t l = std::min(pin.physical_layer, pin.access_layer); l < std::max(pin.physical_layer, pin.access_layer); ++l) {
        const bool active = l >= grid.bottom_active_layer;
        if (active && pin.vertex_idx >= 0 && !seen.emplace(pin.vertex_idx, l).second) {
          continue;
        }
        result.addVia(detail::pinAccessViaRC(ctx, route.name, l, active), true);
      }
    }
  }
  return result;
}

struct PreRouteRCTreeNode
{
  int32_t x_dbu = 0, y_dbu = 0;
  int8_t layer = 0;
  double c_quiet_ff = 0.0;
  double c_switching_ff = 0.0;
  double c_total_ff() const noexcept { return c_quiet_ff + c_switching_ff; }
  double c_eff_ff(double miller_k = 1.0) const noexcept { return c_quiet_ff + miller_k * c_switching_ff; }
};

enum class PreRouteRCBranchKind : uint8_t
{
  kWire = 0,
  kWireVia = 1,
  kPinAccessVia = 2
};

struct PreRouteRCTreeBranch
{
  int32_t from = 0, to = 0;
  int8_t layer = 0;  // Routing layer for wire, lower layer for a cut.
  PreRouteRCBranchKind kind = PreRouteRCBranchKind::kWire;
  double r_ohm = 0.0;
};

struct PreRouteRCTreePin
{
  std::string name;
  int32_t node_idx = -1;  // Physical terminal, or route vertex when access vias are disabled.
  int8_t physical_layer = 0;
  bool is_driver = false;
};

// Owning, unrooted tree. Route vertices retain their indices. Wire branches
// follow increasing coordinates, independently of the driver location.
struct PreRouteRCTree
{
  int32_t net_id = -1;
  std::string name;
  std::vector<PreRouteRCTreeNode> nodes;
  std::vector<PreRouteRCTreeBranch> branches;
  std::vector<PreRouteRCTreePin> pins;
  PreRouteNetRC summary;
};

namespace detail {
inline void addPiSection(PreRouteRCTree& tree, PreRouteRCTreeBranch branch, double quiet, double switching)
{
  tree.branches.push_back(branch);
  for (const auto idx : {branch.from, branch.to}) {
    tree.nodes[idx].c_quiet_ff += 0.5 * quiet;
    tree.nodes[idx].c_switching_ff += 0.5 * switching;
  }
}

inline void addWireSections(PreRouteRCTree& tree, const PreRouteRCContext& ctx, const irt::ExactEgrNetRouteView& route,
                            const irt::ExactEgrUtilizationSampler& sampler, bool shielded)
{
  const auto segments = exactEgrSegments(route);
  std::vector<WireId> rules;
  rules.reserve(segments.size());
  for (const auto& s : segments) {
    if (s.layer < 0)
      throw std::out_of_range("RC segment layer");
    rules.push_back(ctx.wireIdForNet(route.name, s.layer));
  }
  const auto scales = ctx.endpointScales(segments, rules);
  std::vector<PreRouteNetRC> layers(scales.size());

  std::size_t index = 0;
  for (int32_t i = 0; i < route.num_edges; ++i) {
    const auto& edge = route.edges[i];
    if (edge.kind != 0)
      continue;
    const auto& s = segments[index];
    const auto wire = rules[index++];
    const auto layer = static_cast<int8_t>(s.layer);
    const double scale = scales.at(layer);
    auto& part = layers.at(layer);
    int32_t prev = edge.from, end = edge.to;
    if (s.x1 > s.x2 || s.y1 > s.y2)
      std::swap(prev, end);

    // Delay emission until the next GCell. This keeps a clipped last section
    // attached to the original vertex and combines finer samples after the SI split.
    struct Section
    {
      int32_t x = 0, y = 0;
      double r = 0, quiet = 0, switching = 0;
    };
    Section section;
    bool pending = false;
    auto flush = [&](int32_t next) {
      addPiSection(tree, {prev, next, layer, PreRouteRCBranchKind::kWire, section.r}, scale * section.quiet, scale * section.switching);
      prev = next;
      section = {};
    };
    ctx.visitSegmentRC(s, wire, sampler, shielded, [&](PreRouteSegment sub, int32_t gx, int32_t gy, Utilization signal, const WireRC& rc) {
      if (pending && (section.x != sub.x2 || section.y != sub.y2)) {
        const auto next = static_cast<int32_t>(tree.nodes.size());
        tree.nodes.push_back({section.x, section.y, layer});
        flush(next);
      }
      pending = true;
      section.x = sub.x2;
      section.y = sub.y2;
      const auto [quiet, switching] = ctx.splitIntervalCapacitance(layer, gx, gy, signal, rc, shielded);
      section.r += rc.r_ohm;
      section.quiet += quiet;
      section.switching += switching;
      PreRouteRCContext::accumulate(part.wire, rc);
      part.c_quiet_ff += quiet;
      part.c_switching_ff += switching;
    });
    flush(end);  // A completely clipped edge still connects its vertices at zero ohms.
  }
  tree.summary = PreRouteRCContext::sumWireLayers(layers, scales);
}
}  // namespace detail

// Safe for concurrent reads while the session remains unmodified.
inline PreRouteRCTree buildExactEgrNetRCTree(const PreRouteRCContext& ctx, const irt::ExactEgrSession& session, int32_t net_id,
                                             bool include_pin_access_vias = true, std::optional<bool> shielded_override = std::nullopt)
{
  const auto& grid = detail::validatedExactEgrGrid(ctx, session);
  const auto route = session.getNetRoute(net_id);
  PreRouteRCTree tree;
  tree.net_id = net_id;
  tree.name = route.name;
  tree.pins.reserve(route.pins.size());
  for (const auto& pin : route.pins)
    tree.pins.push_back({pin.name, -1, pin.physical_layer, pin.is_driver});
  if (route.num_vertices <= 0 || route.status == irt::ExactEgrNetStatus::kUnrouted || route.status == irt::ExactEgrNetStatus::kExcluded)
    return tree;

  tree.nodes.reserve(route.num_vertices + route.pins.size());
  tree.branches.reserve(route.num_edges + route.pins.size());
  for (int32_t i = 0; i < route.num_vertices; ++i) {
    const auto& v = route.vertices[i];
    tree.nodes.push_back({v.x_dbu, v.y_dbu, v.layer});
  }
  if (route.num_edges > 0)
    detail::addWireSections(tree, ctx, route, session.makeUtilizationSampler(net_id), shielded_override.value_or(ctx.isNetShielded(route.name)));

  auto addVia = [&](int32_t from, int32_t to, int8_t layer, PreRouteRCBranchKind kind, ViaRC via) {
    detail::addPiSection(tree, {from, to, layer, kind, via.r_ohm()}, via.c_ff(), 0);
    tree.summary.addVia(via, kind == PreRouteRCBranchKind::kPinAccessVia);
  };
  for (int32_t i = 0; i < route.num_edges; ++i) {
    const auto& edge = route.edges[i];
    if (edge.kind != 0) {
      const auto layer = std::min(route.vertices[edge.from].layer, route.vertices[edge.to].layer);
      addVia(edge.from, edge.to, layer, PreRouteRCBranchKind::kWireVia, ctx.viaRCForNet(route.name, layer));
    }
  }

  std::map<std::pair<int32_t, int32_t>, int32_t> shared;
  for (std::size_t i = 0; i < route.pins.size(); ++i) {
    const auto& pin = route.pins[i];
    if (pin.vertex_idx < 0 || pin.vertex_idx >= route.num_vertices)
      continue;
    auto& terminal = tree.pins[i].node_idx;
    terminal = pin.vertex_idx;
    if (!include_pin_access_vias)
      continue;
    const auto& vertex = route.vertices[pin.vertex_idx];
    const int32_t step = pin.physical_layer > pin.access_layer ? 1 : -1;
    for (int32_t l = pin.access_layer; l != pin.physical_layer; l += step) {
      const auto cut = static_cast<int8_t>(std::min(l, l + step));
      const bool active = cut >= grid.bottom_active_layer;
      const auto next = static_cast<int32_t>(tree.nodes.size());
      if (active) {
        const auto [it, inserted] = shared.emplace(std::make_pair(pin.vertex_idx, cut), next);
        if (!inserted) {
          terminal = it->second;
          continue;
        }
      }
      tree.nodes.push_back({vertex.x_dbu, vertex.y_dbu, static_cast<int8_t>(l + step)});
      addVia(terminal, next, cut, PreRouteRCBranchKind::kPinAccessVia, detail::pinAccessViaRC(ctx, route.name, cut, active));
      terminal = next;
    }
  }
  return tree;
}

}  // namespace ircx
