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
/** @file FastSTAClockWireLayers.cc
 *  @brief Linear tree DP for preferred tracks and resistance-bounded same-layer jogs.
 */
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "FastSTAClockWire.hh"

namespace icts {
namespace {
constexpr auto kInfinity = std::numeric_limits<double>::infinity();
constexpr std::size_t kNoIndex = std::numeric_limits<std::size_t>::max();
constexpr unsigned kNoChoice = 4;
constexpr unsigned kFixedLayer = 2;
using WireCosts = std::array<double, 3>;

struct Choice
{
  unsigned previous_mask = kNoChoice;
  unsigned label = kNoChoice;
};

struct Vertex
{
  std::vector<std::pair<std::size_t, std::size_t>> children;  // Vertex, wire.
  std::vector<std::array<Choice, 4>> history;
  std::pair<std::size_t, std::size_t> fixed_span{kNoIndex, 0};
  std::array<double, 3> cost{kInfinity, kInfinity, kInfinity};  // H, V, no parent.
  std::array<unsigned, 3> child_mask{kNoChoice, kNoChoice, kNoChoice};
};

auto junctionCost(const ClockWireTechnology& technology, const ClockWireSite& site, unsigned mask, std::pair<std::size_t, std::size_t> fixed_span) -> double
{
  auto [low, high] = fixed_span;
  const auto include = [&](std::size_t layer) -> void {
    low = std::min(low, layer);
    high = std::max(high, layer);
  };
  for (const auto& terminal : site.terminals)
    include(terminal.layer);
  if ((mask & 1U) != 0)
    include(technology.horizontal_layer);
  if ((mask & 2U) != 0)
    include(technology.vertical_layer);
  if (low == kNoIndex)
    return 0;
  for (auto layer = low; layer < high; ++layer) {
    if (site.blocked_vias.contains(layer))
      return kInfinity;
  }
  return FastStaClockWire::stackResistance(technology, low, high);
}

auto pathLength(const std::vector<ClockWireSite>& sites, const ClockWireLeg& wire, std::size_t layer) -> std::optional<int64_t>
{
  const auto& a = sites[wire.from].point;
  const auto& b = sites[wire.to].point;
  const auto found = wire.layer_paths.find(layer);
  if (found == wire.layer_paths.end())
    return std::abs(static_cast<int64_t>(a.x_dbu) - b.x_dbu) + std::abs(static_cast<int64_t>(a.y_dbu) - b.y_dbu);
  const auto& points = found->second;
  if (points.size() < 2 || points.front().x_dbu != a.x_dbu || points.front().y_dbu != a.y_dbu || points.back().x_dbu != b.x_dbu
      || points.back().y_dbu != b.y_dbu)
    return std::nullopt;
  int64_t length = 0;
  for (std::size_t i = 1; i < points.size(); ++i) {
    const auto dx = std::abs(static_cast<int64_t>(points[i - 1].x_dbu) - points[i].x_dbu);
    const auto dy = std::abs(static_cast<int64_t>(points[i - 1].y_dbu) - points[i].y_dbu);
    if (dx != 0 && dy != 0)
      return std::nullopt;
    length += dx + dy;
  }
  return length;
}

auto isValidPinAccessEscapeStub(const ClockWireTechnology& technology, const std::vector<ClockWireSite>& sites, const ClockWireLeg& wire) -> bool
{
  if (!wire.pin_access_escape)
    return false;
  const auto& from = sites[wire.from];
  const auto& to = sites[wire.to];
  if (from.terminals.empty() && to.terminals.empty())
    return false;
  const auto dx = std::abs(static_cast<int64_t>(from.point.x_dbu) - to.point.x_dbu);
  const auto dy = std::abs(static_cast<int64_t>(from.point.y_dbu) - to.point.y_dbu);
  if ((dx == 0) == (dy == 0))
    return false;
  const bool vertical = dx == 0;
  const auto& base_layer = technology.layers[vertical ? technology.vertical_layer : technology.horizontal_layer];
  const auto& ortho_layer = technology.layers[vertical ? technology.horizontal_layer : technology.vertical_layer];
  const auto coord = vertical ? from.point.x_dbu : from.point.y_dbu;
  if (FastStaClockWire::nearestTrack(base_layer, vertical, coord, coord, coord).has_value())
    return false;
  for (const auto endpoint : {wire.from, wire.to}) {
    if (!sites[endpoint].terminals.empty())
      continue;
    const auto ortho_coord = vertical ? sites[endpoint].point.y_dbu : sites[endpoint].point.x_dbu;
    if (!FastStaClockWire::nearestTrack(ortho_layer, !vertical, ortho_coord, ortho_coord, ortho_coord).has_value())
      return false;
  }
  return true;
}

auto viaBlockedToLayer(const ClockWireSite& site, std::size_t target_layer) -> bool
{
  if (site.blocked_vias.empty())
    return false;
  auto low = target_layer;
  auto high = target_layer;
  for (const auto& terminal : site.terminals) {
    low = std::min(low, terminal.layer);
    high = std::max(high, terminal.layer);
  }
  for (auto via = low; via < high; ++via) {
    if (site.blocked_vias.contains(via))
      return true;
  }
  return false;
}

auto wireCosts(const ClockWireTechnology& technology, const std::vector<ClockWireSite>& sites, const ClockWireLeg& wire, std::optional<double> width_um,
               double jog_budget_ohm, const std::array<int64_t, 2>& run_length_dbu) -> WireCosts
{
  const auto& a = sites[wire.from].point;
  const auto& b = sites[wire.to].point;
  const auto dx = std::abs(static_cast<int64_t>(a.x_dbu) - b.x_dbu);
  const auto dy = std::abs(static_cast<int64_t>(a.y_dbu) - b.y_dbu);
  WireCosts result{kInfinity, kInfinity, kInfinity};
  const std::array layers{technology.horizontal_layer, technology.vertical_layer};
  if (wire.fixed_layer && wire.layer != layers[0] && wire.layer != layers[1]) {
    const auto& metal = technology.layers[wire.layer];
    const bool vertical = dx == 0;
    const auto coordinate = vertical ? a.x_dbu : a.y_dbu;
    const auto width = FastStaClockWire::wireWidthDbu(technology, wire.layer, width_um);
    const bool track_ok = FastStaClockWire::nearestTrack(metal, vertical, coordinate, coordinate, coordinate).has_value()
                          || (wire.layer <= std::max(layers[0], layers[1]) && isValidPinAccessEscapeStub(technology, sites, wire));
    if ((dx == 0 || dy == 0) && vertical != metal.horizontal && std::isfinite(width) && width > 0 && !wire.blocked_layers.contains(wire.layer) && track_ok)
      result[kFixedLayer] = metal.sheet_resistance_ohm * static_cast<double>(dx + dy) / width;
    return result;
  }
  for (unsigned label = 0; label < layers.size(); ++label) {
    if (wire.blocked_layers.contains(layers[label]) && !wire.layer_paths.contains(layers[label]))
      continue;
    const auto length = pathLength(sites, wire, layers[label]);
    if (!length)
      continue;
    const auto& layer = technology.layers[layers[label]];
    const auto width = FastStaClockWire::wireWidthDbu(technology, layers[label], width_um);
    if (!std::isfinite(width) || width <= 0)
      continue;
    const auto resistance = layer.sheet_resistance_ohm * static_cast<double>(*length) / width;
    const auto run_resistance = layer.sheet_resistance_ohm * static_cast<double>(run_length_dbu[label]) / width;
    // A same-layer jog may replace a turn/access via only while its entire
    // resistance is no larger than one transition between the routing pair.
    // This is a bounded pre-route approximation, not a detailed-router rule.
    // Long legs retain their declared preferred layer; no fitted length cutoff.
    const auto horizontal = a.y_dbu == b.y_dbu;
    const auto coordinate = horizontal ? a.y_dbu : a.x_dbu;
    if (const auto path = wire.layer_paths.find(layers[label]); path != wire.layer_paths.end()) {
      bool on_tracks = true;
      for (std::size_t i = 1; on_tracks && i < path->second.size(); ++i) {
        const auto& p = path->second[i - 1];
        const auto& q = path->second[i];
        const bool vertical = p.x_dbu == q.x_dbu;
        const auto track_coordinate = vertical ? p.x_dbu : p.y_dbu;
        on_tracks = FastStaClockWire::nearestTrack(layer, vertical, track_coordinate, track_coordinate, track_coordinate).has_value();
      }
      if (!on_tracks)
        continue;
    } else {
      const auto track = FastStaClockWire::nearestTrack(layer, !horizontal, coordinate, coordinate, coordinate);
      if (!track && dx + dy != 0) {
        const bool preferred_axis = layer.horizontal == horizontal;
        const bool pin_escape = isValidPinAccessEscapeStub(technology, sites, wire);
        const auto preferred_layer = horizontal ? technology.horizontal_layer : technology.vertical_layer;
        const bool preferred_unavailable = (wire.blocked_layers.contains(preferred_layer) && !wire.layer_paths.contains(preferred_layer))
                                           || viaBlockedToLayer(sites[wire.from], preferred_layer) || viaBlockedToLayer(sites[wire.to], preferred_layer);
        if (!pin_escape || (!preferred_axis && !preferred_unavailable))
          continue;
      }
    }
    // An electrically cheaper short jog cannot cross another net's fixed pin
    // metal. If the preferred track is blocked, retain a clear alternate-layer
    // path for the coarse skeleton even when it exceeds the short-jog budget.
    const auto preferred_blocked = wire.blocked_layers.contains(wire.layer) && !wire.layer_paths.contains(wire.layer);
    if (layers[label] == wire.layer || (!wire.fixed_layer && (run_resistance <= jog_budget_ohm || preferred_blocked)))
      result[label] = resistance;
  }
  return result;
}

// A route's eligibility for a same-layer jog must not depend on how many
// collinear pieces FLUTE/terminal attachment happened to split it into.
auto straightRunLengths(const ClockWireTechnology& technology, const std::vector<ClockWireSite>& sites, const std::vector<ClockWireLeg>& wires,
                        const std::vector<std::vector<std::pair<std::size_t, std::size_t>>>& adjacent) -> std::vector<std::array<int64_t, 2>>
{
  std::vector<std::size_t> parents(wires.size());
  std::iota(parents.begin(), parents.end(), 0);
  const auto root = [&](std::size_t i) -> std::size_t {
    while (parents[i] != i) {
      parents[i] = parents[parents[i]];
      i = parents[i];
    }
    return i;
  };
  const auto horizontal = [&](std::size_t i) -> bool { return sites[wires[i].from].point.y_dbu == sites[wires[i].to].point.y_dbu; };
  for (const auto& links : adjacent) {
    std::array<std::size_t, 2> first{kNoIndex, kNoIndex};
    for (const auto& [neighbor, wire] : links) {
      if (wires[wire].fixed_layer && wires[wire].layer != technology.horizontal_layer && wires[wire].layer != technology.vertical_layer)
        continue;
      const auto axis = horizontal(wire) ? 0U : 1U;
      if (first[axis] == kNoIndex)
        first[axis] = wire;
      else
        parents[root(wire)] = root(first[axis]);
    }
  }
  std::vector<int64_t> low(wires.size(), std::numeric_limits<int64_t>::max());
  std::vector<int64_t> high(wires.size(), std::numeric_limits<int64_t>::min());
  std::vector<std::array<int64_t, 2>> extra(wires.size());
  const std::array layers{technology.horizontal_layer, technology.vertical_layer};
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto r = root(i);
    const auto& a = sites[wires[i].from].point;
    const auto& b = sites[wires[i].to].point;
    low[r] = std::min<int64_t>(low[r], horizontal(i) ? std::min(a.x_dbu, b.x_dbu) : std::min(a.y_dbu, b.y_dbu));
    high[r] = std::max<int64_t>(high[r], horizontal(i) ? std::max(a.x_dbu, b.x_dbu) : std::max(a.y_dbu, b.y_dbu));
    const auto straight = std::abs(static_cast<int64_t>(a.x_dbu) - b.x_dbu) + std::abs(static_cast<int64_t>(a.y_dbu) - b.y_dbu);
    for (std::size_t label = 0; label < layers.size(); ++label) {
      if (const auto length = pathLength(sites, wires[i], layers[label]); length)
        extra[r][label] += *length - straight;
    }
  }
  std::vector<std::array<int64_t, 2>> result(wires.size());
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto r = root(i);
    for (std::size_t label = 0; label < layers.size(); ++label)
      result[i][label] = high[r] - low[r] + extra[r][label];
  }
  return result;
}

