// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <array>
#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "TopoEdge.hpp"
#include "TopoNode.hpp"
#include "ViaEnclosureConnections.hpp"

namespace ircx {
namespace offset_pin_via {

namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
namespace gtl = boost::polygon;

struct Bounds
{
  int32_t left, bottom, right, top;

  bool contains(const GTLPointInt& p) const { return left <= p.x() && p.x() <= right && bottom <= p.y() && p.y() <= top; }
  bool hasArea() const { return left < right && bottom < top; }
  bool hasContact() const { return left <= right && bottom <= top && (left < right || bottom < top); }
};

inline Bounds bounds(const GTLRectInt& rect)
{
  return {gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect)};
}

inline Bounds intersection(const Bounds& a, const Bounds& b)
{
  return {std::max(a.left, b.left), std::max(a.bottom, b.bottom), std::min(a.right, b.right), std::min(a.top, b.top)};
}

struct Line
{
  int32_t layer;
  GTLPointInt a, b;
  bool wire = false;

  Bounds bounds() const { return {std::min(a.x(), b.x()), std::min(a.y(), b.y()), std::max(a.x(), b.x()), std::max(a.y(), b.y())}; }
  bool isPoint() const { return a == b; }
  bool hasEndpoint(const GTLPointInt& p) const { return a == p || b == p; }
};

struct Enclosure
{
  int32_t layer;
  GTLPointInt center;
  Bounds shape;
};

using SpatialPoint = bg::model::point<int32_t, 2, bg::cs::cartesian>;
using SpatialBox = bg::model::box<SpatialPoint>;
using SpatialValue = std::pair<SpatialBox, std::size_t>;
using SpatialTree = bgi::rtree<SpatialValue, bgi::quadratic<16>>;
using LayerIndexes = std::map<int32_t, SpatialTree>;

inline SpatialBox box(const Bounds& r)
{
  return {SpatialPoint(r.left, r.bottom), SpatialPoint(r.right, r.top)};
}

template <class Item, class Shape>
LayerIndexes makeIndexes(const std::vector<Item>& items, Shape shape)
{
  std::map<int32_t, std::vector<SpatialValue>> layers;
  for (std::size_t i = 0; i < items.size(); ++i)
    layers[items[i].layer].emplace_back(box(shape(items[i])), i);
  LayerIndexes result;
  for (const auto& [layer, values] : layers)
    result.emplace(layer, SpatialTree(values.begin(), values.end()));
  return result;
}

struct Leg
{
  Line line;
  via_enclosure::Interval transverse;

  Segment toSegment() const
  {
    const bool horizontal = line.a.y() == line.b.y();
    const auto [lo, hi] = std::minmax({horizontal ? line.a.x() : line.a.y(), horizontal ? line.b.x() : line.b.y()});
    const auto lateral = horizontal ? line.a.y() : line.a.x();
    return via_enclosure::makeBridge({line.layer, horizontal, lateral}, lo, hi, transverse);
  }
};

using Path = std::array<Leg, 2>;

inline std::optional<GTLPointInt> advanceAlongWire(const Line& stem, const SpatialTree& index,
                                                 const std::vector<Line>& existing)
{
  const bool horizontal = stem.a.y() == stem.b.y();
  const auto axial = [horizontal](const GTLPointInt& p) { return horizontal ? p.x() : p.y(); };
  const auto lateral = [horizontal](const GTLPointInt& p) { return horizontal ? p.y() : p.x(); };
  const int64_t sign = axial(stem.b) < axial(stem.a) ? -1 : 1;
  const auto remaining = [&](const GTLPointInt& p) { return sign * (static_cast<int64_t>(axial(stem.b)) - axial(p)); };
  GTLPointInt frontier = stem.a;
  while (remaining(frontier) > 0) {
    GTLPointInt next = frontier;
    const auto candidates = bgi::intersects(box({frontier.x(), frontier.y(), frontier.x(), frontier.y()}));
    for (auto it = index.qbegin(candidates); it != index.qend(); ++it) {
      const auto& line = existing[it->second];
      if (!line.wire || !line.hasEndpoint(frontier)) continue;
      const auto& far_end = line.a == frontier ? line.b : line.a;
      if (lateral(far_end) != lateral(frontier)) continue;
      if (remaining(far_end) < 0) return std::nullopt;  // The bend would split a represented wire.
      if (remaining(far_end) < remaining(next)) next = far_end;
    }
    if (next == frontier) break;
    frontier = next;
  }
  return frontier;
}

inline bool meetsExisting(const Line& line, const SpatialTree& index, const std::vector<Line>& existing)
{
  if (line.isPoint()) return false;
  const auto candidates = bgi::intersects(box(line.bounds()));
  for (auto it = index.qbegin(candidates); it != index.qend(); ++it) {
    const auto& other = existing[it->second];
    const auto overlap = intersection(line.bounds(), other.bounds());
    if (overlap.hasContact()) return true;
    const GTLPointInt point(overlap.left, overlap.bottom);
    if (!line.hasEndpoint(point) || !other.hasEndpoint(point)) return true;
  }
  return false;
}

inline std::optional<Path> makePath(const GTLPointInt& anchor, const Bounds& pin, const Enclosure& pad,
                                   const SpatialTree& index, const std::vector<Line>& existing)
{
  const auto common = intersection(pin, pad.shape);
  if (!common.hasContact() || anchor.x() == pad.center.x() || anchor.y() == pad.center.y()) return std::nullopt;
  const bool approach_x = pad.center.x() < pin.left || pin.right < pad.center.x();
  const bool approach_y = pad.center.y() < pin.bottom || pin.top < pad.center.y();
  if (approach_x == approach_y) return std::nullopt;
  if (approach_x ? common.bottom >= common.top : common.left >= common.right) return std::nullopt;
  const GTLPointInt bend(approach_x ? anchor.x() : pad.center.x(), approach_x ? pad.center.y() : anchor.y());
  const auto frontier = advanceAlongWire({pad.layer, anchor, bend}, index, existing);
  if (!frontier) return std::nullopt;

  const Line tap{pad.layer, pad.center, bend}, stem{pad.layer, *frontier, bend};
  if (meetsExisting(tap, index, existing) || meetsExisting(stem, index, existing)) return std::nullopt;

  return approach_x ? Path{{{tap, {common.bottom, common.top}}, {stem, {pin.left, pin.right}}}}
                    : Path{{{tap, {common.left, common.right}}, {stem, {pin.bottom, pin.top}}}};
}

inline std::vector<Segment> uncontestedSegments(const std::vector<Path>& paths)
{
  struct PathLine
  {
    int32_t layer;
    Bounds shape;
    std::size_t path;
  };
  std::vector<PathLine> lines;
  for (std::size_t i = 0; i < paths.size(); ++i) {
    for (const auto& leg : paths[i]) {
      if (!leg.line.isPoint()) lines.push_back({leg.line.layer, leg.line.bounds(), i});
    }
  }
  const auto indexes = makeIndexes(lines, [](const PathLine& entry) { return entry.shape; });
  std::vector<bool> contested(paths.size());
  for (const auto& entry : lines) {
    const auto& index = indexes.at(entry.layer);
    const auto candidates = bgi::intersects(box(entry.shape));
    for (auto it = index.qbegin(candidates); it != index.qend(); ++it) {
      const auto other = lines[it->second].path;
      if (entry.path == other) continue;
      contested[entry.path] = contested[other] = true;
    }
  }
  std::vector<Segment> result;
  for (std::size_t i = 0; i < paths.size(); ++i) {
    if (contested[i]) continue;
    for (const auto& leg : paths[i]) {
      if (!leg.line.isPoint()) result.push_back(leg.toSegment());
    }
  }
  return result;
}
}  // namespace offset_pin_via

