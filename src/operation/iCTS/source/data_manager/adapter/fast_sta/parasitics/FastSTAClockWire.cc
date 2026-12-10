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
/** @file FastSTAClockWire.cc
 *  @brief Directional expansion of owned clock geometry into a layered RC tree.
 */
#include "FastSTAClockWire.hh"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockState.hh"
#include "io/Wrapper.hh"
#include "wire/ClockWireGeometry.hh"

namespace icts {
namespace {
using Layers = std::set<std::size_t>;
using Wire = ClockWireLeg;
using Site = ClockWireSite;

auto span(const Layers& layers) -> std::size_t
{
  return layers.empty() ? 0 : *layers.rbegin() - *layers.begin();
}

auto addingLayer(const Layers& layers, std::size_t layer) -> std::size_t
{
  if (layers.empty())
    return 0;
  return std::max(*layers.rbegin(), layer) - std::min(*layers.begin(), layer) - span(layers);
}

class Expansion
{
 public:
  Expansion(const ClockWireTechnology& technology, const std::vector<Site>& sites, std::optional<double> width)
      : _technology(&technology), _sites(sites), _wire_width(width), _nodes(sites.size())
  {
  }
  auto build(const std::vector<Wire>& wires, FastStaNodeId driver, const ClockWireOccupancyMap* occupancy) -> std::optional<std::string>
  {
    for (std::size_t i = 0; i < _sites.size(); ++i) {
      if (const auto failure = junction(i); failure)
        return failure;
    }
    for (const auto& wire : wires) {
      if (const auto failure = appendWire(wire); failure)
        return failure;
    }
    for (std::size_t i = 0; i < _sites.size(); ++i) {
      for (const auto& terminal : _sites[i].terminals) {
        const auto id = _nodes[i].at(terminal.layer);
        auto& node = result.rc_nodes[id];
        node.editDetails().terminals.push_back(terminal.node);
        if (node.terminal_node_id == kInvalidFastStaNodeId)
          node.terminal_node_id = terminal.node;
        if (terminal.node == driver)
          result.setRootRcNodeId(id);
      }
    }
    if (result.rootRcNodeId() == kInvalidFastStaRcNodeId)
      return "layered_driver_missing";
    if (!FastStaClockWire::canonicalizePhysicalTree(result))
      return "layered_physical_tree_union_invalid";
    if (const auto failure = buildMetal(); failure)
      return failure;
    if (!FastStaClockWire::assignMetalCapacitance(*_technology, _metal, result, occupancy))
      return "layered_metal_capacitance_invalid";
    return std::nullopt;
  }
  FastStaNetParasitic result;

