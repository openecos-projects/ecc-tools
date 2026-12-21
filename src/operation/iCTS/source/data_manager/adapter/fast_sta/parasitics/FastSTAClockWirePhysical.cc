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
/** @file FastSTAClockWirePhysical.cc
 *  @brief Reject shorts to owned fixed pin metal during clock layer assignment.
 */
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTAClockWire.hh"
#include "Logger.hh"
#include "boost/geometry.hpp"
#include "boost/geometry/index/rtree.hpp"
#include "io/Wrapper.hh"
#include "wire/ClockWireGeometry.hh"

namespace icts {
namespace {
namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
using PhysicalPoint = bg::model::point<int64_t, 2, bg::cs::cartesian>;
using PhysicalBox = bg::model::box<PhysicalPoint>;
template <typename Coordinate>
using PhysicalEntry = std::pair<std::array<Coordinate, 4>, std::uint32_t>;

template <typename Coordinate>
struct DoubledBox
{
  using result_type = PhysicalBox;

  auto operator()(const PhysicalEntry<Coordinate>& entry) const -> PhysicalBox
  {
    const auto& [xmin, ymin, xmax, ymax] = entry.first;
    return {PhysicalPoint{2LL * xmin, 2LL * ymin}, PhysicalPoint{2LL * xmax, 2LL * ymax}};
  }
};

template <typename Coordinate>
using PhysicalTree = bgi::rtree<PhysicalEntry<Coordinate>, bgi::quadratic<16>, DoubledBox<Coordinate>>;
}  // namespace

struct ClockWirePhysicalIndex::Data
{
  std::vector<std::string> unique_nets{{}};
  std::map<int32_t, std::variant<PhysicalTree<int32_t>, PhysicalTree<int64_t>>> by_layer;
};

auto ClockWirePhysicalIndex::create(const std::vector<ClockWireFixedMetal>& metal) -> std::optional<ClockWirePhysicalIndex>
{
  auto data = std::make_shared<Data>();
  std::map<int32_t, std::vector<std::pair<const ClockWireRect*, std::uint32_t>>> layers;
  std::unordered_map<std::string_view, std::uint32_t> net_ids;
  for (const auto& piece : metal) {
    const auto& rect = piece.metal.rect;
    if (piece.metal.layer_id < 0 || rect.xmin >= rect.xmax || rect.ymin >= rect.ymax) {
      return std::nullopt;
    }
    std::uint32_t net_id = 0;
    if (!piece.net_name.empty()) {
      const auto [entry, inserted] = net_ids.try_emplace(piece.net_name, static_cast<std::uint32_t>(data->unique_nets.size()));
      if (inserted) {
        if (data->unique_nets.size() > std::numeric_limits<std::uint32_t>::max()) {
          return std::nullopt;
        }
        data->unique_nets.push_back(piece.net_name);
      }
      net_id = entry->second;
    }
    layers[piece.metal.layer_id].emplace_back(&rect, net_id);
  }
  decltype(net_ids){}.swap(net_ids);
  // Pack original DBUs in leaves. The index still compares doubled 64-bit
  // boxes, including half-DBU queries at the extreme ends of the DBU range.
  for (auto& [layer, shapes] : layers) {
    const auto pack = [&]<typename Coordinate>() -> void {
      std::vector<PhysicalEntry<Coordinate>> entries;
      entries.reserve(shapes.size());
      for (const auto& [rect, net_id] : shapes) {
        entries.emplace_back(std::array{static_cast<Coordinate>(rect->xmin), static_cast<Coordinate>(rect->ymin), static_cast<Coordinate>(rect->xmax),
                                        static_cast<Coordinate>(rect->ymax)},
                             net_id);
      }
      data->by_layer.try_emplace(layer, std::in_place_type<PhysicalTree<Coordinate>>, entries.begin(), entries.end());
    };
    const bool compact = std::ranges::all_of(shapes, [](const auto& shape) -> bool {
      const auto& rect = *shape.first;
      return std::in_range<int32_t>(rect.xmin) && std::in_range<int32_t>(rect.xmax) && std::in_range<int32_t>(rect.ymin) && std::in_range<int32_t>(rect.ymax);
    });
    if (compact) {
      pack.template operator()<int32_t>();
    } else {
      pack.template operator()<int64_t>();
    }
    std::remove_reference_t<decltype(shapes)>{}.swap(shapes);
  }
  return ClockWirePhysicalIndex{std::move(data)};
}

auto ClockWirePhysicalIndex::overlaps(int32_t layer_id, const ClockWireRect& r, const std::string& net_name) const -> bool
{
  const auto found = _data->by_layer.find(layer_id);
  if (found == _data->by_layer.end()) {
    return false;
  }
  const PhysicalBox box{PhysicalPoint{r.xmin, r.ymin}, PhysicalPoint{r.xmax, r.ymax}};
  // Closed intersection also rejects touching conductors on different nets.
  const auto query = bgi::intersects(box) && bgi::satisfies([&](const auto& entry) -> bool { return _data->unique_nets[entry.second] != net_name; });
  return std::visit([&](const auto& tree) -> bool { return tree.qbegin(query) != tree.qend(); }, found->second);
}

auto ClockWirePhysicalIndex::parallelBlockages(int32_t layer_id, bool vertical, int64_t low, int64_t high, const ClockWireRect& enclosure,
                                               const std::string& net_name) const -> std::vector<std::pair<int64_t, int64_t>>
{
  const auto found = _data->by_layer.find(layer_id);
  if (found == _data->by_layer.end()) {
    return {};
  }
  return std::visit(
      [&](const auto& tree) -> std::vector<std::pair<int64_t, int64_t>> {
        auto slab = tree.bounds();
        if (vertical) {
          bg::set<bg::min_corner, 1>(slab, low + enclosure.ymin);
          bg::set<bg::max_corner, 1>(slab, high + enclosure.ymax);
        } else {
          bg::set<bg::min_corner, 0>(slab, low + enclosure.xmin);
          bg::set<bg::max_corner, 0>(slab, high + enclosure.xmax);
        }
        std::vector<std::pair<int64_t, int64_t>> result;
        const auto query = bgi::intersects(slab) && bgi::satisfies([&](const auto& entry) -> bool { return _data->unique_nets[entry.second] != net_name; });
        const auto box_of = tree.indexable_get();
        for (auto it = tree.qbegin(query); it != tree.qend(); ++it) {
          const auto box = box_of(*it);
          result.emplace_back((vertical ? bg::get<bg::min_corner, 0>(box) : bg::get<bg::min_corner, 1>(box)) - (vertical ? enclosure.xmax : enclosure.ymax),
                              (vertical ? bg::get<bg::max_corner, 0>(box) : bg::get<bg::max_corner, 1>(box)) - (vertical ? enclosure.xmin : enclosure.ymin));
        }
        return result;
      },
      found->second);
}

auto ClockWirePhysicalIndex::parallelBlockages(int32_t layer_id, bool vertical, int64_t low, int64_t high, int64_t longitudinal_margin,
                                               int64_t transverse_margin, const std::string& net_name) const -> std::vector<std::pair<int64_t, int64_t>>
{
  const auto x = vertical ? transverse_margin : longitudinal_margin;
  const auto y = vertical ? longitudinal_margin : transverse_margin;
  return parallelBlockages(layer_id, vertical, low, high, {-x, -y, x, y}, net_name);
}

namespace {
auto wireRectangle(FastStaPoint a, FastStaPoint b, int64_t width) -> ClockWireRect
{
  return {2LL * std::min(a.x_dbu, b.x_dbu) - width, 2LL * std::min(a.y_dbu, b.y_dbu) - width, 2LL * std::max(a.x_dbu, b.x_dbu) + width,
          2LL * std::max(a.y_dbu, b.y_dbu) + width};
}

auto placedEnclosure(FastStaPoint point, const ClockWireRect& r) -> ClockWireRect
{
  return {2LL * (point.x_dbu + r.xmin), 2LL * (point.y_dbu + r.ymin), 2LL * (point.x_dbu + r.xmax), 2LL * (point.y_dbu + r.ymax)};
}

auto freeTracks(const ClockWireLayer& metal, bool vertical, int64_t coordinate, std::vector<std::pair<int64_t, int64_t>> intervals) -> std::vector<int64_t>
{
  std::ranges::sort(intervals);
  std::optional<int64_t> before, after;
  const auto gap = [&](int64_t first, int64_t last) -> void {
    first = std::max<int64_t>(first, 2LL * std::numeric_limits<int>::min());
    last = std::min<int64_t>(last, 2LL * std::numeric_limits<int>::max());
    if (first > last)
      return;
    const auto ceil_half = first / 2 + static_cast<int64_t>(first % 2 > 0);
    const auto floor_half = last / 2 - static_cast<int64_t>(last % 2 < 0);
    if (const auto point = FastStaClockWire::nearestTrack(metal, vertical, coordinate, ceil_half, std::min(floor_half, coordinate - 1));
        point && (!before || *point > *before))
      before = point;
    if (const auto point = FastStaClockWire::nearestTrack(metal, vertical, coordinate, std::max(ceil_half, coordinate + 1), floor_half);
        point && (!after || *point < *after))
      after = point;
  };
  int64_t cursor = 2LL * std::numeric_limits<int>::min();
  for (const auto& [first, last] : intervals) {
    if (cursor < first)
      gap(cursor, first - 1);
    cursor = std::max(cursor, last + 1);
  }
  gap(cursor, 2LL * std::numeric_limits<int>::max());
  std::vector<int64_t> candidates;
  for (const auto point : {before, after}) {
    if (point)
      candidates.push_back(*point);
  }
  std::ranges::sort(candidates,
                    [coordinate](auto x, auto y) -> bool { return std::pair{std::abs(x - coordinate), x} < std::pair{std::abs(y - coordinate), y}; });
  return candidates;
}

auto hasFreeTrackInRange(const ClockWireLayer& metal, bool vertical, int64_t low_coord, int64_t high_coord, std::vector<std::pair<int64_t, int64_t>> intervals)
    -> bool
{
  if (low_coord > high_coord)
    return false;
  std::ranges::sort(intervals);
  const auto check_gap = [&](int64_t first, int64_t last) -> bool {
    first = std::max<int64_t>(first, 2LL * low_coord);
    last = std::min<int64_t>(last, 2LL * high_coord);
    if (first > last)
      return false;
    const auto ceil_half = first / 2 + static_cast<int64_t>(first % 2 > 0);
    const auto floor_half = last / 2 - static_cast<int64_t>(last % 2 < 0);
    return ceil_half <= floor_half && FastStaClockWire::nearestTrack(metal, vertical, ceil_half, ceil_half, floor_half).has_value();
  };
  int64_t cursor = 2LL * low_coord;
  for (const auto& [first, last] : intervals) {
    if (cursor < first && check_gap(cursor, first - 1))
      return true;
    cursor = std::max(cursor, last + 1);
    if (cursor > 2LL * high_coord)
      return false;
  }
  return check_gap(cursor, 2LL * high_coord);
}

template <typename Blocked>
auto parallelDetour(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const ClockWirePhysicalIndex* active_clock,
                    const std::string& net_name, std::size_t layer, FastStaPoint a, FastStaPoint b, int64_t width, const Blocked& blocked)
    -> std::optional<std::vector<FastStaPoint>>
{
  if (blocked(layer, wireRectangle(a, a, width)) || blocked(layer, wireRectangle(b, b, width)))
    return std::nullopt;
  const bool vertical = a.x_dbu == b.x_dbu;
  const auto low = 2LL * std::min(vertical ? a.y_dbu : a.x_dbu, vertical ? b.y_dbu : b.x_dbu);
  const auto high = 2LL * std::max(vertical ? a.y_dbu : a.x_dbu, vertical ? b.y_dbu : b.x_dbu);
  const auto& metal = technology.layers[layer];
  auto intervals = fixed.parallelBlockages(metal.id, vertical, low, high, width, width, net_name);
  if (active_clock != nullptr) {
    auto active = active_clock->parallelBlockages(metal.id, vertical, low, high, width, width, net_name);
    intervals.insert(intervals.end(), active.begin(), active.end());
  }
  const int64_t coordinate = vertical ? a.x_dbu : a.y_dbu;
  const auto candidates = freeTracks(metal, vertical, coordinate, std::move(intervals));
  const auto jog_budget = FastStaClockWire::stackResistance(technology, std::min(technology.horizontal_layer, technology.vertical_layer),
                                                            std::max(technology.horizontal_layer, technology.vertical_layer));
  if (!std::isfinite(jog_budget))
    return std::nullopt;
  // Within this family of three-leg paths, only the closest free parallel
  // track on either side is needed. A farther track contains both end stubs
  // of the closer one and cannot repair a blocked end stub. Trunk clearance
  // follows from the complete projected interval union above.
  for (const auto point : candidates) {
    const auto shifted_a = vertical ? FastStaPoint{static_cast<int>(point), a.y_dbu} : FastStaPoint{a.x_dbu, static_cast<int>(point)};
    const auto shifted_b = vertical ? FastStaPoint{static_cast<int>(point), b.y_dbu} : FastStaPoint{b.x_dbu, static_cast<int>(point)};
    std::vector<FastStaPoint> path{a, shifted_a, shifted_b, b};
    bool clear = true;
    for (std::size_t i = 1; clear && i < path.size(); ++i) {
      clear = !blocked(layer, wireRectangle(path[i - 1], path[i], width));
      const auto p = path[i - 1], q = path[i];
      if ((p.y_dbu == q.y_dbu) != metal.horizontal) {
        const auto length = std::abs(static_cast<int64_t>(p.x_dbu) - q.x_dbu) + std::abs(static_cast<int64_t>(p.y_dbu) - q.y_dbu);
        const auto resistance = metal.sheet_resistance_ohm * static_cast<double>(length) / static_cast<double>(width);
        clear = clear && resistance <= jog_budget;
      }
    }
    if (clear)
      return path;
  }
  return std::nullopt;
}

auto normalizeStraightSites(std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires) -> bool
{
  if (sites.empty())
    return false;
  for (const auto& wire : wires) {
    if (wire.from >= sites.size() || wire.to >= sites.size())
      return false;
  }
  if (wires.size() >= sites.size()) {
    // Obstacle-routed branches and merged trunks can re-meet at shared
    // corners or parallel legs after node deduplication. Reduce cyclic or
    // parallel geometry to a deterministic minimum spanning tree and peel
    // dead virtual corners before straight-site normalization.
    std::erase_if(wires, [](const ClockWireLeg& wire) -> bool { return wire.from == wire.to; });
    std::map<std::pair<std::size_t, std::size_t>, ClockWireLeg> unique_edges;
    for (const auto& wire : wires) {
      const auto ends = std::minmax(wire.from, wire.to);
      auto [it, inserted] = unique_edges.emplace(ends, wire);
      if (!inserted && std::pair{!wire.fixed_layer, wire.layer} < std::pair{!it->second.fixed_layer, it->second.layer}) {
        it->second = wire;
      }
    }
    wires.clear();
    wires.reserve(unique_edges.size());
    for (auto& [ends, wire] : unique_edges) {
      (void) ends;
      wires.push_back(std::move(wire));
    }
    if (wires.size() + 1 < sites.size())
      return false;
    const bool had_cycle = wires.size() >= sites.size();
    const auto point_key = [&](std::size_t site_id) -> std::pair<int, int> { return {sites[site_id].point.x_dbu, sites[site_id].point.y_dbu}; };
    const auto manhattan_dbu = [](const FastStaPoint& a, const FastStaPoint& b) -> int64_t {
      return std::abs(static_cast<int64_t>(a.x_dbu) - b.x_dbu) + std::abs(static_cast<int64_t>(a.y_dbu) - b.y_dbu);
    };
    if (had_cycle) {
      std::ranges::sort(wires, [&](const ClockWireLeg& lhs, const ClockWireLeg& rhs) -> bool {
        const auto lhs_a = point_key(lhs.from);
        const auto lhs_b = point_key(lhs.to);
        const auto rhs_a = point_key(rhs.from);
        const auto rhs_b = point_key(rhs.to);
        return std::tuple{!lhs.fixed_layer, manhattan_dbu(sites[lhs.from].point, sites[lhs.to].point), std::min(lhs_a, lhs_b), std::max(lhs_a, lhs_b),
                          lhs.layer}
               < std::tuple{!rhs.fixed_layer, manhattan_dbu(sites[rhs.from].point, sites[rhs.to].point), std::min(rhs_a, rhs_b), std::max(rhs_a, rhs_b),
                            rhs.layer};
      });
    }
    std::vector<std::size_t> parents(sites.size());
    std::iota(parents.begin(), parents.end(), 0U);
    const auto find_root = [&](std::size_t v) -> std::size_t {
      while (parents[v] != v) {
        parents[v] = parents[parents[v]];
        v = parents[v];
      }
      return v;
    };
    std::vector<ClockWireLeg> tree;
    tree.reserve(sites.size() - 1U);
    for (const auto& wire : wires) {
      const auto a = find_root(wire.from);
      const auto b = find_root(wire.to);
      if (a != b) {
        parents[b] = a;
        tree.push_back(wire);
      }
    }
    if (tree.size() + 1 != sites.size())
      return false;
    if (had_cycle) {
      wires = std::move(tree);
      std::vector<std::vector<std::size_t>> tree_adj(sites.size());
      for (std::size_t i = 0; i < wires.size(); ++i) {
        tree_adj[wires[i].from].push_back(i);
        tree_adj[wires[i].to].push_back(i);
      }
      std::vector<std::size_t> degree(sites.size());
      std::vector<std::size_t> leaf_queue;
      for (std::size_t i = 0; i < sites.size(); ++i) {
        degree[i] = tree_adj[i].size();
        if (degree[i] <= 1U && sites[i].terminals.empty())
          leaf_queue.push_back(i);
      }
      std::vector<bool> peeled_site(sites.size(), false);
      std::vector<bool> peeled_wire(wires.size(), false);
      std::size_t remaining_sites = sites.size();
      while (!leaf_queue.empty() && remaining_sites > 1U) {
        const auto v = leaf_queue.back();
        leaf_queue.pop_back();
        if (peeled_site[v] || degree[v] > 1U || !sites[v].terminals.empty())
          continue;
        peeled_site[v] = true;
        --remaining_sites;
        for (const auto edge_id : tree_adj[v]) {
          if (peeled_wire[edge_id])
            continue;
          peeled_wire[edge_id] = true;
          const auto other = wires[edge_id].from == v ? wires[edge_id].to : wires[edge_id].from;
          if (!peeled_site[other] && --degree[other] <= 1U && sites[other].terminals.empty())
            leaf_queue.push_back(other);
        }
      }
      if (remaining_sites < sites.size()) {
        std::vector<std::size_t> site_remap(sites.size());
        std::vector<ClockWireSite> kept_sites;
        kept_sites.reserve(remaining_sites);
        for (std::size_t i = 0; i < sites.size(); ++i) {
          if (!peeled_site[i]) {
            site_remap[i] = kept_sites.size();
            kept_sites.push_back(std::move(sites[i]));
          }
        }
        std::vector<ClockWireLeg> kept_wires;
        kept_wires.reserve(wires.size());
        for (std::size_t i = 0; i < wires.size(); ++i) {
          if (!peeled_wire[i]) {
            auto wire = wires[i];
            wire.from = site_remap[wire.from];
            wire.to = site_remap[wire.to];
            kept_wires.push_back(std::move(wire));
          }
        }
        sites = std::move(kept_sites);
        wires = std::move(kept_wires);
      }
    }
  }
  if (sites.empty() || wires.size() + 1 != sites.size())
    return false;
  std::vector<std::set<std::size_t>> adjacent(sites.size());
  for (std::size_t i = 0; i < wires.size(); ++i) {
    adjacent[wires[i].from].insert(i);
    adjacent[wires[i].to].insert(i);
  }
  std::vector<bool> keep_wire(wires.size(), true), keep_site(sites.size(), true);
  std::vector<std::size_t> pending(sites.size());
  std::iota(pending.begin(), pending.end(), 0U);
  while (!pending.empty()) {
    const auto site = pending.back();
    pending.pop_back();
    if (!keep_site[site] || !sites[site].terminals.empty() || adjacent[site].size() != 2)
      continue;
    const auto first = *adjacent[site].begin(), second = *adjacent[site].rbegin();
    const auto a = wires[first].from == site ? wires[first].to : wires[first].from;
    const auto b = wires[second].from == site ? wires[second].to : wires[second].from;
    const auto p = sites[a].point, q = sites[b].point, middle = sites[site].point;
    const bool collinear = (p.x_dbu == middle.x_dbu && middle.x_dbu == q.x_dbu) || (p.y_dbu == middle.y_dbu && middle.y_dbu == q.y_dbu);
    if (!collinear)
      continue;
    if (wires[first].layer != wires[second].layer)
      continue;
    auto merged = ClockWireLeg{a, b, wires[first].layer, wires[first].fixed_layer && wires[second].fixed_layer, {}, {}};
    keep_site[site] = keep_wire[first] = keep_wire[second] = false;
    adjacent[a].erase(first);
    adjacent[a].erase(second);
    adjacent[b].erase(first);
    adjacent[b].erase(second);
    adjacent[a].insert(wires.size());
    adjacent[b].insert(wires.size());
    wires.push_back(std::move(merged));
    keep_wire.push_back(true);
    pending.push_back(a);
    pending.push_back(b);
  }
  std::vector<std::size_t> ids(sites.size());
  std::vector<ClockWireSite> compact_sites;
  std::vector<ClockWireLeg> compact_wires;
  for (std::size_t i = 0; i < sites.size(); ++i) {
    if (keep_site[i]) {
      ids[i] = compact_sites.size();
      compact_sites.push_back(std::move(sites[i]));
    }
  }
  for (std::size_t i = 0; i < wires.size(); ++i) {
    if (keep_wire[i]) {
      auto wire = wires[i];
      wire.from = ids[wire.from];
      wire.to = ids[wire.to];
      compact_wires.push_back(std::move(wire));
    }
  }
  sites = std::move(compact_sites);
  wires = std::move(compact_wires);
  return true;
}

auto legalizeVirtualSites(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const ClockWirePhysicalIndex* active_clock,
                          const std::string& net_name, const std::vector<int64_t>& widths, std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires)
    -> bool
{
  if (!normalizeStraightSites(sites, wires))
    return false;
  std::map<std::size_t, std::pair<int64_t, int64_t>> margins;
  for (const auto layer : {technology.horizontal_layer, technology.vertical_layer})
    margins[layer] = {widths[layer], widths[layer]};
  const auto low_layer = std::min(technology.horizontal_layer, technology.vertical_layer);
  const auto high_layer = std::max(technology.horizontal_layer, technology.vertical_layer);
  for (auto via = low_layer; via < high_layer; ++via) {
    if (via >= technology.vias.size() || !technology.vias[via].has_value())
      continue;
    for (const auto& [layer, metal] : {std::pair{via, &technology.vias[via]->bottom_metal}, std::pair{via + 1, &technology.vias[via]->top_metal}}) {
      for (const auto& r : *metal) {
        auto& margin = margins[layer];
        margin.first = std::max({margin.first, 2 * std::abs(r.xmin), 2 * std::abs(r.xmax)});
        margin.second = std::max({margin.second, 2 * std::abs(r.ymin), 2 * std::abs(r.ymax)});
      }
    }
  }
  std::vector<std::vector<std::size_t>> adjacent(sites.size());
  std::vector<bool> upper_end(sites.size());
  std::set<std::pair<int, int>> occupied;
  std::vector<FastStaPoint> points;
  for (const auto& site : sites) {
    occupied.emplace(site.point.x_dbu, site.point.y_dbu);
    points.push_back(site.point);
  }
  for (const auto& wire : wires) {
    adjacent[wire.from].push_back(wire.to);
    adjacent[wire.to].push_back(wire.from);
    if (wire.fixed_layer && wire.layer != technology.horizontal_layer && wire.layer != technology.vertical_layer)
      upper_end[wire.from] = upper_end[wire.to] = true;
  }
  const auto leg_off_track = [&](FastStaPoint p, FastStaPoint q, bool p_terminal, bool q_terminal) -> std::pair<std::size_t, std::size_t> {
    if (p.x_dbu == q.x_dbu && p.y_dbu == q.y_dbu)
      return {0U, 0U};
    const bool vertical = p.x_dbu == q.x_dbu;
    const auto& layer = technology.layers[vertical ? technology.vertical_layer : technology.horizontal_layer];
    const auto coordinate = vertical ? p.x_dbu : p.y_dbu;
    if (FastStaClockWire::nearestTrack(layer, vertical, coordinate, coordinate, coordinate).has_value())
      return {0U, 0U};
    return {p_terminal || q_terminal ? 0U : 1U, 1U};
  };
  for (std::size_t i = 0; i < sites.size(); ++i) {
    if (!sites[i].terminals.empty() || upper_end[i])
      continue;  // Physical terminals cannot be moved outside their pin metal.
    const auto point = sites[i].point;
    bool blocked = false;
    for (const auto& [layer, margin] : margins) {
      const ClockWireRect box{2LL * point.x_dbu - margin.first, 2LL * point.y_dbu - margin.second, 2LL * point.x_dbu + margin.first,
                              2LL * point.y_dbu + margin.second};
      blocked |= fixed.overlaps(technology.layers[layer].id, box, net_name)
                 || (active_clock != nullptr && active_clock->overlaps(technology.layers[layer].id, box, net_name));
    }
    if (!blocked)
      continue;
    using Rank = std::tuple<std::size_t, std::size_t, int64_t, int64_t, int, int>;
    std::optional<Rank> best;
    for (const bool shift_x : {true, false}) {
      std::vector<std::pair<int64_t, int64_t>> intervals;
      const auto along = 2LL * (shift_x ? point.y_dbu : point.x_dbu);
      for (const auto& [layer, margin] : margins) {
        const auto append = [&](const ClockWirePhysicalIndex& index) -> void {
          auto blocked_intervals = index.parallelBlockages(technology.layers[layer].id, shift_x, along, along, shift_x ? margin.second : margin.first,
                                                           shift_x ? margin.first : margin.second, net_name);
          intervals.insert(intervals.end(), blocked_intervals.begin(), blocked_intervals.end());
        };
        append(fixed);
        if (active_clock != nullptr)
          append(*active_clock);
      }
      const auto& grid = technology.layers[shift_x ? technology.vertical_layer : technology.horizontal_layer];
      for (const auto coordinate : freeTracks(grid, shift_x, shift_x ? point.x_dbu : point.y_dbu, std::move(intervals))) {
        const FastStaPoint candidate
            = shift_x ? FastStaPoint{static_cast<int>(coordinate), point.y_dbu} : FastStaPoint{point.x_dbu, static_cast<int>(coordinate)};
        if (occupied.contains({candidate.x_dbu, candidate.y_dbu}))
          continue;  // Retain the coarse tree's vertex identities/topology.
        int64_t length = 0;
        std::size_t blocked_legs = 0;
        std::size_t off_track_legs = 0;
        for (const auto neighbor : adjacent[i]) {
          const auto p = sites[neighbor].point;
          const bool neighbor_terminal = !sites[neighbor].terminals.empty();
          length += std::abs(static_cast<int64_t>(p.x_dbu) - candidate.x_dbu) + std::abs(static_cast<int64_t>(p.y_dbu) - candidate.y_dbu);
          const bool horizontal = point.y_dbu == p.y_dbu;
          const auto bend = horizontal ? FastStaPoint{p.x_dbu, candidate.y_dbu} : FastStaPoint{candidate.x_dbu, p.y_dbu};
          bool conflict = false;
          for (const auto layer : {technology.horizontal_layer, technology.vertical_layer}) {
            for (const auto& [a, b] : {std::pair{candidate, bend}, std::pair{bend, p}}) {
              if (a.x_dbu == b.x_dbu && a.y_dbu == b.y_dbu)
                continue;
              const auto box = wireRectangle(a, b, widths[layer]);
              conflict |= fixed.overlaps(technology.layers[layer].id, box, net_name)
                          || (active_clock != nullptr && active_clock->overlaps(technology.layers[layer].id, box, net_name));
            }
          }
          blocked_legs += conflict ? 1 : 0;
          const bool bend_is_p = bend.x_dbu == p.x_dbu && bend.y_dbu == p.y_dbu;
          off_track_legs
              += leg_off_track(candidate, bend, false, bend_is_p && neighbor_terminal).second + leg_off_track(bend, p, false, neighbor_terminal).second;
        }
        // Prefer a clear reconnection of the coarse branches before comparing
        // off-track pin stubs and added Manhattan length. Moving only the
        // junction while retaining a blocked straight branch would merely move
        // the artificial via cost.
        const Rank rank{blocked_legs, off_track_legs, length, std::abs(coordinate - (shift_x ? point.x_dbu : point.y_dbu)), candidate.x_dbu, candidate.y_dbu};
        if (!best || rank < *best) {
          best = rank;
          points[i] = candidate;
        }
      }
    }
    if (best) {
      occupied.erase({point.x_dbu, point.y_dbu});
      occupied.emplace(points[i].x_dbu, points[i].y_dbu);
    }
  }
  std::vector<ClockWireLeg> expanded;
  for (const auto& wire : wires) {
    const auto a = points[wire.from], b = points[wire.to];
    if (a.x_dbu == b.x_dbu || a.y_dbu == b.y_dbu) {
      auto layer = wire.layer;
      if (!wire.fixed_layer)
        layer = a.y_dbu == b.y_dbu ? technology.horizontal_layer : technology.vertical_layer;
      expanded.push_back({wire.from, wire.to, layer, wire.fixed_layer && layer == wire.layer, {}, {}});
      continue;
    }
    const auto append_bent = [&](std::size_t from, std::size_t to, FastStaPoint p, FastStaPoint q) -> void {
      const auto preferred = p.y_dbu == q.y_dbu ? technology.horizontal_layer : technology.vertical_layer;
      const bool keep_fixed
          = wire.fixed_layer && ((wire.layer != technology.horizontal_layer && wire.layer != technology.vertical_layer) || wire.layer == preferred);
      expanded.push_back({from, to, keep_fixed ? wire.layer : preferred, keep_fixed, {}, {}});
    };
    const auto old_a = sites[wire.from].point, old_b = sites[wire.to].point;
    const bool from_moved = a.x_dbu != old_a.x_dbu || a.y_dbu != old_a.y_dbu;
    const bool to_moved = b.x_dbu != old_b.x_dbu || b.y_dbu != old_b.y_dbu;
    const bool original_horizontal = old_a.y_dbu == old_b.y_dbu;
    const bool first_horizontal = to_moved && !from_moved ? !original_horizontal : original_horizontal;
    const bool from_terminal = !sites[wire.from].terminals.empty();
    const bool to_terminal = !sites[wire.to].terminals.empty();
    // Moving a virtual junction creates a new elbow. Its via landing and track
    // alignment must be checked too: prefer elbows with both legs clear and on
    // track, falling back to an off-track pin-access escape stub only when the
    // on-track elbow is obstructed.
    const auto conflict = [&](FastStaPoint bend) -> std::tuple<std::size_t, std::size_t, std::size_t, std::size_t> {
      std::size_t blocked_landings = 0, blocked_legs = 0;
      for (const auto& [layer, margin] : margins) {
        const ClockWireRect box{2LL * bend.x_dbu - margin.first, 2LL * bend.y_dbu - margin.second, 2LL * bend.x_dbu + margin.first,
                                2LL * bend.y_dbu + margin.second};
        blocked_landings += fixed.overlaps(technology.layers[layer].id, box, net_name)
                                    || (active_clock != nullptr && active_clock->overlaps(technology.layers[layer].id, box, net_name))
                                ? 1U
                                : 0U;
      }
      for (const auto& [p, q] : {std::pair{a, bend}, std::pair{bend, b}}) {
        const auto layer = p.y_dbu == q.y_dbu ? technology.horizontal_layer : technology.vertical_layer;
        const auto box = wireRectangle(p, q, widths[layer]);
        blocked_legs += fixed.overlaps(technology.layers[layer].id, box, net_name)
                                || (active_clock != nullptr && active_clock->overlaps(technology.layers[layer].id, box, net_name))
                            ? 1U
                            : 0U;
      }
      const auto first_track = leg_off_track(a, bend, from_terminal, false);
      const auto second_track = leg_off_track(bend, b, false, to_terminal);
      return {first_track.first + second_track.first, blocked_landings, blocked_legs, first_track.second + second_track.second};
    };
    auto bend = first_horizontal ? FastStaPoint{b.x_dbu, a.y_dbu} : FastStaPoint{a.x_dbu, b.y_dbu};
    const auto alternate = first_horizontal ? FastStaPoint{a.x_dbu, b.y_dbu} : FastStaPoint{b.x_dbu, a.y_dbu};
    if (conflict(alternate) < conflict(bend))
      bend = alternate;
    const auto id = sites.size();
    sites.push_back({sites[wire.from].name + "@junction" + std::to_string(id), bend, {}, {}, {}});
    append_bent(wire.from, id, a, bend);
    append_bent(id, wire.to, bend, b);
  }
  for (std::size_t i = 0; i < points.size(); ++i)
    sites[i].point = points[i];
  wires = std::move(expanded);
  return true;
}

struct PhysicalPinKey
{
  FastStaNodeId node;
  std::string name;
  std::string net_name;
  std::string inst_name;
  bool editable_clock_cell;
};
}  // namespace

struct FastStaClockWirePhysicalEnvironment
{
  std::shared_ptr<const ClockWirePhysicalIndex> fixed;
  std::shared_ptr<const ClockWirePhysicalIndex> active_clock;
  std::unordered_set<std::string> movable_instances;
  std::unordered_set<std::string> hard_instances;
  struct Terminal
  {
    std::string name;
    std::string master;
    FastStaPoint location;
    std::optional<CellOrientation> orientation;
    auto operator==(const Terminal&) const -> bool = default;
  };
  std::unordered_map<std::string, std::vector<Terminal>> terminals_by_net;
};

namespace {
struct WireClearance
{
  std::map<std::size_t, std::pair<int64_t, int64_t>> margins;
  double via_resistance = 0;
};

auto wireClearance(const ClockWireTechnology& technology, std::optional<double> wire_width_um) -> std::optional<WireClearance>
{
  WireClearance result;
  for (const auto layer : {technology.horizontal_layer, technology.vertical_layer}) {
    const auto width = wire_width_um ? std::llround(*wire_width_um * technology.dbu_per_um) : technology.layers[layer].width_dbu;
    result.margins[layer] = {width, width};
  }
  for (auto via = std::min(technology.horizontal_layer, technology.vertical_layer); via < std::max(technology.horizontal_layer, technology.vertical_layer);
       ++via) {
    if (via >= technology.vias.size())
      return std::nullopt;
    const auto& connection = technology.vias.at(via);
    if (!connection.has_value())
      return std::nullopt;
    const auto& stack = connection.value();
    result.via_resistance += stack.resistance_ohm;
    for (const auto& [layer, metal] : {std::pair{via, &stack.bottom_metal}, std::pair{via + 1, &stack.top_metal}})
      for (const auto& rect : *metal) {
        auto& margin = result.margins[layer];
        margin.first = std::max({margin.first, 2 * std::abs(rect.xmin), 2 * std::abs(rect.xmax)});
        margin.second = std::max({margin.second, 2 * std::abs(rect.ymin), 2 * std::abs(rect.ymax)});
      }
  }
  return std::isfinite(result.via_resistance) && result.via_resistance >= 0 ? std::optional{std::move(result)} : std::nullopt;
}

// A geometry candidate can be clear on its preferred centerline while its
// incident layer/via DP still has no finite assignment.  This happens most
// often at a virtual junction next to a fixed pin or a via enclosure.  Move
// only that virtual site to the nearest physically available track and rerun
// the complete constraint/assignment gate.  The helper is used only after the
// normal assignment and detour families fail, so it does not add work to the
// common successful path and never publishes an unchecked geometry.
auto repairVirtualAssignment(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const ClockWirePhysicalIndex* active_clock,
                             const std::string& net_name, std::optional<double> wire_width_um, std::vector<ClockWireSite>& sites,
                             std::vector<ClockWireLeg>& wires) -> bool
{
  const auto clearance = wireClearance(technology, wire_width_um);
  if (!clearance)
    return false;

  std::vector<std::vector<std::size_t>> adjacent(sites.size());
  for (std::size_t wire_id = 0; wire_id < wires.size(); ++wire_id) {
    const auto& wire = wires[wire_id];
    if (wire.from >= sites.size() || wire.to >= sites.size())
      return false;
    adjacent[wire.from].push_back(wire_id);
    adjacent[wire.to].push_back(wire_id);
  }

  std::set<std::pair<int, int>> occupied;
  for (const auto& site : sites)
    occupied.emplace(site.point.x_dbu, site.point.y_dbu);

  const auto blocked_landing = [&](const FastStaPoint point) -> bool {
    for (const auto& [layer, margin] : clearance->margins) {
      const ClockWireRect box{2LL * point.x_dbu - margin.first, 2LL * point.y_dbu - margin.second, 2LL * point.x_dbu + margin.first,
                              2LL * point.y_dbu + margin.second};
      if (fixed.overlaps(technology.layers[layer].id, box, net_name)
          || (active_clock != nullptr && active_clock->overlaps(technology.layers[layer].id, box, net_name)))
        return true;
    }
    return false;
  };

  for (std::size_t site_id = 0; site_id < sites.size(); ++site_id) {
    const auto& site = sites[site_id];
    if (!site.terminals.empty())
      continue;

    bool assignment_constrained = !site.blocked_vias.empty();
    for (const auto wire_id : adjacent[site_id])
      assignment_constrained = assignment_constrained || !wires[wire_id].blocked_layers.empty();
    if (!assignment_constrained)
      continue;

    const auto original = site.point;
    for (const bool shift_x : {true, false}) {
      std::vector<std::pair<int64_t, int64_t>> intervals;
      const auto along = 2LL * (shift_x ? original.y_dbu : original.x_dbu);
      for (const auto& [layer, margin] : clearance->margins) {
        const auto append = [&](const ClockWirePhysicalIndex& index) -> void {
          auto blocked = index.parallelBlockages(technology.layers[layer].id, shift_x, along, along, shift_x ? margin.second : margin.first,
                                                 shift_x ? margin.first : margin.second, net_name);
          intervals.insert(intervals.end(), blocked.begin(), blocked.end());
        };
        append(fixed);
        if (active_clock != nullptr)
          append(*active_clock);
      }
      const auto& grid = technology.layers[shift_x ? technology.vertical_layer : technology.horizontal_layer];
      for (const auto coordinate : freeTracks(grid, shift_x, shift_x ? original.x_dbu : original.y_dbu, std::move(intervals))) {
        const FastStaPoint candidate
            = shift_x ? FastStaPoint{static_cast<int>(coordinate), original.y_dbu} : FastStaPoint{original.x_dbu, static_cast<int>(coordinate)};
        if (occupied.contains({candidate.x_dbu, candidate.y_dbu}) || blocked_landing(candidate))
          continue;

        auto alternative_sites = sites;
        auto alternative_wires = wires;
        alternative_sites[site_id].point = candidate;
        if (FastStaClockWire::constrainPhysicalMetal(technology, fixed, net_name, alternative_sites, alternative_wires, wire_width_um, active_clock))
          continue;
        if (FastStaClockWire::assignLayers(technology, alternative_sites, alternative_wires, wire_width_um))
          continue;
        sites = std::move(alternative_sites);
        wires = std::move(alternative_wires);
        return true;
      }
    }
  }
  return false;
}

auto addPreferredDetours(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const ClockWirePhysicalIndex* active_clock,
                         const std::string& net_name, std::optional<double> wire_width_um, bool reverse_choices, std::vector<ClockWireSite>& sites,
                         std::vector<ClockWireLeg>& wires) -> bool
{
  const auto clearance = wireClearance(technology, wire_width_um);
  if (!clearance)
    return false;
  bool changed = false;
  std::vector<ClockWireLeg> expanded;
  for (const auto& wire : wires) {
    const auto a = sites[wire.from].point, b = sites[wire.to].point;
    const bool vertical = a.x_dbu == b.x_dbu;
    const auto main_layer = vertical ? technology.vertical_layer : technology.horizontal_layer;
    const auto side_layer = vertical ? technology.horizontal_layer : technology.vertical_layer;
    if (wire.fixed_layer || (!vertical && a.y_dbu != b.y_dbu) || !wire.blocked_layers.contains(main_layer) || main_layer == side_layer) {
      expanded.push_back(wire);
      continue;
    }
    const auto& metal = technology.layers[main_layer];
    const auto [margin_x, margin_y] = clearance->margins.at(main_layer);
    const auto low = 2LL * std::min(vertical ? a.y_dbu : a.x_dbu, vertical ? b.y_dbu : b.x_dbu);
    const auto high = 2LL * std::max(vertical ? a.y_dbu : a.x_dbu, vertical ? b.y_dbu : b.x_dbu);
    auto intervals = fixed.parallelBlockages(metal.id, vertical, low, high, vertical ? margin_y : margin_x, vertical ? margin_x : margin_y, net_name);
    if (active_clock != nullptr) {
      auto active = active_clock->parallelBlockages(metal.id, vertical, low, high, vertical ? margin_y : margin_x, vertical ? margin_x : margin_y, net_name);
      intervals.insert(intervals.end(), active.begin(), active.end());
    }
    auto candidates = freeTracks(metal, vertical, vertical ? a.x_dbu : a.y_dbu, std::move(intervals));
    if (reverse_choices)
      std::ranges::reverse(candidates);
    const auto access_tracks = [&](const ClockWireSite& site) -> std::vector<int64_t> {
      const auto endpoint = site.point;
      const auto& side = technology.layers[side_layer];
      const int64_t coordinate = vertical ? endpoint.y_dbu : endpoint.x_dbu;
      const auto along = 2LL * (vertical ? endpoint.x_dbu : endpoint.y_dbu);
      std::vector<std::pair<int64_t, int64_t>> blocked_intervals;
      bool blocked = false;
      for (const auto& [layer, margin] : clearance->margins) {
        const auto append = [&](const ClockWirePhysicalIndex& index) -> void {
          auto intervals = index.parallelBlockages(technology.layers[layer].id, !vertical, along, along, vertical ? margin.first : margin.second,
                                                   vertical ? margin.second : margin.first, net_name);
          blocked_intervals.insert(blocked_intervals.end(), intervals.begin(), intervals.end());
          blocked = blocked
                    || index.overlaps(technology.layers[layer].id,
                                      {2LL * endpoint.x_dbu - margin.first, 2LL * endpoint.y_dbu - margin.second, 2LL * endpoint.x_dbu + margin.first,
                                       2LL * endpoint.y_dbu + margin.second},
                                      net_name);
        };
        append(fixed);
        if (active_clock != nullptr)
          append(*active_clock);
      }
      if (!blocked && FastStaClockWire::nearestTrack(side, !vertical, coordinate, coordinate, coordinate))
        return std::vector<int64_t>{coordinate};
      auto tracks = freeTracks(side, !vertical, coordinate, std::move(blocked_intervals));
      if (!site.terminals.empty() && !FastStaClockWire::nearestTrack(side, !vertical, coordinate, coordinate, coordinate).has_value())
        tracks.push_back(coordinate);
      return tracks;
    };
    std::vector<std::array<int64_t, 3>> alternatives;
    for (const auto coordinate : candidates)
      for (const auto first : access_tracks(sites[wire.from]))
        for (const auto second : access_tracks(sites[wire.to]))
          alternatives.push_back({coordinate, first, second});
    bool found = false;
    for (const auto& [coordinate, start_track, end_track] : alternatives) {
      const FastStaPoint start = vertical ? FastStaPoint{a.x_dbu, static_cast<int>(start_track)} : FastStaPoint{static_cast<int>(start_track), a.y_dbu};
      const FastStaPoint finish = vertical ? FastStaPoint{b.x_dbu, static_cast<int>(end_track)} : FastStaPoint{static_cast<int>(end_track), b.y_dbu};
      const FastStaPoint first = vertical ? FastStaPoint{static_cast<int>(coordinate), start.y_dbu} : FastStaPoint{start.x_dbu, static_cast<int>(coordinate)};
      const FastStaPoint second
          = vertical ? FastStaPoint{static_cast<int>(coordinate), finish.y_dbu} : FastStaPoint{finish.x_dbu, static_cast<int>(coordinate)};
      std::vector<ClockWireSite> local_sites{sites[wire.from], sites[wire.to]};
      std::vector<ClockWireLeg> local_wires;
      std::size_t previous = 0U;
      for (const auto point : {start, first, second, finish, b}) {
        const auto before = local_sites[previous].point;
        if (point.x_dbu == before.x_dbu && point.y_dbu == before.y_dbu)
          continue;
        auto next = std::size_t{1U};
        if (point.x_dbu != b.x_dbu || point.y_dbu != b.y_dbu) {
          next = local_sites.size();
          local_sites.push_back({sites[wire.from].name + "@detour" + std::to_string(expanded.size()) + "/" + std::to_string(next), point, {}, {}, {}});
        }
        local_wires.push_back({previous, next, point.y_dbu == before.y_dbu ? technology.horizontal_layer : technology.vertical_layer, true, {}, {}});
        previous = next;
      }
      if (FastStaClockWire::constrainPhysicalMetal(technology, fixed, net_name, local_sites, local_wires, wire_width_um, active_clock)
          || FastStaClockWire::assignLayers(technology, local_sites, local_wires, wire_width_um) || local_sites[0].point.x_dbu != a.x_dbu
          || local_sites[0].point.y_dbu != a.y_dbu || local_sites[1].point.x_dbu != b.x_dbu || local_sites[1].point.y_dbu != b.y_dbu)
        continue;
      const auto base = sites.size();
      const auto mapped = [&](std::size_t id) -> std::size_t {
        if (id == 0U)
          return wire.from;
        return id == 1U ? wire.to : base + id - 2U;
      };
      for (std::size_t i = 2U; i < local_sites.size(); ++i)
        sites.push_back(std::move(local_sites[i]));
      for (auto leg : local_wires) {
        leg.from = mapped(leg.from);
        leg.to = mapped(leg.to);
        expanded.push_back(std::move(leg));
      }
      found = changed = true;
      break;
    }
    if (!found)
      expanded.push_back(wire);
  }
  wires = std::move(expanded);
  return changed;
}

auto addViaEscapes(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const ClockWirePhysicalIndex* active_clock,
                   const std::string& net_name, std::optional<double> wire_width_um, std::size_t virtual_layer, std::vector<ClockWireSite>& sites,
                   std::vector<ClockWireLeg>& wires) -> bool
{
  const auto low = std::min(technology.horizontal_layer, technology.vertical_layer);
  const auto high = std::max(technology.horizontal_layer, technology.vertical_layer);
  const auto clearance = wireClearance(technology, wire_width_um);
  if (!clearance)
    return false;
  const auto& margins = clearance->margins;
  const auto budget = clearance->via_resistance;
  const auto original_sites = sites.size();
  std::vector<std::optional<std::size_t>> anchors(original_sites);
  std::set<std::pair<int, int>> occupied;
  for (std::size_t i = 0; i < original_sites; ++i) {
    const auto& site = sites[i];
    occupied.emplace(site.point.x_dbu, site.point.y_dbu);
    if (!std::ranges::any_of(site.blocked_vias, [&](auto via) -> bool { return via >= low && via < high; }))
      continue;
    auto anchor = virtual_layer;
    if (!site.terminals.empty()) {
      anchor = site.terminals.front().layer;
      if ((anchor != technology.horizontal_layer && anchor != technology.vertical_layer)
          || std::ranges::any_of(site.terminals, [anchor](const auto& terminal) -> bool { return terminal.layer != anchor; }))
        continue;
    }
    anchors[i] = anchor;
  }
  const auto original_wires = wires.size();
  bool changed = false;
  for (std::size_t i = 0; i < original_wires; ++i) {
    if (wires[i].fixed_layer)
      continue;
    for (const bool from_end : {true, false}) {
      const auto endpoint = from_end ? wires[i].from : wires[i].to;
      const auto neighbor = from_end ? wires[i].to : wires[i].from;
      if (endpoint >= original_sites || !anchors[endpoint] || *anchors[endpoint] == wires[i].layer)
        continue;
      const auto a = sites[endpoint].point, b = sites[neighbor].point;
      const bool shift_x = a.y_dbu == b.y_dbu;
      if (!shift_x && a.x_dbu != b.x_dbu)
        continue;
      const auto coordinate = shift_x ? a.x_dbu : a.y_dbu;
      const auto destination = shift_x ? b.x_dbu : b.y_dbu;
      const auto along = 2LL * (shift_x ? a.y_dbu : a.x_dbu);
      std::vector<std::pair<int64_t, int64_t>> intervals;
      for (const auto& [layer, margin] : margins) {
        const auto append = [&](const ClockWirePhysicalIndex& index) -> void {
          auto blocked = index.parallelBlockages(technology.layers[layer].id, shift_x, along, along, shift_x ? margin.second : margin.first,
                                                 shift_x ? margin.first : margin.second, net_name);
          intervals.insert(intervals.end(), blocked.begin(), blocked.end());
        };
        append(fixed);
        if (active_clock != nullptr)
          append(*active_clock);
      }
      const auto& grid = technology.layers[shift_x ? technology.vertical_layer : technology.horizontal_layer];
      for (const auto landing : freeTracks(grid, shift_x, coordinate, std::move(intervals))) {
        if (landing <= std::min(coordinate, destination) || landing >= std::max(coordinate, destination))
          continue;
        const auto point = shift_x ? FastStaPoint{static_cast<int>(landing), a.y_dbu} : FastStaPoint{a.x_dbu, static_cast<int>(landing)};
        if (occupied.contains({point.x_dbu, point.y_dbu}))
          continue;
        const auto layer = *anchors[endpoint];
        const auto& metal = technology.layers[layer];
        const auto width = wire_width_um ? *wire_width_um * technology.dbu_per_um : metal.width_dbu;
        const auto resistance = metal.sheet_resistance_ohm * static_cast<double>(std::abs(landing - coordinate)) / width;
        const auto rectangle = wireRectangle(a, point, static_cast<int64_t>(std::llround(width)));
        const auto track_coordinate = shift_x ? a.y_dbu : a.x_dbu;
        if (!std::isfinite(resistance) || resistance > budget
            || !FastStaClockWire::nearestTrack(metal, !shift_x, track_coordinate, track_coordinate, track_coordinate)
            || fixed.overlaps(metal.id, rectangle, net_name) || (active_clock != nullptr && active_clock->overlaps(metal.id, rectangle, net_name)))
          continue;
        const auto relay = sites.size();
        sites.push_back({sites[endpoint].name + "@access" + std::to_string(i), point, {}, {}, {}});
        occupied.emplace(point.x_dbu, point.y_dbu);
        // This is an explicitly checked access stub, not a subdivision that
        // grants the rest of a long wrong-way run a fresh short-jog budget.
        wires.push_back({endpoint, relay, layer, true, {}, {}});
        if (from_end)
          wires[i].from = relay;
        else
          wires[i].to = relay;
        changed = true;
        break;
      }
    }
  }
  return changed;
}

auto buildPhysicalEnvironment(FastStaContext& context, const ClockWireTechnology& technology) -> std::optional<std::string>
{
  if (context.clock_wire_physical_environment)
    return std::nullopt;
  if (context.wrapper == nullptr)
    return "layered_fixed_pin_environment_unavailable";
  std::vector<FastStaNetId> net_by_terminal(context.nodes.size(), kInvalidFastStaNetId);
  for (FastStaNetId net_id = 0U; net_id < context.nets.size(); ++net_id) {
    const auto& net = context.nets[net_id];
    if (net.domain != FastStaNetDomain::kClock) {
      continue;
    }
    const auto add = [&](FastStaNodeId id) -> bool {
      if (id >= context.nodes.size()) {
        return false;
      }
      auto& prior = net_by_terminal[id];
      if (prior == kInvalidFastStaNetId) {
        prior = net_id;
      }
      return prior == net_id || context.nets[prior].name() == net.name();
    };
    if (!add(net.driver_node_id))
      return "layered_fixed_pin_driver_identity_invalid";
    for (const auto load : context.netLoads(net)) {
      if (!add(load))
        return "layered_fixed_pin_load_identity_invalid";
    }
  }
  std::vector<PhysicalPinKey> keys;
  keys.reserve(context.clock_overlay_node_ids.size());
  for (FastStaNodeId id = 0U; id < net_by_terminal.size(); ++id) {
    const auto net = net_by_terminal[id];
    if (net == kInvalidFastStaNetId) {
      continue;
    }
    const auto& node = context.nodes[id];
    const bool editable = node.kind == FastStaNodeKind::kBufferInput || node.kind == FastStaNodeKind::kBufferOutput;
    keys.push_back({id, node.name(), context.nets[net].name(), node.instName(), editable});
  }
  auto prepared = std::make_shared<FastStaClockWirePhysicalEnvironment>();
  auto& movable_core_instances = prepared->movable_instances;
  std::unordered_set<std::string_view> clock_instances;
  clock_instances.reserve(keys.size());
  for (const auto& key : keys) {
    if (!key.inst_name.empty()) {
      clock_instances.insert(key.inst_name);
    }
  }
  const auto placed_started = std::chrono::steady_clock::now();
  auto fixed = context.wrapper->queryPlacedPinRoutingMetal(&movable_core_instances, &clock_instances, &technology);
  if (!fixed)
    return "layered_placed_pin_metal_unavailable";
  const auto placed_finished = std::chrono::steady_clock::now();
  auto& hard_obstacle_instances = prepared->hard_instances;
  for (const auto& piece : *fixed) {
    if (piece.hard_obstacle && !piece.inst_name.empty()) {
      hard_obstacle_instances.insert(piece.inst_name);
    }
  }
  std::unordered_set<std::string> clock_pins;
  std::unordered_set<std::string> editable_instances;
  for (const auto& key : keys) {
    clock_pins.insert(key.name);
    if (key.editable_clock_cell && !key.inst_name.empty() && !hard_obstacle_instances.contains(key.inst_name))
      editable_instances.insert(key.inst_name);
  }
  // This is pre-legalization RC estimation. Movable core cells are not immutable
  // routing obstacles: external legalization can change their poses. Their own
  // terminal shapes and via R/C are still modeled normally. Macros, fixed cells
  // and IO metal retain the exact existing short/clearance constraints.
  std::erase_if(*fixed, [&](const auto& piece) -> bool {
    return !piece.hard_obstacle || clock_pins.contains(piece.pin_name) || editable_instances.contains(piece.inst_name);
  });
  const auto bypass_started = std::chrono::steady_clock::now();
  for (const auto& piece : context.wrapper->queryClockBypassFixedMetal(technology, context.wire_width_um)) {
    fixed->push_back({{}, {}, piece, {}});
  }
  const auto fixed_started = std::chrono::steady_clock::now();
  auto fixed_index = ClockWirePhysicalIndex::create(*fixed);
  if (!fixed_index)
    return "layered_placed_pin_metal_invalid";
  const auto fixed_finished = std::chrono::steady_clock::now();
  prepared->fixed = std::make_shared<const ClockWirePhysicalIndex>(std::move(*fixed_index));
  std::vector<ClockWireFixedMetal> active;
  for (const auto& key : keys) {
    // Editable clock cells affect their own incident nets through normal RC
    // invalidation. Do not make other nets depend on their temporary pin metal:
    // that would require a separate spatial dependency/invalidation contract.
    // Fixed input pins and fixed clock receivers remain real obstacles.
    const bool hard_obstacle_inst = !key.inst_name.empty() && hard_obstacle_instances.contains(key.inst_name);
    if ((!hard_obstacle_inst && key.editable_clock_cell) || movable_core_instances.contains(key.inst_name))
      continue;
    const auto& node = context.nodes[key.node];
    prepared->terminals_by_net[key.net_name].push_back({key.name, node.cellMaster(), node.location, node.physical_orientation});
    const auto* metal = FastStaClockWire::pinMetal(context, key.node);
    if (metal == nullptr && key.inst_name.empty() && context.nodes[key.node].kind == FastStaNodeKind::kSource)
      continue;  // A logical port without DEF pin shapes contributes no obstacle.
    if (metal == nullptr)
      return "layered_active_pin_metal_unavailable:" + key.name;
    for (const auto& piece : *metal)
      active.push_back({key.name, key.net_name, piece, key.inst_name});
  }
  const auto active_started = std::chrono::steady_clock::now();
  auto index = ClockWirePhysicalIndex::create(active);
  if (!index)
    return "layered_active_pin_metal_invalid";
  CTSLOG.info(Loc::current(), "Clock physical index: fixed_pieces=", fixed->size(), ", active_pieces=", active.size(),
              ", placed_pin_metal_s=", std::chrono::duration<double>(placed_finished - placed_started).count(),
              ", bypass_metal_s=", std::chrono::duration<double>(fixed_started - bypass_started).count(),
              ", fixed_create_s=", std::chrono::duration<double>(fixed_finished - fixed_started).count(),
              ", active_create_s=", std::chrono::duration<double>(std::chrono::steady_clock::now() - active_started).count());
  prepared->active_clock = std::make_shared<const ClockWirePhysicalIndex>(std::move(*index));
  // Publish complete immutable indices. Buffer sizing cannot change this fixed
  // geometry; clock/input topology replacement explicitly invalidates the cache.
  context.clock_wire_physical_environment = std::move(prepared);
  return std::nullopt;
}
auto distance(FastStaPoint a, FastStaPoint b) -> int64_t
{
  return std::abs(static_cast<int64_t>(a.x_dbu) - b.x_dbu) + std::abs(static_cast<int64_t>(a.y_dbu) - b.y_dbu);
}

struct UpperCrossing
{
  std::size_t layer;
  FastStaPoint entry;
  FastStaPoint exit;
  FastStaPoint first;
  FastStaPoint last;
  double resistance;
  std::size_t entry_layer;
  std::size_t exit_layer;
  bool axial_escape = false;
};

struct CrossingLanding
{
  FastStaPoint entry;
  FastStaPoint landing;
  std::size_t access_layer;
  double resistance;
};

struct LayerEscape
{
  FastStaPoint entry;
  FastStaPoint exit;
  std::size_t first_layer;
  std::size_t crossing_layer;
  std::size_t last_layer;
  double resistance;
};

class UpperLayerRouting
{
 public:
  UpperLayerRouting(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const ClockWirePhysicalIndex* active_clock,
                    const std::string& net_name, std::optional<double> width_um)
      : _technology(&technology), _fixed(&fixed), _active_clock(active_clock), _net_name(&net_name), _width_um(width_um)
  {
  }

