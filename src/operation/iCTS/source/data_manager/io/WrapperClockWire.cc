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
/** @file WrapperClockWire.cc
 *  @brief Owned routing-layer, default-via and pin-access facts from the live LEF/DEF database.
 */
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CtsDesignSource.hh"
#include "Wrapper.hh"
#include "WrapperLayerCap.hh"
#include "design/Inst.hh"
#include "design/Pin.hh"

namespace icts {
namespace {

auto completeSignalRoute(const WrapperTimingNet& route, const ClockWireRect& bounds, std::size_t placed_pins) -> bool
{
  if (route.rc_segments.empty() || route.load_pins.size() + 1U != placed_pins) {
    return false;
  }
  const auto inside = [&](int32_t x, int32_t y) -> bool { return bounds.xmin <= x && x <= bounds.xmax && bounds.ymin <= y && y <= bounds.ymax; };
  int64_t remaining_length = route.total_wirelength_dbu;
  for (const auto& segment : route.rc_segments) {
    if (!inside(segment.begin_x_dbu, segment.begin_y_dbu) || !inside(segment.end_x_dbu, segment.end_y_dbu)) {
      return false;
    }
    const auto length
        = std::abs(static_cast<int64_t>(segment.end_x_dbu) - segment.begin_x_dbu) + std::abs(static_cast<int64_t>(segment.end_y_dbu) - segment.begin_y_dbu);
    if (length > remaining_length) {
      return false;
    }
    remaining_length -= length;
  }
  return remaining_length == 0;
}

auto metalArea(const ClockWireVia& via) -> long double
{
  long double result = 0;
  for (const auto* metal : {&via.bottom_metal, &via.top_metal}) {
    for (const auto& rect : *metal) {
      result += static_cast<long double>(rect.xmax - rect.xmin) * static_cast<long double>(rect.ymax - rect.ymin);
    }
  }
  return result;
}

auto metalDirectionPenalty(const std::vector<ClockWireRect>& metal, const ClockWireLayer& layer) -> int
{
  int result = 0;
  for (const auto& rect : metal) {
    const auto width = rect.xmax - rect.xmin;
    const auto height = rect.ymax - rect.ymin;
    result += static_cast<int>(layer.horizontal ? height > width : width > height);
  }
  return result;
}

}  // namespace

auto Wrapper::appendSignalNetBounds(const std::string& name, const WrapperTimingNet* route, std::vector<ClockWireRect>& signal_bounds) const -> void
{
  if (!_source || _clock_net_names.contains(name))
    return;
  const auto data = _source->querySignalBounds(name);
  if (!data)
    return;
  const auto& bounds = data->box;
  const auto placed_pins = data->placed;
  if (placed_pins < 2U || (bounds.xmin == bounds.xmax && bounds.ymin == bounds.ymax)) {
    return;
  }
  if (route == nullptr || placed_pins != data->total || !completeSignalRoute(*route, bounds, placed_pins)) {
    signal_bounds.push_back(bounds);
    return;
  }
  // Use the same directional wire demand as signal timing. A multi-pin
  // route can cross a tile more than once along either preferred axis.
  std::ranges::transform(route->rc_segments, std::back_inserter(signal_bounds), [](const auto& segment) -> ClockWireRect {
    return {std::min(segment.begin_x_dbu, segment.end_x_dbu), std::min(segment.begin_y_dbu, segment.end_y_dbu),
            std::max(segment.begin_x_dbu, segment.end_x_dbu), std::max(segment.begin_y_dbu, segment.end_y_dbu)};
  });
}

auto Wrapper::collectSignalNetBounds(const WrapperTimingGraph* signal_graph) const -> std::vector<ClockWireRect>
{
  if (!_source) {
    return {};
  }
  std::unordered_map<std::string_view, const WrapperTimingNet*> signal_routes;
  if (signal_graph != nullptr && signal_graph->complete()) {
    signal_routes.reserve(signal_graph->nets.size());
    for (const auto& net : signal_graph->nets) {
      signal_routes.emplace(net.net_name, &net);
    }
  }
  std::vector<ClockWireRect> signal_bounds;
  for (const auto& net : _source->querySignalNetNames()) {
    const auto route = signal_routes.find(net);
    appendSignalNetBounds(net, route == signal_routes.end() ? nullptr : route->second, signal_bounds);
  }
  return signal_bounds;
}

auto Wrapper::placedSignalNetBounds() const -> const std::vector<ClockWireRect>&
{
  if (!_clock_signal_bounds) {
    _clock_signal_bounds = collectSignalNetBounds(nullptr);
  }
  return *_clock_signal_bounds;
}

auto Wrapper::queryClockWireOccupancy(const ClockWireTechnology& technology, const WrapperTimingGraph* signal_graph) const
    -> std::shared_ptr<const ClockWireOccupancyMap>
{
  if (_clock_wire_occupancy && signal_graph == nullptr) {
    return *_clock_wire_occupancy;
  }
  if (!_source) {
    return nullptr;
  }
  if (signal_graph == nullptr) {
    return buildClockWireOccupancy(technology, placedSignalNetBounds());
  }
  return buildClockWireOccupancy(technology, collectSignalNetBounds(signal_graph));
}

auto Wrapper::buildClockWireOccupancy(const ClockWireTechnology& technology, std::span<const ClockWireRect> signal_bounds) const
    -> std::shared_ptr<const ClockWireOccupancyMap>
{
  if (!_source) {
    return nullptr;
  }
  const auto die = _source->queryDieBounds();
  if (!die)
    return nullptr;
  const auto& die_bounds = *die;
  const auto authority = queryConfiguredSignalRoutingAuthority();
  const auto signal_anchor_order = authority.complete() ? std::optional{authority.anchor_order} : std::nullopt;
  auto obstructions = collectFixedMacroObstructions();
  const auto& special = collectSpecialNetRoutingMetal();
  obstructions.insert(obstructions.end(), special.begin(), special.end());
  auto map
      = ClockWireOccupancyMap::build(die_bounds, signal_bounds, technology, signal_anchor_order, obstructions, static_cast<int>(queryParallelWorkerCount()));
  _clock_wire_occupancy = map ? std::make_shared<const ClockWireOccupancyMap>(std::move(*map)) : nullptr;
  return *_clock_wire_occupancy;
}

auto Wrapper::queryClockWireTechnology(int configured_layer, const std::vector<unsigned>& clock_layers) const -> std::optional<ClockWireTechnology>
{
  if (!_source || configured_layer <= 0)
    return std::nullopt;
  ClockWireTechnology result;
  result.dbu_per_um = queryDbUnit().value_or(0);
  auto stack = _source->queryRoutingStack();
  auto& layers = stack.layers;
  if (result.dbu_per_um <= 0 || static_cast<std::size_t>(configured_layer) > layers.size() || layers.size() != stack.min_width.size())
    return std::nullopt;
  for (auto& layer : layers) {
    const auto area = wrapper_io::LefLayerCapacitanceOrZero(layer.area_capacitance_pf_per_um2);
    const auto edge = wrapper_io::LefLayerCapacitanceOrZero(layer.edge_capacitance_pf_per_um);
    if (layer.width_dbu <= 0 || !std::isfinite(layer.sheet_resistance_ohm) || layer.sheet_resistance_ohm <= 0 || !area || !edge)
      return std::nullopt;
    layer.area_capacitance_pf_per_um2 = *area;
    layer.edge_capacitance_pf_per_um = *edge;
  }
  std::vector<bool> configured(layers.size(), false);
  configured[static_cast<std::size_t>(configured_layer - 1)] = true;
  for (const auto index : clock_layers) {
    if (index != 0U && index <= layers.size()) {
      configured[index - 1U] = true;
    }
  }
  auto first_clock_layer = layers.size();
  for (std::size_t i = 0; i < layers.size(); ++i) {
    if (configured[i]) {
      first_clock_layer = std::min(first_clock_layer, i);
      result.clock_stack_top_order = layers[i].order;
    }
  }
  result.layers = std::move(layers);
  // Detailed-route prediction uses the declared platform routing anchor, also used
  // by the signal RC authority. The CTS characterization layer remains separate.
  const auto authority = queryConfiguredSignalRoutingAuthority();
  if (authority.complete()) {
    bool horizontal_found = false;
    bool vertical_found = false;
    for (std::size_t i = 0; i < result.layers.size(); ++i) {
      if (result.layers[i].id == authority.horizontal->id) {
        result.horizontal_layer = i;
        horizontal_found = true;
      }
      if (result.layers[i].id == authority.vertical->id) {
        result.vertical_layer = i;
        vertical_found = true;
      }
    }
    if (!horizontal_found || !vertical_found)
      return std::nullopt;
  } else {
    result.horizontal_layer = static_cast<std::size_t>(configured_layer - 1);
    result.vertical_layer = result.horizontal_layer;
    for (std::size_t i = result.horizontal_layer; i < result.layers.size(); ++i) {
      if (result.layers[i].horizontal != result.layers[result.horizontal_layer].horizontal) {
        (result.layers[i].horizontal ? result.horizontal_layer : result.vertical_layer) = i;
        break;
      }
    }
  }
  result.vias.resize(result.layers.size() - 1);
  std::vector<std::tuple<bool, bool, int, long double, std::string>> preference(result.vias.size(), {true, true, 0, 0, ""});
  for (const auto& candidate : stack.vias) {
    const auto low = candidate.bottom;
    const auto& value = candidate.via;
    if (low >= result.vias.size() || !std::isfinite(value.resistance_ohm) || value.resistance_ohm <= 0)
      continue;
    if (value.bottom_metal.empty() || value.top_metal.empty())
      continue;
    const auto direction_penalty
        = metalDirectionPenalty(value.bottom_metal, result.layers[low]) + metalDirectionPenalty(value.top_metal, result.layers[low + 1]);
    const auto rank = std::tuple{!candidate.is_default, !candidate.one_cut, direction_penalty, metalArea(value), value.name};
    if (!result.vias[low] || rank < preference[low]) {
      result.vias[low] = std::move(value);
      preference[low] = rank;
    }
  }
  bool contiguous = true;
  for (std::size_t index = 0; index < result.layers.size(); ++index) {
    auto& facts = result.layers[index];
    facts.clock_configured = configured[index];
    facts.macro_bypass_eligible = configured[index];
    if (index <= first_clock_layer) {
      continue;
    }
    const auto& incoming = result.vias[index - 1U];
    contiguous = contiguous && incoming && std::isfinite(incoming->resistance_ohm) && incoming->resistance_ohm > 0;
    const auto pitch = facts.preferred_pitch_dbu;
    if (configured[index] || !contiguous || pitch <= 0 || stack.min_width[index] > pitch) {
      continue;
    }
    const auto low_across = [&](const ClockWireRect& rect) -> int64_t { return facts.horizontal ? rect.ymin : rect.xmin; };
    const auto high_across = [&](const ClockWireRect& rect) -> int64_t { return facts.horizontal ? rect.ymax : rect.xmax; };
    const auto& top = incoming->top_metal;
    const auto low = std::ranges::min(top, {}, low_across);
    const auto high = std::ranges::max(top, {}, high_across);
    facts.macro_bypass_eligible = high_across(high) - low_across(low) <= pitch;
  }
  return result;
}

}  // namespace icts