// Reconstruct one unambiguous off-axis connection through the rectangular pin
// metal and its via enclosure. The edge endpoints are local indices into nodes.
inline std::vector<Segment> buildOffsetPinViaConnections(Net& net, std::span<TopoNode> nodes, std::span<const TopoEdge> edges)
{
  using namespace offset_pin_via;
  if (net.get_segment_list().empty() || net.get_via_list().empty()) return {};

  std::map<std::string_view, TopoNode*> terminals;
  for (auto& node : nodes) {
    if (!node.get_is_pin_node()) continue;
    const auto [it, inserted] = terminals.emplace(node.get_pin_name(), &node);
    if (!inserted) it->second = nullptr;
  }
  if (terminals.empty()) return {};

  std::vector<Enclosure> enclosures;
  for (auto& via : net.get_via_list()) {
    for (const auto* side : {&via.get_top_layer_shape(), &via.get_bottom_layer_shape()}) {
      const auto shape = bounds(side->get_shape());
      if (side->get_layer_idx() >= 0 && shape.hasArea() && shape.contains(via.get_point()))
        enclosures.push_back({side->get_layer_idx(), via.get_point(), shape});
    }
  }
  const auto pad_indexes = makeIndexes(enclosures, [](const Enclosure& pad) { return pad.shape; });
  std::vector<Line> existing;
  for (auto& node : nodes) {
    if (pad_indexes.contains(node.get_layer_idx()))
      existing.push_back({node.get_layer_idx(), node.get_point(), node.get_point()});
  }
  for (const auto& edge : edges) {
    if (!pad_indexes.contains(edge.get_layer_idx())) continue;
    const auto a = static_cast<std::size_t>(edge.get_start_node_idx());
    const auto b = static_cast<std::size_t>(edge.get_end_node_idx());
    if (a < nodes.size() && b < nodes.size())
      existing.push_back({edge.get_layer_idx(), nodes[a].get_point(), nodes[b].get_point(), edge.get_is_wire()});
  }
  const auto wire_indexes = makeIndexes(existing, [](const Line& line) { return line.bounds(); });

  std::vector<Path> paths;
  for (auto& pin : net.get_pin_list()) {
    const auto terminal = terminals.find(pin.get_pin_name());
    if (terminal == terminals.end() || !terminal->second) continue;
    auto& node = *terminal->second;
    const auto layer = node.get_layer_idx();
    const auto pads = pad_indexes.find(layer);
    if (pads == pad_indexes.end()) continue;
    const auto& wires = wire_indexes.at(layer);
    const auto& anchor = node.get_point();
    std::optional<Path> path;
    bool multiple = false;
    for (const auto& shape : pin.get_layer_shape_list()) {
      if (shape.get_layer_idx() != layer) continue;
      const auto rect = bounds(shape.get_shape());
      if (!rect.hasArea() || !rect.contains(anchor)) continue;
      const auto candidates = bgi::intersects(box(rect));
      for (auto it = pads->second.qbegin(candidates); it != pads->second.qend(); ++it) {
        const auto candidate = makePath(anchor, rect, enclosures[it->second], wires, existing);
        if (!candidate) continue;
        if (path) multiple = true;
        path = candidate;
      }
    }
    if (path && !multiple) paths.push_back(*path);
  }
  return uncontestedSegments(paths);
}
}  // namespace ircx