  auto crossing(const ClockWireLeg& wire, const ClockWireSite& first, const ClockWireSite& last) const -> std::optional<UpperCrossing>
  {
    const auto a = first.point, b = last.point;
    const bool vertical = a.x_dbu == b.x_dbu;
    const auto main = vertical ? _technology->vertical_layer : _technology->horizontal_layer;
    const auto side = vertical ? _technology->horizontal_layer : _technology->vertical_layer;
    if (wire.fixed_layer || wire.layer != main || distance(a, b) == 0 || (!vertical && a.y_dbu != b.y_dbu) || !wire.blocked_layers.contains(main))
      return std::nullopt;

    const auto limit = detourResistance(wire, vertical);
    const auto choose_crossing = [&](FastStaPoint entry, FastStaPoint exit) -> std::optional<UpperCrossing> {
      auto candidate = crossingOnSpan(main, side, vertical, entry, exit);
      const auto width = FastStaClockWire::wireWidthDbu(*_technology, main, _width_um);
      if (candidate) {
        candidate->resistance += _technology->layers[main].sheet_resistance_ohm * static_cast<double>(distance(a, entry) + distance(exit, b)) / width;
        if (candidate->resistance >= limit) {
          candidate.reset();
        } else if (distance(candidate->entry, candidate->first) == 0 || (distance(a, entry) != 0 && distance(exit, b) != 0)) {
          return candidate;
        }
      }
      const auto escaped = axialCrossing(main, side, vertical, first, last, entry, exit, candidate ? candidate->resistance : limit);
      return escaped ? escaped : candidate;
    };
    if (const auto span = blockedSpan(main, side, vertical, a, b); span) {
      if (const auto local = choose_crossing(span->first, span->second); local) {
        return local;
      }
    }
    return choose_crossing(a, b);
  }

