// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <unordered_map>

#include "Database.hpp"
#include "ProcessBinding.hpp"
#include "ircx/process/Geometry.hpp"

namespace ircx {

// Wire indices connect the two facing walls across net and special-net boundaries.
class TopologyWires
{
 public:
  TopologyWires(Database& database, const CornerData& corner, double unit)
      : _database(database), _corner(corner), _unit(unit)
  {
    for (auto& edge : database.get_topo_pool().get_edge_pool())
      if (edge.get_is_wire()) include(&edge);
  }

  std::size_t index(const TopoEdge* edge) const { return _indices.at(edge); }

  // An adjacent special wire can itself have neighbors needed in a later stage.
  void addSpan(std::size_t index, int32_t start, int32_t end, TopoEdge* lower, TopoEdge* upper)
  {
    const auto low = include(lower), high = include(upper);
    inputs[index].spans.push_back({start * _unit, end * _unit, low, high});
  }

  process::WireGeometryQuery drawnQuery(std::size_t i, const process::WireGeometrySpan& span) const
  {
    const auto& wire = inputs[i];
    auto gap = [&](std::size_t neighbor, bool lower) {
      if (neighbor == process::kNoWireNeighbor) return -1.0;
      const auto& other = inputs[neighbor];
      const double distance = lower ? wire.center - other.center : other.center - wire.center;
      return std::max(0.0, distance - (wire.width + other.width) / 2);
    };
    return {wire.width, gap(span.lower_neighbor, true), gap(span.upper_neighbor, false)};
  }

  std::vector<TopoEdge*> edges;
  std::vector<process::WireGeometryInput> inputs;

 private:
  std::size_t include(TopoEdge* edge)
  {
    if (!edge || !edge->get_is_wire()) return process::kNoWireNeighbor;
    const auto existing = _indices.find(edge);
    if (existing != _indices.end()) return existing->second;
    const auto* conductor = findProcessConductor(_corner, _database.get_layer_table(), edge->get_layer_idx());
    if (!conductor) return process::kNoWireNeighbor;
    const auto& shape = edge->get_shape();
    const int32_t lower = edge->get_line_segment().get_is_horizontal() ? gtl::yl(shape) : gtl::xl(shape);
    const auto index = inputs.size();
    _indices.emplace(edge, index);
    edges.push_back(edge);
    const std::size_t owner = (std::size_t(edge->get_is_special_net()) << 32) | std::uint32_t(edge->get_net_idx());
    inputs.push_back({conductor, (lower + edge->get_width() * .5) * _unit, edge->get_width() * _unit, {}, owner});
    return index;
  }

  Database& _database;
  const CornerData& _corner;
  double _unit;
  std::unordered_map<const TopoEdge*, std::size_t> _indices;
};
}  // namespace ircx