auto solveVertex(const ClockWireTechnology& technology, const ClockWireSite& site, Vertex& vertex, const std::vector<Vertex>& vertices,
                 const std::vector<WireCosts>& wire_costs) -> void
{
  std::array<double, 4> cost{0, kInfinity, kInfinity, kInfinity};
  for (const auto& [child, wire] : vertex.children) {
    auto& history = vertex.history.emplace_back();
    std::array<double, 4> next{kInfinity, kInfinity, kInfinity, kInfinity};
    for (unsigned mask = 0; mask < cost.size(); ++mask) {
      for (unsigned label = 0; label < wire_costs[wire].size(); ++label) {
        const auto combined = label == kFixedLayer ? mask : mask | (1U << label);
        const auto candidate = cost[mask] + vertices[child].cost[label] + wire_costs[wire][label];
        if (candidate < next[combined]) {
          next[combined] = candidate;
          history[combined] = {mask, label};
        }
      }
    }
    cost = next;
  }
  for (unsigned parent = 0; parent < vertex.cost.size(); ++parent) {
    const auto parent_mask = parent < 2 ? 1U << parent : 0;
    for (unsigned mask = 0; mask < cost.size(); ++mask) {
      const auto candidate = cost[mask] + junctionCost(technology, site, mask | parent_mask, vertex.fixed_span);
      if (candidate < vertex.cost[parent]) {
        vertex.cost[parent] = candidate;
        vertex.child_mask[parent] = mask;
      }
    }
  }
}
}  // namespace