  auto escape(const ClockWireLeg& wire, const ClockWireSite& first, const ClockWireSite& last) const -> std::optional<LayerEscape>
  {
    const auto a = first.point, b = last.point;
    const bool vertical = a.x_dbu == b.x_dbu;
    if (wire.fixed_layer || distance(a, b) == 0 || (!vertical && a.y_dbu != b.y_dbu)) {
      return std::nullopt;
    }
    const auto coordinate = vertical ? a.x_dbu : a.y_dbu;
    const auto& preferred = _technology->layers[wire.layer];
    if (wire.blocked_layers.empty() && first.blocked_vias.empty() && last.blocked_vias.empty()
        && FastStaClockWire::nearestTrack(preferred, vertical, coordinate, coordinate, coordinate)) {
      return std::nullopt;
    }
    std::optional<LayerEscape> best;
    for (std::size_t main = 0U; main < _technology->layers.size(); ++main) {
      const auto& metal = _technology->layers[main];
      const auto width = FastStaClockWire::wireWidthDbu(*_technology, main, _width_um);
      if (!canUseEscapeLayer(main) || metal.horizontal == vertical || !std::isfinite(width) || width <= 0.0 || width > std::numeric_limits<int32_t>::max()) {
        continue;
      }
      const auto wire_r = metal.sheet_resistance_ohm * static_cast<double>(distance(a, b)) / width;
      if (best && wire_r >= best->resistance) {
        continue;
      }
      const auto margin = ClockWireSpacingMargin(metal, width);
      const auto start = 2LL * (vertical ? a.y_dbu : a.x_dbu);
      const auto end = 2LL * (vertical ? b.y_dbu : b.x_dbu);
      std::vector<std::pair<int64_t, int64_t>> trunk_blocks;
      appendBlocks(trunk_blocks, main, vertical, std::min(start, end), std::max(start, end), {-margin, -margin, margin, margin});
      const auto starts = accessLayers(first, main, vertical);
      const auto ends = accessLayers(last, main, vertical);
      for (const auto start_layer : starts) {
        for (const auto end_layer : ends) {
          auto blocked = trunk_blocks;
          appendViaBlocks(blocked, start_layer, main, vertical, start);
          appendViaBlocks(blocked, end_layer, main, vertical, end);
          auto tracks = freeTracks(metal, vertical, coordinate, blocked);
          const auto& base_main = _technology->layers[vertical ? _technology->vertical_layer : _technology->horizontal_layer];
          const bool allow_off_track_pin_main = main <= std::max(_technology->horizontal_layer, _technology->vertical_layer)
                                                && (!first.terminals.empty() || !last.terminals.empty())
                                                && !FastStaClockWire::nearestTrack(base_main, vertical, coordinate, coordinate, coordinate).has_value();
          if ((FastStaClockWire::nearestTrack(metal, vertical, coordinate, coordinate, coordinate).has_value() || allow_off_track_pin_main)
              && std::ranges::none_of(
                  blocked, [&](const auto& interval) -> bool { return interval.first <= 2LL * coordinate && 2LL * coordinate <= interval.second; })) {
            tracks.insert(tracks.begin(), coordinate);
          }
          for (const auto track : tracks) {
            const auto entry = vertical ? FastStaPoint{static_cast<int>(track), a.y_dbu} : FastStaPoint{a.x_dbu, static_cast<int>(track)};
            const auto exit = vertical ? FastStaPoint{static_cast<int>(track), b.y_dbu} : FastStaPoint{b.x_dbu, static_cast<int>(track)};
            const bool straight = track == coordinate;
            const double resistance = wire_r + escapeResistance(first, main, start_layer, !vertical, entry, straight)
                                      + escapeResistance(last, main, end_layer, !vertical, exit, straight);
            if (std::isfinite(resistance) && (!best || resistance < best->resistance)) {
              best = LayerEscape{entry, exit, start_layer, main, end_layer, resistance};
            }
          }
        }
      }
    }
    return best;
  }

