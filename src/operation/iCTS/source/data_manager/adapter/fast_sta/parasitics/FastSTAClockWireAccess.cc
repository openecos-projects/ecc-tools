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
/** @file FastSTAClockWireAccess.cc
 *  @brief Land clock terminals on owned pin metal and declared routing tracks.
 */
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTAClockWire.hh"
#include "boost/geometry.hpp"
#include "boost/geometry/index/rtree.hpp"
#include "io/Wrapper.hh"
#include "wire/ClockWireGeometry.hh"

namespace icts {
namespace {
auto layerDistance(const ClockWireTechnology& technology, const std::set<std::size_t>& used, std::size_t layer) -> std::size_t
{
  const auto low = used.empty() ? std::min(technology.horizontal_layer, technology.vertical_layer) : *used.begin();
  const auto high = used.empty() ? std::max(technology.horizontal_layer, technology.vertical_layer) : *used.rbegin();
  if (layer < low)
    return low - layer;
  return layer > high ? layer - high : 0;
}

struct PinPointCandidate
{
  FastStaPoint point;
  bool off_preferred_track = false;
};

auto pinPoint(const ClockWireTechnology& technology, const ClockWireLayer& layer, const ClockWireRect& rectangle, const FastStaNode& node,
              std::optional<double> width_um) -> std::optional<PinPointCandidate>
{
  const auto width = width_um ? *width_um * technology.dbu_per_um : layer.width_dbu;
  if (!std::isfinite(width) || width <= 0)
    return std::nullopt;
  const auto margin = static_cast<int64_t>(std::ceil(width / 2));
  const auto xlow = rectangle.xmin + margin;
  const auto xhigh = rectangle.xmax - margin;
  const auto ylow = rectangle.ymin + margin;
  const auto yhigh = rectangle.ymax - margin;
  if (xlow > xhigh || ylow > yhigh)
    return std::nullopt;
  const auto& xlayer = layer.horizontal ? technology.layers[technology.vertical_layer] : layer;
  const auto& ylayer = layer.horizontal ? layer : technology.layers[technology.horizontal_layer];
  auto x = FastStaClockWire::nearestTrack(xlayer, true, node.location.x_dbu, xlow, xhigh);
  auto y = FastStaClockWire::nearestTrack(ylayer, false, node.location.y_dbu, ylow, yhigh);
  const bool has_x = x.has_value();
  const bool has_y = y.has_value();
  if (!has_x && !has_y)
    return std::nullopt;
  const bool preferred_on_track = layer.horizontal ? has_y : has_x;
  // A terminal can land along an orthogonal via-stack track when a standard-cell
  // pin sits between its own layer's preferred tracks, or clamp along a long port.
  if (!x)
    x = std::clamp<int64_t>(node.location.x_dbu, xlow, xhigh);
  if (!y)
    y = std::clamp<int64_t>(node.location.y_dbu, ylow, yhigh);
  if (*x < std::numeric_limits<int>::min() || *x > std::numeric_limits<int>::max() || *y < std::numeric_limits<int>::min()
      || *y > std::numeric_limits<int>::max())
    return std::nullopt;
  return PinPointCandidate{FastStaPoint{static_cast<int>(*x), static_cast<int>(*y)}, !preferred_on_track};
}

auto collapseZeroWires(std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires) -> void
{
  std::vector<std::size_t> parents(sites.size());
  std::iota(parents.begin(), parents.end(), 0);
  const auto root = [&](std::size_t v) -> std::size_t {
    while (parents[v] != v) {
      parents[v] = parents[parents[v]];
      v = parents[v];
    }
    return v;
  };
  bool collapsed = false;
  for (const auto& wire : wires) {
    const auto& a = sites[wire.from].point;
    const auto& b = sites[wire.to].point;
    if (a.x_dbu == b.x_dbu && a.y_dbu == b.y_dbu) {
      parents[root(wire.to)] = root(wire.from);
      collapsed = true;
    }
  }
  if (!collapsed)
    return;
  std::vector<std::size_t> new_id(sites.size(), std::numeric_limits<std::size_t>::max());
  std::vector<ClockWireSite> compact;
  for (std::size_t i = 0; i < sites.size(); ++i) {
    const auto r = root(i);
    if (new_id[r] == std::numeric_limits<std::size_t>::max()) {
      new_id[r] = compact.size();
      compact.push_back({sites[r].name, sites[r].point, {}, {}, {}});
    }
    auto& target = compact[new_id[r]];
    target.layers.insert(sites[i].layers.begin(), sites[i].layers.end());
    target.terminals.insert(target.terminals.end(), sites[i].terminals.begin(), sites[i].terminals.end());
  }
  std::vector<ClockWireLeg> kept;
  kept.reserve(wires.size());
  for (auto wire : wires) {
    wire.from = new_id[root(wire.from)];
    wire.to = new_id[root(wire.to)];
    if (wire.from != wire.to)
      kept.push_back(wire);
  }
  sites = std::move(compact);
  wires = std::move(kept);
}

auto pruneUnusedLeaves(std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires) -> void
{
  std::vector<std::vector<std::size_t>> adjacent(sites.size());
  for (std::size_t i = 0; i < wires.size(); ++i) {
    adjacent[wires[i].from].push_back(i);
    adjacent[wires[i].to].push_back(i);
  }
  std::vector<std::size_t> degree(sites.size()), pending;
  for (std::size_t i = 0; i < sites.size(); ++i) {
    degree[i] = adjacent[i].size();
    if (degree[i] <= 1 && sites[i].terminals.empty())
      pending.push_back(i);
  }
  std::vector<bool> removed_site(sites.size()), removed_wire(wires.size());
  while (!pending.empty()) {
    const auto site = pending.back();
    pending.pop_back();
    if (removed_site[site])
      continue;
    removed_site[site] = true;
    for (const auto edge : adjacent[site]) {
      if (removed_wire[edge])
        continue;
      removed_wire[edge] = true;
      const auto other = wires[edge].from == site ? wires[edge].to : wires[edge].from;
      if (--degree[other] <= 1 && sites[other].terminals.empty())
        pending.push_back(other);
    }
  }
  std::vector<std::size_t> new_id(sites.size());
  std::vector<ClockWireSite> kept_sites;
  for (std::size_t i = 0; i < sites.size(); ++i) {
    if (!removed_site[i]) {
      new_id[i] = kept_sites.size();
      kept_sites.push_back(std::move(sites[i]));
    }
  }
  std::vector<ClockWireLeg> kept_wires;
  for (std::size_t i = 0; i < wires.size(); ++i) {
    if (!removed_wire[i]) {
      auto wire = wires[i];
      wire.from = new_id[wire.from];
      wire.to = new_id[wire.to];
      kept_wires.push_back(wire);
    }
  }
  sites = std::move(kept_sites);
  wires = std::move(kept_wires);
}
}  // namespace

auto FastStaClockWire::nearestTrack(const ClockWireLayer& layer, bool vertical, int64_t coordinate, int64_t low, int64_t high) -> std::optional<int64_t>
{
  return NearestClockTrack(layer, vertical, coordinate, low, high);
}

auto FastStaClockWire::pinMetal(FastStaContext& context, FastStaNodeId id) -> const std::vector<ClockWirePinMetal>*
{
  if (context.wrapper == nullptr || id >= context.nodes.size())
    return nullptr;
  if (!context.clock_pin_access_batch.empty()) {
    return context.clock_pin_access_batch[id];
  }
  const auto& node = context.nodes.at(id);
  const auto key = node.name() + '\n' + node.cellMaster() + '\n' + std::to_string(node.location.x_dbu) + ',' + std::to_string(node.location.y_dbu) + ':'
                   + (node.physical_orientation ? std::to_string(static_cast<int>(*node.physical_orientation)) : "placed");
  auto found = context.clock_pin_access_by_key.find(key);
  if (found == context.clock_pin_access_by_key.end()) {
    auto metal = context.wrapper->queryClockPinAccess(node.instName(), node.cellMaster(), node.pinName(), Point<int>(node.location.x_dbu, node.location.y_dbu),
                                                      node.physical_orientation);
    if (!metal)
      return nullptr;
    found = context.clock_pin_access_by_key.emplace(key, std::move(*metal)).first;
  }
  return &found->second;
}

auto FastStaClockWire::pinAccess(FastStaContext& context, const ClockWireTechnology& technology, FastStaNodeId id, const std::set<std::size_t>& used_layers)
    -> std::optional<ClockWireTerminal>
{
  const auto* pin_metal = pinMetal(context, id);
  if (pin_metal == nullptr)
    return std::nullopt;
  const auto& node = context.nodes.at(id);
  std::optional<ClockWireTerminal> best;
  using Rank = std::tuple<bool, std::size_t, int64_t, std::size_t, int, int>;
  std::optional<Rank> rank;
  for (std::size_t layer = 0; layer < technology.layers.size(); ++layer) {
    for (const auto& metal : *pin_metal) {
      if (metal.layer_id != technology.layers[layer].id)
        continue;
      const auto point = pinPoint(technology, technology.layers[layer], metal.rect, node, context.wire_width_um);
      if (!point)
        continue;
      const auto distance
          = std::abs(static_cast<int64_t>(point->point.x_dbu) - node.location.x_dbu) + std::abs(static_cast<int64_t>(point->point.y_dbu) - node.location.y_dbu);
      const Rank candidate{point->off_preferred_track, layerDistance(technology, used_layers, layer), distance, layer, point->point.x_dbu, point->point.y_dbu};
      if (!rank || candidate < *rank) {
        rank = candidate;
        best = ClockWireTerminal{id, layer, point->point};
      }
    }
  }
  return best;
}

auto FastStaClockWire::attachPinAccess(FastStaContext& context, const ClockWireTechnology& technology, std::vector<ClockWireSite>& sites,
                                       std::vector<ClockWireLeg>& wires) -> std::optional<std::string>
{
  const auto routing_sites = sites.size();
  const auto routing_wires = wires.size();
  namespace bg = boost::geometry;
  namespace bgi = boost::geometry::index;
  using GeometryPoint = bg::model::point<int, 2, bg::cs::cartesian>;
  using Box = bg::model::box<GeometryPoint>;
  using Entry = std::pair<Box, std::size_t>;
  bgi::rtree<Entry, bgi::quadratic<16>> index;
  std::map<std::pair<int, int>, std::size_t> site_by_point;
  for (std::size_t i = 0; i < routing_sites; ++i)
    site_by_point.emplace(std::pair{sites[i].point.x_dbu, sites[i].point.y_dbu}, i);
  for (std::size_t i = 0; i < routing_wires; ++i) {
    const auto a = sites[wires[i].from].point, b = sites[wires[i].to].point;
    index.insert(
        {Box{GeometryPoint{std::min(a.x_dbu, b.x_dbu), std::min(a.y_dbu, b.y_dbu)}, GeometryPoint{std::max(a.x_dbu, b.x_dbu), std::max(a.y_dbu, b.y_dbu)}}, i});
  }
  std::vector<std::vector<ClockWireTerminal>> old_terminals(routing_sites);
  for (std::size_t i = 0; i < routing_sites; ++i) {
    old_terminals[i] = std::move(sites[i].terminals);
    sites[i].terminals.clear();
  }
  std::map<std::size_t, std::vector<std::size_t>> cuts;
  for (std::size_t i = 0; i < routing_sites; ++i) {
    for (const auto& terminal : old_terminals[i]) {
      const auto point = terminal.access_point;
      const auto route = sites[i].point;
      const auto key = std::pair{point.x_dbu, point.y_dbu};
      if (const auto found = site_by_point.find(key); found != site_by_point.end()) {
        sites[found->second].terminals.push_back(terminal);
        continue;
      }
      const auto access = sites.size();
      sites.push_back({context.nodes[terminal.node].name() + "@access", point, {terminal.layer}, {terminal}, {}});
      site_by_point.emplace(key, access);
      std::vector<Entry> touching;
      index.query(bgi::intersects(GeometryPoint{point.x_dbu, point.y_dbu}), std::back_inserter(touching));
      if (!touching.empty()) {
        const auto closest = std::ranges::min_element(touching, {}, &Entry::second)->second;
        cuts[closest].push_back(access);
        continue;
      }
      const auto straight = [&](std::size_t a, std::size_t b, bool pin_stub) -> void {
        const auto horizontal = sites[a].point.y_dbu == sites[b].point.y_dbu;
        const auto layer = horizontal ? technology.horizontal_layer : technology.vertical_layer;
        wires.push_back({a, b, layer, pin_stub && layer == terminal.layer, {}, {}});
      };
      if (point.x_dbu == route.x_dbu || point.y_dbu == route.y_dbu) {
        straight(access, i, true);
        continue;
      }
      const auto& h_layer = technology.layers[technology.horizontal_layer];
      const auto& v_layer = technology.layers[technology.vertical_layer];
      const bool horizontal_on_track = nearestTrack(h_layer, false, point.y_dbu, point.y_dbu, point.y_dbu).has_value()
                                       && nearestTrack(v_layer, true, route.x_dbu, route.x_dbu, route.x_dbu).has_value();
      const bool vertical_on_track = nearestTrack(v_layer, true, point.x_dbu, point.x_dbu, point.x_dbu).has_value()
                                     && nearestTrack(h_layer, false, route.y_dbu, route.y_dbu, route.y_dbu).has_value();
      const auto distance = [&](std::size_t layer) -> std::size_t { return layer < terminal.layer ? terminal.layer - layer : layer - terminal.layer; };
      bool horizontal = false;
      if (horizontal_on_track != vertical_on_track) {
        horizontal = horizontal_on_track;
      } else {
        const auto first_layer
            = distance(technology.horizontal_layer) < distance(technology.vertical_layer) ? technology.horizontal_layer : technology.vertical_layer;
        horizontal = technology.layers[first_layer].horizontal;
      }
      const auto bend = sites.size();
      sites.push_back({context.nodes[terminal.node].name() + "@escape",
                       horizontal ? FastStaPoint{route.x_dbu, point.y_dbu} : FastStaPoint{point.x_dbu, route.y_dbu},
                       {},
                       {},
                       {}});
      straight(access, bend, true);
      straight(bend, i, false);
    }
  }
  std::vector<ClockWireLeg> split_wires;
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& wire = wires[i];
    const auto found = cuts.find(i);
    if (found == cuts.end()) {
      split_wires.push_back(wire);
      continue;
    }
    auto points = found->second;
    points.push_back(wire.from);
    points.push_back(wire.to);
    std::ranges::sort(points, [&](auto a, auto b) -> bool {
      return std::pair{sites[a].point.x_dbu, sites[a].point.y_dbu} < std::pair{sites[b].point.x_dbu, sites[b].point.y_dbu};
    });
    for (std::size_t j = 1; j < points.size(); ++j)
      split_wires.push_back({points[j - 1], points[j], wire.layer, wire.fixed_layer, {}, {}});
  }
  wires = std::move(split_wires);
  pruneUnusedLeaves(sites, wires);
  collapseZeroWires(sites, wires);
  return std::nullopt;
}
}  // namespace icts