auto FastStaClockWire::stackResistance(const ClockWireTechnology& technology, std::size_t low, std::size_t high) -> double
{
  double result = 0;
  for (auto i = low; i < high; ++i) {
    if (i >= technology.vias.size())
      return kInfinity;
    const auto& via = technology.vias[i];
    if (!via.has_value() || !std::isfinite(via.value().resistance_ohm) || via.value().resistance_ohm < 0)
      return kInfinity;
    result += via.value().resistance_ohm;
  }
  return result;
}

auto FastStaClockWire::assignLayers(const ClockWireTechnology& technology, std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires,
                                    std::optional<double> wire_width_um) -> std::optional<std::string>
{
  if (sites.empty() || wires.size() + 1 != sites.size())
    return "layered_geometry_is_not_tree";
  std::vector<std::vector<std::pair<std::size_t, std::size_t>>> adjacent(sites.size());
  const auto low = std::min(technology.horizontal_layer, technology.vertical_layer);
  const auto high = std::max(technology.horizontal_layer, technology.vertical_layer);
  const auto budget = stackResistance(technology, low, high);
  if (!std::isfinite(budget))
    return "layered_routing_pair_via_unavailable";
  std::vector<Vertex> vertices(sites.size());
  std::vector<WireCosts> wire_costs;
  wire_costs.reserve(wires.size());
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& wire = wires[i];
    if (wire.from >= sites.size() || wire.to >= sites.size())
      return "layered_wire_endpoint_invalid";
    if (wire.layer >= technology.layers.size())
      return "layered_wire_layer_invalid";
    if (wire.fixed_layer && wire.layer != technology.horizontal_layer && wire.layer != technology.vertical_layer) {
      for (const auto end : {wire.from, wire.to}) {
        auto& [first, last] = vertices[end].fixed_span;
        first = std::min(first, wire.layer);
        last = std::max(last, wire.layer);
      }
    }
    adjacent[wire.from].emplace_back(wire.to, i);
    adjacent[wire.to].emplace_back(wire.from, i);
  }
  const auto run_lengths = straightRunLengths(technology, sites, wires, adjacent);
  for (std::size_t i = 0; i < wires.size(); ++i) {
    wire_costs.push_back(wireCosts(technology, sites, wires[i], wire_width_um, budget, run_lengths[i]));
  }
  std::vector<std::size_t> parent(sites.size(), kNoIndex);
  std::vector<std::size_t> order{0};
  parent[0] = 0;
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto v = order[i];
    for (const auto& [neighbor, wire] : adjacent[v]) {
      if (neighbor == parent[v])
        continue;
      if (parent[neighbor] != kNoIndex)
        return "layered_geometry_has_cycle";
      parent[neighbor] = v;
      vertices[v].children.emplace_back(neighbor, wire);
      order.push_back(neighbor);
    }
  }
  if (order.size() != sites.size())
    return "layered_geometry_disconnected";
  for (const auto i : std::views::reverse(order))
    solveVertex(technology, sites[i], vertices[i], vertices, wire_costs);
  if (!std::isfinite(vertices[0].cost[2])) {
    for (const auto i : std::views::reverse(order)) {
      if (std::ranges::any_of(vertices[i].cost, [](double cost) -> bool { return std::isfinite(cost); }))
        continue;
      std::string reason = "layered_assignment_unavailable:site=" + sites[i].name + ":xy=" + std::to_string(sites[i].point.x_dbu) + ','
                           + std::to_string(sites[i].point.y_dbu) + ":terminal_layers=";
      for (const auto& terminal : sites[i].terminals)
        reason += std::to_string(terminal.layer) + ',';
      reason += ":blocked_vias=";
      for (const auto via : sites[i].blocked_vias)
        reason += std::to_string(via) + ',';
      reason += ":legs=";
      for (const auto& [neighbor, wire] : adjacent[i]) {
        reason += std::to_string(sites[neighbor].point.x_dbu) + ',' + std::to_string(sites[neighbor].point.y_dbu) + '[' + std::to_string(wire_costs[wire][0])
                  + ',' + std::to_string(wire_costs[wire][1]) + "]:child_cost=" + std::to_string(vertices[neighbor].cost[0]) + ','
                  + std::to_string(vertices[neighbor].cost[1]) + ":terminal_layers=";
        for (const auto& terminal : sites[neighbor].terminals)
          reason += std::to_string(terminal.layer) + ',';
        reason += ":blocked_vias=";
        for (const auto via : sites[neighbor].blocked_vias)
          reason += std::to_string(via) + ',';
        reason += ';';
      }
      return reason;
    }
    return "layered_assignment_unavailable";
  }
  std::vector<std::pair<std::size_t, unsigned>> pending{{0, 2}};
  const std::array layers{technology.horizontal_layer, technology.vertical_layer};
  while (!pending.empty()) {
    const auto [v, parent_label] = pending.back();
    pending.pop_back();
    const auto& vertex = vertices[v];
    auto mask = vertex.child_mask[parent_label];
    for (auto i = vertex.children.size(); i > 0; --i) {
      const auto& choice = vertex.history[i - 1][mask];
      if (choice.label > kFixedLayer)
        return "layered_assignment_trace_invalid";
      const auto [child, wire] = vertex.children[i - 1];
      if (choice.label != kFixedLayer)
        wires[wire].layer = layers[choice.label];
      pending.emplace_back(child, choice.label);
      mask = choice.previous_mask;
    }
  }
  for (auto& site : sites) {
    site.layers.clear();
    for (const auto& terminal : site.terminals)
      site.layers.insert(terminal.layer);
  }
  for (const auto& wire : wires) {
    sites[wire.from].layers.insert(wire.layer);
    sites[wire.to].layers.insert(wire.layer);
  }
  for (auto& site : sites) {
    if (site.layers.empty())
      site.layers.insert(technology.horizontal_layer);
  }
  return std::nullopt;
}
}  // namespace icts