 private:
  auto canUseEscapeLayer(std::size_t layer) const -> bool
  {
    // Keep the base routing pair and lower pin-access metal available. Upper
    // escape segments follow the same eligibility as promoted crossings.
    return layer <= std::min(_technology->horizontal_layer, _technology->vertical_layer) || layer == _technology->horizontal_layer
           || layer == _technology->vertical_layer || _technology->layers[layer].macro_bypass_eligible;
  }

  auto appendBlocks(std::vector<std::pair<int64_t, int64_t>>& intervals, std::size_t layer, bool vertical, int64_t first, int64_t last,
                    const ClockWireRect& enclosure) const -> void
  {
    for (const auto* index : {_fixed, _active_clock}) {
      if (index != nullptr) {
        auto blocked = index->parallelBlockages(_technology->layers[layer].id, vertical, first, last, enclosure, *_net_name);
        intervals.insert(intervals.end(), blocked.begin(), blocked.end());
      }
    }
  }

  auto appendViaBlocks(std::vector<std::pair<int64_t, int64_t>>& intervals, std::size_t from, std::size_t to, bool vertical, int64_t at) const -> void
  {
    const auto [low, high] = std::minmax(from, to);
    for (auto via = low; via < high; ++via) {
      const auto& connection = _technology->vias[via];
      if (!connection.has_value()) {
        return;
      }
      for (const auto& [layer, shapes] : {std::pair{via, &connection->bottom_metal}, std::pair{via + 1, &connection->top_metal}}) {
        for (const auto& shape : *shapes) {
          appendBlocks(intervals, layer, vertical, at, at, placedEnclosure({0, 0}, shape));
        }
      }
    }
  }