 private:
  auto node(std::size_t site, std::size_t layer) -> FastStaRcNodeId
  {
    auto& ids = _nodes[site];
    if (const auto found = ids.find(layer); found != ids.end())
      return found->second;
    const auto id = result.rc_nodes.size();
    FastStaRcNode value;
    value.editDetails().name = _sites[site].name + '#' + _technology->layers[layer].name;
    value.location = _sites[site].point;
    value.editDetails().routing_layer = static_cast<int>(layer);
    result.rc_nodes.push_back(std::move(value));
    ids.emplace(layer, id);
    return id;
  }
  auto junction(std::size_t site) -> std::optional<std::string>
  {
    const auto& layers = _sites[site].layers;
    if (layers.empty())
      return "layered_junction_without_layer";
    for (auto layer = *layers.begin(); layer < *layers.rbegin(); ++layer) {
      if (layer >= _technology->vias.size())
        return "layered_via_unavailable:" + _technology->layers[layer].name;
      const auto& connection = _technology->vias[layer];
      if (!connection.has_value())
        return "layered_via_unavailable:" + _technology->layers[layer].name;
      const auto& via = connection.value();
      FastStaRcEdge value;
      value.from = node(site, layer);
      value.to = node(site, layer + 1);
      value.resistance_ohm = via.resistance_ohm;
      result.rc_edges.push_back(value);
    }
    (void) node(site, *layers.begin());
    return std::nullopt;
  }
  auto appendWire(const Wire& wire) -> std::optional<std::string>
  {
    const auto a = _sites[wire.from].point;
    const auto b = _sites[wire.to].point;
    const auto dx = std::abs(static_cast<int64_t>(a.x_dbu) - b.x_dbu);
    const auto dy = std::abs(static_cast<int64_t>(a.y_dbu) - b.y_dbu);
    if (dx != 0 && dy != 0)
      return "layered_nonrectilinear_wire";
    const auto& layer = _technology->layers[wire.layer];
    const auto width = FastStaClockWire::wireWidthDbu(*_technology, wire.layer, _wire_width);
    if (!std::isfinite(width) || width <= 0 || width > std::numeric_limits<int32_t>::max())
      return "layered_width_invalid";
    if (std::llround(width) <= 0)
      return "layered_width_below_dbu";
    FastStaRcEdge value;
    value.from = node(wire.from, wire.layer);
    value.to = node(wire.to, wire.layer);
    value.resistance_ohm = layer.sheet_resistance_ohm * static_cast<double>(dx + dy) / width;
    result.rc_edges.push_back(value);
    return std::nullopt;
  }
  auto buildMetal() -> std::optional<std::string>
  {
    for (std::size_t edge = 0; edge < result.rc_edges.size(); ++edge) {
      const auto& wire = result.rc_edges[edge];
      const auto& a = result.rc_nodes[wire.from];
      const auto& b = result.rc_nodes[wire.to];
      if (a.location.x_dbu == b.location.x_dbu && a.location.y_dbu == b.location.y_dbu) {
        const auto low = static_cast<std::size_t>(std::min(a.details().routing_layer, b.details().routing_layer));
        if (std::abs(a.details().routing_layer - b.details().routing_layer) != 1 || low >= _technology->vias.size())
          return "layered_canonical_via_invalid";
        const auto& connection = _technology->vias[low];
        if (!connection.has_value())
          return "layered_canonical_via_invalid";
        const auto& via = connection.value();
        for (const auto& [layer, metal] : {std::pair{low, &via.bottom_metal}, std::pair{low + 1, &via.top_metal}}) {
          for (const auto& r : *metal)
            _metal.push_back({edge,
                              layer,
                              {2LL * a.location.x_dbu + 2 * r.xmin, 2LL * a.location.y_dbu + 2 * r.ymin, 2LL * a.location.x_dbu + 2 * r.xmax,
                               2LL * a.location.y_dbu + 2 * r.ymax}});
        }
      } else {
        if (a.details().routing_layer != b.details().routing_layer || a.details().routing_layer < 0
            || static_cast<std::size_t>(a.details().routing_layer) >= _technology->layers.size())
          return "layered_canonical_wire_layer_invalid";
        const auto layer = static_cast<std::size_t>(a.details().routing_layer);
        const auto width = FastStaClockWire::wireWidthDbu(*_technology, layer, _wire_width);
        const auto w = static_cast<int64_t>(std::llround(width));
        if (w <= 0)
          return "layered_canonical_wire_width_invalid";
        _metal.push_back({edge,
                          layer,
                          {2LL * std::min(a.location.x_dbu, b.location.x_dbu) - w, 2LL * std::min(a.location.y_dbu, b.location.y_dbu) - w,
                           2LL * std::max(a.location.x_dbu, b.location.x_dbu) + w, 2LL * std::max(a.location.y_dbu, b.location.y_dbu) + w}});
      }
    }
    return std::nullopt;
  }
  const ClockWireTechnology* _technology;
  std::span<const Site> _sites;
  std::optional<double> _wire_width;
  std::vector<std::map<std::size_t, FastStaRcNodeId>> _nodes;
  std::vector<ClockWireMetal> _metal;
};
}  // namespace

auto FastStaClockWire::wireWidthDbu(const ClockWireTechnology& technology, std::size_t layer, std::optional<double> width_um) -> double
{
  return ClockWireWidthDbu(technology, layer, width_um);
}

auto FastStaClockWire::prepareTechnology(FastStaContext& context) -> std::optional<std::string>
{
  if (context.wrapper == nullptr || context.dbu_per_um <= 0)
    return "layered_environment_unavailable";
  if (!context.clock_wire_technology) {
    auto technology = context.wrapper->queryClockWireTechnology(context.routing_layer, context.clock_layers);
    // A complete layered stack is optional.  ClusterInputPrep and the route
    // estimator already use the configured-layer affine RC model when a Tech
    // LEF omits RC on unrelated layers.  Keep that same authority here and
    // let the caller retain the segment RC graph instead of turning a valid
    // clock route into a CP1 input error.
    if (technology && technology->dbu_per_um == context.dbu_per_um) {
      context.clock_wire_technology = std::make_shared<const ClockWireTechnology>(std::move(*technology));
    } else {
      return std::nullopt;
    }
  }
  const auto& technology = *context.clock_wire_technology;
  if (!context.clock_wire_occupancy) {
    context.clock_wire_occupancy = context.wrapper->queryClockWireOccupancy(technology);
  }
  return std::nullopt;
}

auto FastStaClockWire::expand(FastStaContext& context, FastStaNet& net) -> std::optional<std::string>
{
  if (context.clock_pin_access_batch.empty()) {
    if (const auto failure = prepareTechnology(context); failure) {
      return failure;
    }
  }
  // No complete physical stack means that the net was already built from the
  // configured affine segment model.  There is no layered expansion to do.
  if (!context.clock_wire_technology) {
    return std::nullopt;
  }
  const auto& technology = *context.clock_wire_technology;
  std::vector<Site> sites;
  sites.reserve(net.parasitic().rc_nodes.size() + net.parasitic().rc_edges.size());
  for (const auto& raw : net.parasitic().rc_nodes) {
    const auto x = nearestTrack(technology.layers[technology.vertical_layer], true, raw.location.x_dbu, std::numeric_limits<int>::min(),
                                std::numeric_limits<int>::max());
    const auto y = nearestTrack(technology.layers[technology.horizontal_layer], false, raw.location.y_dbu, std::numeric_limits<int>::min(),
                                std::numeric_limits<int>::max());
    if (!x || !y)
      return "layered_preferred_tracks_unavailable";
    sites.push_back({net.name() + "@site" + std::to_string(sites.size()), {static_cast<int>(*x), static_cast<int>(*y)}, {}, {}, {}});
  }
  std::vector<Wire> wires;
  for (const auto& edge : net.parasitic().rc_edges) {
    const auto a = sites.at(edge.from).point;
    const auto b = sites.at(edge.to).point;
    if (a.x_dbu != b.x_dbu && a.y_dbu != b.y_dbu)
      continue;
    const auto layer = a.y_dbu == b.y_dbu ? technology.horizontal_layer : technology.vertical_layer;
    sites[edge.from].layers.insert(layer);
    sites[edge.to].layers.insert(layer);
    wires.push_back({edge.from, edge.to, layer, false, {}, {}});
  }
  for (std::size_t i = 0; i < net.parasitic().rc_nodes.size(); ++i) {
    const auto& raw = net.parasitic().rc_nodes[i];
    auto terminals = raw.details().terminals;
    if (raw.terminal_node_id != kInvalidFastStaNodeId && std::ranges::find(terminals, raw.terminal_node_id) == terminals.end())
      terminals.push_back(raw.terminal_node_id);
    for (const auto terminal : terminals) {
      const auto access = pinAccess(context, technology, terminal, sites[i].layers);
      if (!access)
        return "layered_pin_access_unavailable:" + context.nodes[terminal].name();
      sites[i].layers.insert(access->layer);
      sites[i].terminals.push_back(*access);
    }
  }
  for (const auto& edge : net.parasitic().rc_edges) {
    const auto a = sites[edge.from].point;
    const auto b = sites[edge.to].point;
    if (a.x_dbu == b.x_dbu || a.y_dbu == b.y_dbu)
      continue;
    const auto h = technology.horizontal_layer;
    const auto v = technology.vertical_layer;
    const auto hv = addingLayer(sites[edge.from].layers, h) + addingLayer(sites[edge.to].layers, v);
    const auto vh = addingLayer(sites[edge.from].layers, v) + addingLayer(sites[edge.to].layers, h);
    const auto first = hv <= vh ? h : v;
    const auto second = hv <= vh ? v : h;
    const auto bend = sites.size();
    sites.push_back(
        {net.name() + "@bend" + std::to_string(bend), first == h ? FastStaPoint{b.x_dbu, a.y_dbu} : FastStaPoint{a.x_dbu, b.y_dbu}, {first, second}, {}, {}});
    sites[edge.from].layers.insert(first);
    sites[edge.to].layers.insert(second);
    wires.push_back({edge.from, bend, first, false, {}, {}});
    wires.push_back({bend, edge.to, second, false, {}, {}});
  }
  if (const auto failure = attachPinAccess(context, technology, sites, wires); failure)
    return failure;
  if (const auto failure = assignPhysicalLayers(context, net, technology, sites, wires); failure)
    return failure;
  if (const auto failure = realizePhysicalPaths(sites, wires); failure)
    return failure;
  Expansion expansion(technology, sites, context.wire_width_um);
  if (const auto failure = expansion.build(wires, net.driver_node_id, context.clock_wire_occupancy.get()); failure)
    return failure;
  net.editParasitic() = std::move(expansion.result);
  return std::nullopt;
}
}  // namespace icts