  auto landingResistance(const ClockWireSite& site, std::size_t layer) const -> double
  {
    auto low = layer, high = layer;
    for (const auto& terminal : site.terminals) {
      low = std::min(low, terminal.layer);
      high = std::max(high, terminal.layer);
    }
    const auto resistance = FastStaClockWire::stackResistance(*_technology, low, high);
    if (!std::isfinite(resistance) || low == high) {
      return resistance;
    }
    std::vector<std::pair<int64_t, int64_t>> blocked;
    appendViaBlocks(blocked, low, high, true, 2LL * site.point.y_dbu);
    return std::ranges::any_of(
               blocked, [&](const auto& interval) -> bool { return interval.first <= 2LL * site.point.x_dbu && 2LL * site.point.x_dbu <= interval.second; })
               ? std::numeric_limits<double>::infinity()
               : resistance;
  }

  auto accessLayers(const ClockWireSite& site, std::size_t main, bool vertical) const -> std::vector<std::size_t>
  {
    // The crossing layer itself is a candidate for an unshifted landing.
    std::vector<std::size_t> layers{main};
    const auto coordinate = vertical ? site.point.y_dbu : site.point.x_dbu;
    const auto& base_side = _technology->layers[vertical ? _technology->horizontal_layer : _technology->vertical_layer];
    const auto max_base_layer = std::max(_technology->horizontal_layer, _technology->vertical_layer);
    for (std::size_t layer = 0U; layer < _technology->layers.size(); ++layer) {
      const auto& side = _technology->layers[layer];
      const bool on_track = FastStaClockWire::nearestTrack(side, !vertical, coordinate, coordinate, coordinate).has_value();
      const bool allow_off_track_pin_side = !on_track && layer <= max_base_layer && !site.terminals.empty()
                                            && !FastStaClockWire::nearestTrack(base_side, !vertical, coordinate, coordinate, coordinate).has_value();
      if (canUseEscapeLayer(layer) && side.horizontal == vertical && (on_track || allow_off_track_pin_side) && std::isfinite(landingResistance(site, layer))
          && std::isfinite(FastStaClockWire::stackResistance(*_technology, layer, main))) {
        layers.push_back(layer);
      }
    }
    return layers;
  }

  auto escapeResistance(const ClockWireSite& site, std::size_t main, std::size_t side, bool vertical, FastStaPoint landing, bool straight) const -> double
  {
    if (straight) {
      return side == main ? landingResistance(site, main) : std::numeric_limits<double>::infinity();
    }
    if (side == main) {
      return std::numeric_limits<double>::infinity();
    }
    const bool allow_off_track_pin_escape = !site.terminals.empty() && side <= std::max(_technology->horizontal_layer, _technology->vertical_layer);
    return landingResistance(site, side) + FastStaClockWire::stackResistance(*_technology, side, main)
           + accessResistance(side, vertical, site.point, landing, false, allow_off_track_pin_escape);
  }

  auto blockedSpan(std::size_t main, std::size_t side, bool vertical, FastStaPoint a, FastStaPoint b) const
      -> std::optional<std::pair<FastStaPoint, FastStaPoint>>
  {
    const auto& base = _technology->layers[main];
    const auto& cross = _technology->layers[side];
    const auto margin = ClockWireSpacingMargin(base, FastStaClockWire::wireWidthDbu(*_technology, main, _width_um));
    const auto across = 2LL * (vertical ? a.x_dbu : a.y_dbu);
    const int64_t start = vertical ? a.y_dbu : a.x_dbu;
    const int64_t end = vertical ? b.y_dbu : b.x_dbu;
    const auto [low, high] = std::minmax(start, end);
    auto first = 2 * high;
    auto last = 2 * low;
    for (const auto* index : {_fixed, _active_clock}) {
      if (index == nullptr)
        continue;
      for (const auto& [obstacle_low, obstacle_high] : index->parallelBlockages(base.id, !vertical, across, across, margin, margin, *_net_name)) {
        if (obstacle_low <= 2 * high && obstacle_high >= 2 * low) {
          first = std::min(first, obstacle_low);
          last = std::max(last, obstacle_high);
        }
      }
    }
    if (first > last)
      return std::nullopt;
    // Place the junctions on cross-layer tracks just outside the blocked
    // interval. Bounds are in doubled DBU so touching clearance is excluded.
    const auto before = first / 2 - static_cast<int64_t>(first <= 0 || first % 2 == 0);
    const auto after = last / 2 + static_cast<int64_t>(last >= 0 || last % 2 == 0);
    const auto entry = FastStaClockWire::nearestTrack(cross, !vertical, before, low, std::min(before, high)).value_or(low);
    const auto exit = FastStaClockWire::nearestTrack(cross, !vertical, after, std::max(after, low), high).value_or(high);
    if ((entry == low && exit == high) || entry >= exit)
      return std::nullopt;
    const auto point = [&](int64_t coordinate) -> FastStaPoint {
      return vertical ? FastStaPoint{a.x_dbu, static_cast<int>(coordinate)} : FastStaPoint{static_cast<int>(coordinate), a.y_dbu};
    };
    return start < end ? std::pair{point(entry), point(exit)} : std::pair{point(exit), point(entry)};
  }

  auto crossingOnSpan(std::size_t main, std::size_t side, bool vertical, FastStaPoint a, FastStaPoint b) const -> std::optional<UpperCrossing>
  {
    const auto low = std::min(main, side);
    const auto pair_r = FastStaClockWire::stackResistance(*_technology, low, std::max(main, side));
    double limit = std::numeric_limits<double>::infinity();
    std::optional<UpperCrossing> best;
    for (auto upper = main + 1; upper < _technology->layers.size(); ++upper) {
      const auto via_r = FastStaClockWire::stackResistance(*_technology, low, upper);
      if (!std::isfinite(via_r))
        break;
      const auto& metal = _technology->layers[upper];
      const auto width = FastStaClockWire::wireWidthDbu(*_technology, upper, _width_um);
      if (!metal.macro_bypass_eligible || metal.horizontal == vertical || !std::isfinite(width) || width <= 0 || width > std::numeric_limits<int32_t>::max()
          || !FastStaClockWire::nearestTrack(metal, vertical, 0, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()))
        continue;
      const auto wire_r = metal.sheet_resistance_ohm * static_cast<double>(distance(a, b)) / width;
      const auto main_to_upper = FastStaClockWire::stackResistance(*_technology, main, upper);
      const auto side_to_upper = FastStaClockWire::stackResistance(*_technology, side, upper);
      for (const auto coordinate : tracks(upper, low, vertical, a, b, ClockWireSpacingMargin(metal, width))) {
        const auto first = vertical ? FastStaPoint{static_cast<int>(coordinate), a.y_dbu} : FastStaPoint{a.x_dbu, static_cast<int>(coordinate)};
        const auto last = vertical ? FastStaPoint{static_cast<int>(coordinate), b.y_dbu} : FastStaPoint{b.x_dbu, static_cast<int>(coordinate)};
        const bool shifted = distance(a, first) != 0;
        const auto resistance
            = shifted ? wire_r + 2 * (pair_r + side_to_upper) + accessResistance(side, !vertical, a, first) + accessResistance(side, !vertical, b, last)
                      : wire_r + 2 * main_to_upper;
        if (resistance < limit) {
          best = UpperCrossing{upper, a, b, first, last, resistance, main, main};
          limit = resistance;
        }
      }
    }
    return best;
  }

  auto axialLandings(std::size_t main, std::size_t side, std::size_t upper, bool vertical, const ClockWireSite& site, FastStaPoint at, int64_t track) const
      -> std::vector<CrossingLanding>
  {
    const int64_t base_track = vertical ? at.x_dbu : at.y_dbu;
    const int64_t coordinate = vertical ? at.y_dbu : at.x_dbu;
    const bool shifted = track != base_track;
    const auto point = [vertical](int64_t along, int64_t across) -> FastStaPoint {
      return vertical ? FastStaPoint{static_cast<int>(across), static_cast<int>(along)} : FastStaPoint{static_cast<int>(along), static_cast<int>(across)};
    };
    const auto low = std::min(main, side);
    const auto& upper_metal = _technology->layers[upper];
    const auto upper_margin = ClockWireSpacingMargin(upper_metal, FastStaClockWire::wireWidthDbu(*_technology, upper, _width_um));
    std::vector<std::pair<int64_t, int64_t>> blocks;
    // Transpose the projection. The crossing track is now fixed, and the
    // blocked intervals are along the leg, so both sides of a pin can be tried.
    appendViaBlocks(blocks, low, upper, !vertical, 2 * track);
    appendBlocks(blocks, upper, !vertical, 2 * track, 2 * track, {-upper_margin, -upper_margin, upper_margin, upper_margin});
    const auto& grid = _technology->layers[side];
    if (shifted) {
      const auto margin = ClockWireSpacingMargin(grid, FastStaClockWire::wireWidthDbu(*_technology, side, _width_um));
      appendBlocks(blocks, side, !vertical, 2 * std::min(base_track, track), 2 * std::max(base_track, track), {-margin, -margin, margin, margin});
    }
    std::set<std::size_t> access_layers{main};
    for (const auto& terminal : site.terminals) {
      if (terminal.layer <= std::max(main, side) && _technology->layers[terminal.layer].horizontal != vertical) {
        access_layers.insert(terminal.layer);
      }
    }
    std::vector<CrossingLanding> candidates;
    for (const auto access : access_layers) {
      const auto endpoint_r = landingResistance(site, access);
      const auto entry_layer = shifted ? side : upper;
      const auto stack_r = FastStaClockWire::stackResistance(*_technology, std::min(access, entry_layer), std::max(access, entry_layer));
      if (!std::isfinite(endpoint_r + stack_r)) {
        continue;
      }
      auto intervals = blocks;
      appendViaBlocks(intervals, std::min({low, access, entry_layer}), shifted ? std::max(access, side) : upper, !vertical, 2 * (shifted ? base_track : track));
      const bool exact_landing = (!shifted || FastStaClockWire::nearestTrack(grid, !vertical, coordinate, coordinate, coordinate))
                                 && std::ranges::none_of(intervals, [coordinate](const auto& interval) -> bool {
                                      return interval.first <= 2 * coordinate && 2 * coordinate <= interval.second;
                                    });
      const auto landings = exact_landing ? std::vector<int64_t>{coordinate} : freeTracks(grid, !vertical, coordinate, std::move(intervals));
      // At a pin on the base layer, use the base-wire metal footprint. A
      // spacing halo past the connected end would extend into the pin pocket.
      const bool base_pin_access
          = access == main && std::ranges::any_of(site.terminals, [access](const auto& terminal) -> bool { return terminal.layer == access; });
      for (const auto landing_coord : landings) {
        const auto entry = point(landing_coord, base_track);
        const auto landing = point(landing_coord, track);
        const double stub_r = distance(site.point, entry) == 0 ? 0.0 : accessResistance(access, vertical, site.point, entry, base_pin_access);
        const double turn_r = shifted ? FastStaClockWire::stackResistance(*_technology, side, upper) + accessResistance(side, !vertical, entry, landing) : 0.0;
        const auto resistance = endpoint_r + stub_r + stack_r + turn_r;
        if (std::isfinite(resistance)) {
          candidates.push_back({entry, landing, access, resistance});
        }
      }
    }
    return candidates;
  }

  auto axialCrossing(std::size_t main, std::size_t side, bool vertical, const ClockWireSite& first, const ClockWireSite& last, FastStaPoint entry,
                     FastStaPoint exit, double limit) const -> std::optional<UpperCrossing>
  {
    const int64_t start = vertical ? entry.y_dbu : entry.x_dbu;
    const int64_t end = vertical ? exit.y_dbu : exit.x_dbu;
    const int64_t across = vertical ? entry.x_dbu : entry.y_dbu;
    std::optional<UpperCrossing> best;
    for (auto upper = main + 1U; upper < _technology->layers.size(); ++upper) {
      if (!std::isfinite(FastStaClockWire::stackResistance(*_technology, std::min(main, side), upper))) {
        break;
      }
      const auto& metal = _technology->layers[upper];
      const auto width = FastStaClockWire::wireWidthDbu(*_technology, upper, _width_um);
      if (upper <= side || !metal.macro_bypass_eligible || metal.horizontal == vertical || !std::isfinite(width) || width <= 0
          || width > std::numeric_limits<int32_t>::max()) {
        continue;
      }
      const auto margin = ClockWireSpacingMargin(metal, width);
      std::vector<std::pair<int64_t, int64_t>> blocks;
      appendBlocks(blocks, upper, vertical, 2 * std::min(start, end), 2 * std::max(start, end), {-margin, -margin, margin, margin});
      auto tracks = freeTracks(metal, vertical, across, blocks);
      if (FastStaClockWire::nearestTrack(metal, vertical, across, across, across)
          && std::ranges::none_of(blocks, [across](const auto& interval) -> bool { return interval.first <= 2 * across && 2 * across <= interval.second; })) {
        tracks.insert(tracks.begin(), across);
      }
      for (const auto track : tracks) {
        const auto starts = axialLandings(main, side, upper, vertical, first, entry, track);
        const auto ends = axialLandings(main, side, upper, vertical, last, exit, track);
        for (const auto& a : starts) {
          for (const auto& b : ends) {
            const auto from = vertical ? a.landing.y_dbu : a.landing.x_dbu;
            const auto to = vertical ? b.landing.y_dbu : b.landing.x_dbu;
            if ((from == start && to == end) || from == to || (from < to) != (start < end)) {
              continue;
            }
            const auto resistance = a.resistance + accessResistance(upper, vertical, a.landing, b.landing) + b.resistance;
            if (resistance < limit) {
              best = UpperCrossing{upper, a.entry, b.entry, a.landing, b.landing, resistance, a.access_layer, b.access_layer, true};
              limit = resistance;
            }
          }
        }
      }
    }
    return best;
  }

  auto detourResistance(const ClockWireLeg& wire, bool vertical) const -> double
  {
    const auto found = wire.layer_paths.find(wire.layer);
    if (found == wire.layer_paths.end())
      return std::numeric_limits<double>::infinity();
    const auto& metal = _technology->layers[wire.layer];
    int64_t length = 0;
    for (std::size_t i = 1; i < found->second.size(); ++i) {
      const auto a = found->second[i - 1], b = found->second[i];
      const bool leg_vertical = i == 2 ? vertical : !vertical;
      const auto coordinate = leg_vertical ? a.x_dbu : a.y_dbu;
      if (!FastStaClockWire::nearestTrack(metal, leg_vertical, coordinate, coordinate, coordinate))
        return std::numeric_limits<double>::infinity();
      length += distance(a, b);
    }
    return metal.sheet_resistance_ohm * static_cast<double>(length) / FastStaClockWire::wireWidthDbu(*_technology, wire.layer, _width_um);
  }

  auto accessResistance(std::size_t layer, bool vertical, FastStaPoint a, FastStaPoint b, bool base_pin_access = false,
                        bool allow_off_track_pin_escape = false) const -> double
  {
    const auto& side = _technology->layers[layer];
    const auto width = FastStaClockWire::wireWidthDbu(*_technology, layer, _width_um);
    if (!std::isfinite(width) || width <= 0.0 || width > std::numeric_limits<int32_t>::max()) {
      return std::numeric_limits<double>::infinity();
    }
    const auto coordinate = vertical ? a.x_dbu : a.y_dbu;
    const auto rectangle = wireRectangle(a, b, base_pin_access ? std::llround(width) : ClockWireSpacingMargin(side, width));
    const auto& base_layer = _technology->layers[vertical ? _technology->vertical_layer : _technology->horizontal_layer];
    const bool track_ok
        = FastStaClockWire::nearestTrack(side, vertical, coordinate, coordinate, coordinate).has_value()
          || (allow_off_track_pin_escape && !FastStaClockWire::nearestTrack(base_layer, vertical, coordinate, coordinate, coordinate).has_value());
    if (!track_ok || _fixed->overlaps(side.id, rectangle, *_net_name) || (_active_clock != nullptr && _active_clock->overlaps(side.id, rectangle, *_net_name)))
      return std::numeric_limits<double>::infinity();
    return side.sheet_resistance_ohm * static_cast<double>(distance(a, b)) / width;
  }

  auto tracks(std::size_t upper, std::size_t low, bool vertical, FastStaPoint a, FastStaPoint b, int64_t margin) const -> std::vector<int64_t>
  {
    const auto start = 2LL * (vertical ? a.y_dbu : a.x_dbu);
    const auto end = 2LL * (vertical ? b.y_dbu : b.x_dbu);
    const auto& metal = _technology->layers[upper];
    std::vector<std::pair<int64_t, int64_t>> intervals;
    appendBlocks(intervals, upper, vertical, std::min(start, end), std::max(start, end), {-margin, -margin, margin, margin});
    appendViaBlocks(intervals, low, upper, vertical, start);
    appendViaBlocks(intervals, low, upper, vertical, end);
    const int64_t coordinate = vertical ? a.x_dbu : a.y_dbu;
    if (FastStaClockWire::nearestTrack(metal, vertical, coordinate, coordinate, coordinate)
        && std::ranges::none_of(intervals, [&](const auto& interval) -> bool { return interval.first <= 2 * coordinate && 2 * coordinate <= interval.second; }))
      return {coordinate};
    // On either side the closest free track minimizes access length. Every
    // farther track on that side contains the same checked access stubs.
    return freeTracks(metal, vertical, coordinate, std::move(intervals));
  }

  const ClockWireTechnology* _technology;
  const ClockWirePhysicalIndex* _fixed;
  const ClockWirePhysicalIndex* _active_clock;
  const std::string* _net_name;
  std::optional<double> _width_um;
};

auto promoteBlockedLegs(const ClockWireTechnology& technology, const UpperLayerRouting& routing, std::vector<ClockWireSite>& sites,
                        std::vector<ClockWireLeg>& wires, bool& axial_escape) -> bool
{
  bool changed = false;
  const auto original_wires = wires.size();
  for (std::size_t i = 0; i < original_wires; ++i) {
    const auto wire = wires[i];
    const auto a = sites[wire.from].point, b = sites[wire.to].point;
    const auto crossing = routing.crossing(wire, sites[wire.from], sites[wire.to]);
    if (!crossing)
      continue;
    const auto side = a.x_dbu == b.x_dbu ? technology.horizontal_layer : technology.vertical_layer;
    const auto attach = [&](std::size_t end, FastStaPoint point, std::size_t layer) -> std::size_t {
      if (distance(sites[end].point, point) == 0)
        return end;
      const auto via_site = sites.size();
      sites.push_back({sites[end].name + "@upper" + std::to_string(i) + "/" + std::to_string(via_site), point, {}, {}, {}});
      wires.push_back({end, via_site, layer, true, {}, {}});
      return via_site;
    };
    const auto entry = attach(wire.from, crossing->entry, crossing->entry_layer);
    const auto exit = attach(wire.to, crossing->exit, crossing->exit_layer);
    const auto first = attach(entry, crossing->first, side);
    const auto last = attach(exit, crossing->last, side);
    wires[i] = {first, last, crossing->layer, true, {}, {}};
    axial_escape |= crossing->axial_escape;
    changed = true;
  }
  return changed;
}

auto escapeBlockedLegs(const UpperLayerRouting& routing, std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires) -> bool
{
  bool changed = false;
  const auto original_wires = wires.size();
  for (std::size_t i = 0; i < original_wires; ++i) {
    const auto wire = wires[i];
    const auto escape = routing.escape(wire, sites[wire.from], sites[wire.to]);
    if (!escape) {
      continue;
    }
    const auto attach = [&](std::size_t end, FastStaPoint point, std::size_t layer) -> std::size_t {
      if (distance(sites[end].point, point) == 0) {
        return end;
      }
      const auto relay = sites.size();
      sites.push_back({sites[end].name + "@landing" + std::to_string(relay), point, {}, {}, {}});
      wires.push_back({end, relay, layer, true, {}, {}});
      return relay;
    };
    const auto entry = attach(wire.from, escape->entry, escape->first_layer);
    const auto exit = attach(wire.to, escape->exit, escape->last_layer);
    wires[i] = {entry, exit, escape->crossing_layer, true, {}, {}};
    changed = true;
  }
  return changed;
}

auto isCertifiedPinAccessEscape(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const ClockWirePhysicalIndex* active_clock,
                                const std::string& net_name, std::optional<double> wire_width_um, const WireClearance& clearance,
                                const std::vector<int64_t>& widths, const std::vector<ClockWireSite>& sites,
                                const std::vector<std::set<std::size_t>>& via_constraints, const std::vector<std::vector<std::size_t>>& adjacent,
                                const ClockWireLeg& wire) -> bool
{
  const auto a = sites[wire.from].point;
  const auto b = sites[wire.to].point;
  const auto dx = std::abs(static_cast<int64_t>(a.x_dbu) - b.x_dbu);
  const auto dy = std::abs(static_cast<int64_t>(a.y_dbu) - b.y_dbu);
  if ((dx == 0) == (dy == 0))
    return false;
  const bool vertical = dx == 0;
  const auto base_layer = vertical ? technology.vertical_layer : technology.horizontal_layer;
  const auto ortho_layer = vertical ? technology.horizontal_layer : technology.vertical_layer;
  const auto& base_metal = technology.layers[base_layer];
  const auto& ortho_metal = technology.layers[ortho_layer];
  const int64_t coord = vertical ? a.x_dbu : a.y_dbu;
  if (FastStaClockWire::nearestTrack(base_metal, vertical, coord, coord, coord).has_value())
    return false;
  const bool from_terminal = !sites[wire.from].terminals.empty();
  const bool to_terminal = !sites[wire.to].terminals.empty();
  if (!from_terminal && !to_terminal)
    return false;
  for (const auto endpoint : {wire.from, wire.to}) {
    if (!sites[endpoint].terminals.empty())
      continue;
    const int64_t end_ortho = vertical ? sites[endpoint].point.y_dbu : sites[endpoint].point.x_dbu;
    if (!FastStaClockWire::nearestTrack(ortho_metal, !vertical, end_ortho, end_ortho, end_ortho).has_value())
      return false;
  }
  const auto blocked = [&](std::size_t layer, const ClockWireRect& rectangle) -> bool {
    const auto id = technology.layers[layer].id;
    return fixed.overlaps(id, rectangle, net_name) || (active_clock != nullptr && active_clock->overlaps(id, rectangle, net_name));
  };
  const auto landing_blocked = [&](FastStaPoint point) -> bool {
    for (const auto& [layer, margin] : clearance.margins) {
      const ClockWireRect box{2LL * point.x_dbu - margin.first, 2LL * point.y_dbu - margin.second, 2LL * point.x_dbu + margin.first,
                              2LL * point.y_dbu + margin.second};
      if (blocked(layer, box))
        return true;
    }
    return false;
  };
  const auto track_before = FastStaClockWire::nearestTrack(base_metal, vertical, coord, std::numeric_limits<int>::min(), coord - 1);
  const auto track_after = FastStaClockWire::nearestTrack(base_metal, vertical, coord, coord + 1, std::numeric_limits<int>::max());
  if (!track_before && !track_after)
    return false;
  const auto base_width_dbu = FastStaClockWire::wireWidthDbu(technology, base_layer, wire_width_um);
  const auto escaped_from = [&](std::size_t pin_end, std::size_t escape_end) -> bool {
    const int64_t pin_ortho = vertical ? sites[pin_end].point.y_dbu : sites[pin_end].point.x_dbu;
    const int64_t escape_ortho = vertical ? sites[escape_end].point.y_dbu : sites[escape_end].point.x_dbu;
    const auto pin_via_blocked = [&]() -> bool {
      for (const auto& terminal : sites[pin_end].terminals) {
        const auto [low_v, high_v] = std::minmax(terminal.layer, ortho_layer);
        for (auto via = low_v; via < high_v; ++via) {
          if (via_constraints[pin_end].contains(via))
            return true;
        }
      }
      return false;
    };
    const auto can_exit_at_pin = [&](int64_t exit_track) -> bool {
      if (!FastStaClockWire::nearestTrack(ortho_metal, !vertical, pin_ortho, pin_ortho, pin_ortho).has_value() || pin_via_blocked())
        return false;
      const FastStaPoint q_pin = vertical ? FastStaPoint{static_cast<int>(exit_track), sites[pin_end].point.y_dbu}
                                          : FastStaPoint{sites[pin_end].point.x_dbu, static_cast<int>(exit_track)};
      if (landing_blocked(q_pin))
        return false;
      return !blocked(ortho_layer, wireRectangle(sites[pin_end].point, q_pin, widths[ortho_layer]));
    };
    const auto exit_blocked_before_escape = [&](int64_t exit_track) -> bool {
      if (!std::in_range<int>(exit_track))
        return true;
      if (can_exit_at_pin(exit_track))
        return false;
      const auto step_low = std::min(pin_ortho, escape_ortho) + 1;
      const auto step_high = std::max(pin_ortho, escape_ortho) - 1;
      if (step_low > step_high)
        return true;
      std::vector<std::pair<int64_t, int64_t>> intervals;
      const auto append_blocks = [&](std::size_t layer, int64_t low_span, int64_t high_span, int64_t long_margin, int64_t trans_margin) -> void {
        const auto layer_id = technology.layers[layer].id;
        auto fixed_blocks = fixed.parallelBlockages(layer_id, !vertical, low_span, high_span, long_margin, trans_margin, net_name);
        intervals.insert(intervals.end(), fixed_blocks.begin(), fixed_blocks.end());
        if (active_clock != nullptr) {
          auto active_blocks = active_clock->parallelBlockages(layer_id, !vertical, low_span, high_span, long_margin, trans_margin, net_name);
          intervals.insert(intervals.end(), active_blocks.begin(), active_blocks.end());
        }
      };
      for (const auto& [layer, margin] : clearance.margins) {
        const auto long_margin = vertical ? margin.first : margin.second;
        const auto trans_margin = vertical ? margin.second : margin.first;
        append_blocks(layer, 2LL * exit_track, 2LL * exit_track, long_margin, trans_margin);
        append_blocks(layer, 2LL * coord, 2LL * coord, long_margin, trans_margin);
      }
      const auto jog_low = 2LL * std::min(coord, exit_track);
      const auto jog_high = 2LL * std::max(coord, exit_track);
      append_blocks(ortho_layer, jog_low, jog_high, widths[ortho_layer], widths[ortho_layer]);
      return !hasFreeTrackInRange(ortho_metal, !vertical, step_low, step_high, std::move(intervals));
    };
    const bool both_sides_blocked = (!track_before || exit_blocked_before_escape(*track_before)) && (!track_after || exit_blocked_before_escape(*track_after));
    if (both_sides_blocked)
      return true;
    bool connects_before = false;
    bool connects_after = false;
    for (const auto neighbor : adjacent[escape_end]) {
      if (neighbor == pin_end)
        continue;
      const int64_t neighbor_coord = vertical ? sites[neighbor].point.x_dbu : sites[neighbor].point.y_dbu;
      if (neighbor_coord < coord)
        connects_before = true;
      else if (neighbor_coord > coord)
        connects_after = true;
    }
    if (connects_before == connects_after || !std::isfinite(base_width_dbu) || base_width_dbu <= 0.0)
      return false;
    const auto target_track = connects_before ? track_before : track_after;
    const auto stub_r = base_metal.sheet_resistance_ohm * static_cast<double>(dx + dy) / base_width_dbu;
    return target_track.has_value() && exit_blocked_before_escape(*target_track) && std::isfinite(stub_r) && stub_r <= clearance.via_resistance;
  };
  return (from_terminal && escaped_from(wire.from, wire.to)) || (to_terminal && escaped_from(wire.to, wire.from));
}

auto constrainPhysicalGeometry(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const std::string& net_name,
                               std::vector<ClockWireSite>& published_sites, std::vector<ClockWireLeg>& published_wires, std::optional<double> wire_width_um,
                               const ClockWirePhysicalIndex* active_clock, bool legalize) -> std::optional<std::string>
{
  if (technology.dbu_per_um <= 0 || technology.horizontal_layer >= technology.layers.size() || technology.vertical_layer >= technology.layers.size())
    return "layered_physical_technology_invalid";
  const auto base_low = std::min(technology.horizontal_layer, technology.vertical_layer);
  const auto base_high = std::max(technology.horizontal_layer, technology.vertical_layer);
  using LayerSpan = std::pair<std::size_t, std::size_t>;
  std::vector<LayerSpan> spans(published_sites.size(), {base_low, base_high});
  std::set<std::size_t> used_layers{base_low, base_high};
  for (const auto& wire : published_wires) {
    if (wire.from >= spans.size() || wire.to >= spans.size())
      return "layered_physical_wire_endpoint_invalid";
    if (wire.layer >= technology.layers.size())
      return "layered_physical_wire_layer_invalid";
    used_layers.insert(wire.layer);
  }
  std::vector<int64_t> widths(technology.layers.size());
  for (const auto layer : used_layers) {
    const auto width = FastStaClockWire::wireWidthDbu(technology, layer, wire_width_um);
    if (!std::isfinite(width) || width <= 0 || width > std::numeric_limits<int32_t>::max())
      return "layered_physical_wire_width_invalid";
    widths[layer] = std::llround(width);
    if (widths[layer] <= 0)
      return "layered_physical_wire_width_below_dbu";
  }
  auto sites = published_sites;
  auto wires = published_wires;
  if (legalize && !legalizeVirtualSites(technology, fixed, active_clock, net_name, widths, sites, wires))
    return "layered_physical_geometry_invalid";
  spans.assign(sites.size(), {base_low, base_high});
  const auto blocked = [&](std::size_t layer, const ClockWireRect& rectangle) -> bool {
    const auto id = technology.layers[layer].id;
    return fixed.overlaps(id, rectangle, net_name) || (active_clock != nullptr && active_clock->overlaps(id, rectangle, net_name));
  };
  std::vector<std::set<std::size_t>> wire_constraints(wires.size()), via_constraints(sites.size());
  std::vector<std::map<std::size_t, std::vector<FastStaPoint>>> paths(wires.size());
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& wire = wires[i];
    for (const auto endpoint : {wire.from, wire.to}) {
      auto& [low, high] = spans[endpoint];
      low = std::min(low, wire.layer);
      high = std::max(high, wire.layer);
    }
    const auto a = sites[wire.from].point, b = sites[wire.to].point;
    const auto check = [&](std::size_t layer) -> void {
      const auto w = widths[layer];
      if (blocked(layer, wireRectangle(a, b, w))) {
        wire_constraints[i].insert(layer);
        if (layer == technology.horizontal_layer || layer == technology.vertical_layer) {
          if (const auto path = parallelDetour(technology, fixed, active_clock, net_name, layer, a, b, w, blocked); path)
            paths[i].emplace(layer, *path);
        }
      }
    };
    if (wire.fixed_layer && wire.layer != technology.horizontal_layer && wire.layer != technology.vertical_layer) {
      const auto margin = ClockWireSpacingMargin(technology.layers[wire.layer], static_cast<double>(widths[wire.layer]));
      if (blocked(wire.layer, wireRectangle(a, b, margin)))
        wire_constraints[i].insert(wire.layer);
    } else {
      check(technology.horizontal_layer);
      check(technology.vertical_layer);
    }
  }
  for (std::size_t i = 0; i < sites.size(); ++i) {
    const auto& site = sites[i];
    auto [low, high] = spans[i];
    for (const auto& terminal : site.terminals) {
      low = std::min(low, terminal.layer);
      high = std::max(high, terminal.layer);
    }
    if (high >= technology.layers.size())
      return "layered_physical_terminal_layer_invalid";
    for (auto via = low; via < high; ++via) {
      if (via >= technology.vias.size())
        continue;
      const auto& entry = technology.vias[via];
      if (!entry.has_value())
        continue;  // The existing assignment boundary reports missing via R.
      const auto& connection = entry.value();
      for (const auto& [layer, metal] : {std::pair{via, &connection.bottom_metal}, std::pair{via + 1, &connection.top_metal}}) {
        for (const auto& r : *metal) {
          if (blocked(layer, placedEnclosure(site.point, r)))
            via_constraints[i].insert(via);
        }
      }
    }
  }
  std::vector<bool> pin_escapes(wires.size(), false);
  std::optional<WireClearance> escape_clearance;
  std::vector<std::vector<std::size_t>> escape_adjacent;
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& wire = wires[i];
    if (sites[wire.from].terminals.empty() && sites[wire.to].terminals.empty())
      continue;
    const auto a = sites[wire.from].point;
    const auto b = sites[wire.to].point;
    const auto dx = std::abs(static_cast<int64_t>(a.x_dbu) - b.x_dbu);
    const auto dy = std::abs(static_cast<int64_t>(a.y_dbu) - b.y_dbu);
    if ((dx == 0) == (dy == 0))
      continue;
    const bool vertical = dx == 0;
    const auto& base_metal = technology.layers[vertical ? technology.vertical_layer : technology.horizontal_layer];
    const int64_t coord = vertical ? a.x_dbu : a.y_dbu;
    if (FastStaClockWire::nearestTrack(base_metal, vertical, coord, coord, coord).has_value())
      continue;
    if (!escape_clearance) {
      escape_clearance = wireClearance(technology, wire_width_um);
      if (!escape_clearance)
        break;
      escape_adjacent.resize(sites.size());
      for (const auto& edge : wires) {
        escape_adjacent[edge.from].push_back(edge.to);
        escape_adjacent[edge.to].push_back(edge.from);
      }
    }
    pin_escapes[i] = isCertifiedPinAccessEscape(technology, fixed, active_clock, net_name, wire_width_um, *escape_clearance, widths, sites, via_constraints,
                                                escape_adjacent, wire);
  }
  for (std::size_t i = 0; i < wires.size(); ++i) {
    wires[i].blocked_layers = std::move(wire_constraints[i]);
    wires[i].layer_paths = std::move(paths[i]);
    wires[i].pin_access_escape = pin_escapes[i];
  }
  for (std::size_t i = 0; i < sites.size(); ++i)
    sites[i].blocked_vias = std::move(via_constraints[i]);
  published_sites = std::move(sites);
  published_wires = std::move(wires);
  return std::nullopt;
}
auto repairPhysicalAssignment(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const ClockWirePhysicalIndex* active_clock,
                              const std::string& net_name, std::optional<double> wire_width_um, std::vector<ClockWireSite>& sites,
                              std::vector<ClockWireLeg>& wires) -> bool
{
  // A blocked landing may still have a legal short escape on the terminal
  // layer. Try two complete local assignments, never a Cartesian product of
  // per-site alternatives, and publish only after the normal physical gate.
  bool repaired = false;
  for (const auto layer : {technology.horizontal_layer, technology.vertical_layer}) {
    auto alternative_sites = sites;
    auto alternative_wires = wires;
    if (!addViaEscapes(technology, fixed, active_clock, net_name, wire_width_um, layer, alternative_sites, alternative_wires))
      continue;
    if (FastStaClockWire::constrainPhysicalMetal(technology, fixed, net_name, alternative_sites, alternative_wires, wire_width_um, active_clock)
        || FastStaClockWire::assignLayers(technology, alternative_sites, alternative_wires, wire_width_um))
      continue;
    sites = std::move(alternative_sites);
    wires = std::move(alternative_wires);
    repaired = true;
    break;
  }
  if (!repaired) {
    // Long obstacle detours need real preferred-direction legs and vias.
    // They cannot be priced as oversized same-layer access jogs. Try two
    // complete families; this is not a product of per-branch alternatives.
    for (const bool reverse_choices : {false, true}) {
      auto alternative_sites = sites;
      auto alternative_wires = wires;
      if (!addPreferredDetours(technology, fixed, active_clock, net_name, wire_width_um, reverse_choices, alternative_sites, alternative_wires)
          || FastStaClockWire::constrainPhysicalMetal(technology, fixed, net_name, alternative_sites, alternative_wires, wire_width_um, active_clock)
          || FastStaClockWire::assignLayers(technology, alternative_sites, alternative_wires, wire_width_um))
        continue;
      sites = std::move(alternative_sites);
      wires = std::move(alternative_wires);
      repaired = true;
      break;
    }
  }
  if (!repaired) {
    // A virtual junction can remain centerline-clear while its complete
    // layer/via DP has no finite state. Relocate only such a junction to a
    // physically available track and rerun both physical gates.
    auto alternative_sites = sites;
    auto alternative_wires = wires;
    if (repairVirtualAssignment(technology, fixed, active_clock, net_name, wire_width_um, alternative_sites, alternative_wires)) {
      sites = std::move(alternative_sites);
      wires = std::move(alternative_wires);
      repaired = true;
    }
  }
  return repaired;
}
auto assignedResistance(const ClockWireTechnology& technology, const std::vector<ClockWireSite>& sites, const std::vector<ClockWireLeg>& wires,
                        std::optional<double> wire_width_um) -> double
{
  double resistance = 0.0;
  for (const auto& wire : wires) {
    auto length = distance(sites[wire.from].point, sites[wire.to].point);
    if (const auto path = wire.layer_paths.find(wire.layer); path != wire.layer_paths.end()) {
      length = 0;
      for (std::size_t i = 1; i < path->second.size(); ++i) {
        length += distance(path->second[i - 1], path->second[i]);
      }
    }
    resistance += technology.layers[wire.layer].sheet_resistance_ohm * static_cast<double>(length)
                  / FastStaClockWire::wireWidthDbu(technology, wire.layer, wire_width_um);
  }
  for (const auto& site : sites) {
    if (!site.layers.empty()) {
      resistance += FastStaClockWire::stackResistance(technology, *site.layers.begin(), *site.layers.rbegin());
    }
  }
  return resistance;
}

}  // namespace

auto FastStaClockWire::reusePhysicalEnvironment(FastStaContext& context, const FastStaContext& previous, const std::unordered_set<std::string>& dirty_nets)
    -> void
{
  const auto& cached = previous.clock_wire_physical_environment;
  if (!cached || context.wrapper != previous.wrapper || context.clock_wire_technology != previous.clock_wire_technology
      || context.clock_wire_occupancy != previous.clock_wire_occupancy || context.wire_width_um != previous.wire_width_um) {
    return;
  }
  for (const auto& name : dirty_nets) {
    std::vector<FastStaClockWirePhysicalEnvironment::Terminal> terminals;
    if (const auto found = context.net_id_by_name.find(name); found != context.net_id_by_name.end()) {
      const auto& net = context.nets[found->second];
      const auto record = [&](FastStaNodeId id) -> void {
        const auto& node = context.nodes[id];
        const bool buffer = node.kind == FastStaNodeKind::kBufferInput || node.kind == FastStaNodeKind::kBufferOutput;
        if (cached->movable_instances.contains(node.instName()) || (buffer && !cached->hard_instances.contains(node.instName()))) {
          return;
        }
        terminals.push_back({node.name(), node.cellMaster(), node.location, node.physical_orientation});
      };
      record(net.driver_node_id);
      for (const auto load : context.netLoads(net)) {
        record(load);
      }
    }
    const auto prior = cached->terminals_by_net.find(name);
    if (prior == cached->terminals_by_net.end() ? !terminals.empty() : !std::ranges::is_permutation(terminals, prior->second)) {
      return;
    }
  }
  context.clock_wire_physical_environment = cached;
}

auto FastStaClockWire::preparePhysicalEnvironment(FastStaContext& context, const ClockWireTechnology& technology) -> std::optional<std::string>
{
  return buildPhysicalEnvironment(context, technology);
}

auto FastStaClockWire::assignPhysicalLayers(FastStaContext& context, const FastStaNet& net, const ClockWireTechnology& technology,
                                            std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires) -> std::optional<std::string>
{
  if (const auto failure = preparePhysicalEnvironment(context, technology); failure)
    return failure;
  const auto& environment = *context.clock_wire_physical_environment;
  return assignPhysicalLayers(technology, *environment.fixed, net.name(), sites, wires, context.wire_width_um, environment.active_clock.get());
}

auto FastStaClockWire::assignPhysicalLayers(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const std::string& net_name,
                                            std::vector<ClockWireSite>& published_sites, std::vector<ClockWireLeg>& published_wires,
                                            std::optional<double> wire_width_um, const ClockWirePhysicalIndex* active_clock) -> std::optional<std::string>
{
  auto sites = published_sites;
  auto wires = published_wires;
  if (const auto failure = constrainPhysicalMetal(technology, fixed, net_name, sites, wires, wire_width_um, active_clock); failure)
    return failure;
  const UpperLayerRouting routing(technology, fixed, active_clock, net_name, wire_width_um);
  if (technology.layers.size() > 2
      && std::ranges::any_of(wires, [](const auto& wire) -> bool { return !wire.fixed_layer && wire.blocked_layers.contains(wire.layer); })) {
    auto promoted_sites = sites;
    auto promoted_wires = wires;
    bool axial_escape = false;
    if (promoteBlockedLegs(technology, routing, promoted_sites, promoted_wires, axial_escape)
        && !constrainPhysicalGeometry(technology, fixed, net_name, promoted_sites, promoted_wires, wire_width_um, active_clock, false)
        && (!assignLayers(technology, promoted_sites, promoted_wires, wire_width_um)
            || repairPhysicalAssignment(technology, fixed, active_clock, net_name, wire_width_um, promoted_sites, promoted_wires))) {
      if (!axial_escape) {
        published_sites = std::move(promoted_sites);
        published_wires = std::move(promoted_wires);
        return std::nullopt;
      }
      if ((!assignLayers(technology, sites, wires, wire_width_um)
           || repairPhysicalAssignment(technology, fixed, active_clock, net_name, wire_width_um, sites, wires))
          && assignedResistance(technology, sites, wires, wire_width_um) <= assignedResistance(technology, promoted_sites, promoted_wires, wire_width_um)) {
        published_sites = std::move(sites);
        published_wires = std::move(wires);
      } else {
        published_sites = std::move(promoted_sites);
        published_wires = std::move(promoted_wires);
      }
      return std::nullopt;
    }
  }
  if (const auto failure = assignLayers(technology, sites, wires, wire_width_um);
      failure && !repairPhysicalAssignment(technology, fixed, active_clock, net_name, wire_width_um, sites, wires)) {
    // A terminal can reach a remote via landing along its own metal even
    // when the configured routing pair cannot leave the pin.
    if (technology.layers.size() <= 2U || !escapeBlockedLegs(routing, sites, wires)
        || constrainPhysicalGeometry(technology, fixed, net_name, sites, wires, wire_width_um, active_clock, false)
        || assignLayers(technology, sites, wires, wire_width_um)) {
      return failure;
    }
  }
  published_sites = std::move(sites);
  published_wires = std::move(wires);
  return std::nullopt;
}

auto FastStaClockWire::constrainPhysicalMetal(FastStaContext& context, const FastStaNet& net, const ClockWireTechnology& technology,
                                              std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires) -> std::optional<std::string>
{
  if (const auto failure = preparePhysicalEnvironment(context, technology); failure)
    return failure;
  const auto& environment = *context.clock_wire_physical_environment;
  return constrainPhysicalMetal(technology, *environment.fixed, net.name(), sites, wires, context.wire_width_um, environment.active_clock.get());
}

auto FastStaClockWire::constrainPhysicalMetal(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const std::string& net_name,
                                              std::vector<ClockWireSite>& published_sites, std::vector<ClockWireLeg>& published_wires,
                                              std::optional<double> wire_width_um, const ClockWirePhysicalIndex* active_clock) -> std::optional<std::string>
{
  return constrainPhysicalGeometry(technology, fixed, net_name, published_sites, published_wires, wire_width_um, active_clock, true);
}
auto FastStaClockWire::realizePhysicalPaths(std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires) -> std::optional<std::string>
{
  auto expanded_sites = sites;
  std::vector<ClockWireLeg> expanded_wires;
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& wire = wires[i];
    const auto found = wire.layer_paths.find(wire.layer);
    if (found == wire.layer_paths.end()) {
      expanded_wires.push_back(wire);
      continue;
    }
    const auto& path = found->second;
    if (path.size() < 2 || wire.from >= sites.size() || wire.to >= sites.size() || path.front().x_dbu != sites[wire.from].point.x_dbu
        || path.front().y_dbu != sites[wire.from].point.y_dbu || path.back().x_dbu != sites[wire.to].point.x_dbu
        || path.back().y_dbu != sites[wire.to].point.y_dbu)
      return "layered_detour_endpoints_invalid";
    auto from = wire.from;
    for (std::size_t j = 1; j < path.size(); ++j) {
      const auto a = path[j - 1], b = path[j];
      if (a.x_dbu != b.x_dbu && a.y_dbu != b.y_dbu)
        return "layered_detour_not_rectilinear";
      const auto to = j + 1 == path.size() ? wire.to : expanded_sites.size();
      if (to == expanded_sites.size())
        expanded_sites.push_back({sites[wire.from].name + "@track" + std::to_string(i) + ':' + std::to_string(j), b, {wire.layer}, {}, {}});
      expanded_wires.push_back({from, to, wire.layer, true, {}, {}});
      from = to;
    }
  }
  sites = std::move(expanded_sites);
  wires = std::move(expanded_wires);
  return std::nullopt;
}
}  // namespace icts
