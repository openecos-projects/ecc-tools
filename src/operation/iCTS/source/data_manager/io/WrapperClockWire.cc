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
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayerShape.h"
#include "IdbLayout.h"
#include "IdbPins.h"
#include "IdbTerm.h"
#include "IdbTrackGrid.h"
#include "IdbUnits.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "Logger.hh"
#include "Wrapper.hh"
#include "WrapperLayerCap.hh"
#include "config/Config.hh"
#include "design/Inst.hh"
#include "design/Pin.hh"
#include "wire/RcModelProvider.hh"

namespace icts {
namespace {

constexpr double kHalf = 0.5;
constexpr double kDoubleWidthScale = 2.0;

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

auto copyMetal(idb::IdbLayerShape* shape) -> std::vector<ClockWireRect>
{
  std::vector<ClockWireRect> result;
  if (shape == nullptr) {
    return result;
  }
  for (const auto* rect : shape->get_rect_list()) {
    if (rect != nullptr && rect->get_low_x() < rect->get_high_x() && rect->get_low_y() < rect->get_high_y()) {
      result.push_back({rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()});
    }
  }
  return result;
}

auto layerIndex(const ClockWireTechnology& technology, const idb::IdbLayer* layer) -> std::optional<std::size_t>
{
  if (layer == nullptr) {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < technology.layers.size(); ++i) {
    if (technology.layers[i].name == layer->get_name()) {
      return i;
    }
  }
  return std::nullopt;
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

auto appendLayer(std::vector<int32_t>& result, idb::IdbLayerShape* shape) -> void
{
  if (shape != nullptr && shape->get_layer() != nullptr && shape->get_layer()->is_routing() && !shape->get_rect_list().empty()) {
    result.push_back(static_cast<int32_t>(static_cast<unsigned char>(shape->get_layer()->get_id())));
  }
}

}  // namespace

auto Wrapper::appendSignalNetBounds(idb::IdbNet* net, const WrapperTimingNet* route, std::vector<ClockWireRect>& signal_bounds) const -> void
{
  if (net == nullptr || _idb2cts_net_map.contains(net) || (!net->is_signal() && net->get_connect_type() != idb::IdbConnectType::kNone)) {
    return;
  }
  ClockWireRect bounds;
  std::size_t placed_pins = 0;
  using Pins = std::span<idb::IdbPin* const>;
  for (const auto pins : {Pins(net->get_instance_pin_list()->get_pin_list()), Pins(net->io_pins())}) {
    for (auto* pin : pins) {
      if (pin == nullptr) {
        continue;
      }
      auto* coordinate = pin->get_average_coordinate();
      const auto has_port_shape = [&] {
        bool has_shape = false;
        pin->visit_port_shapes([&](const idb::IdbPin::PortShape&) { has_shape = true; });
        return has_shape;
      };
      if (auto* instance = pin->get_instance(); instance != nullptr) {
        if (!instance->is_placed() && !instance->is_fixed() && !instance->is_cover()) {
          continue;
        }
        if (coordinate == nullptr || !has_port_shape()) {
          coordinate = instance->get_coordinate();
        }
      } else {
        const auto* term = pin->get_term();
        if (term == nullptr
            || (term->get_placement_status() != idb::IdbPlacementStatus::kPlaced && term->get_placement_status() != idb::IdbPlacementStatus::kFixed
                && term->get_placement_status() != idb::IdbPlacementStatus::kCover)) {
          continue;
        }
        if (coordinate == nullptr || !has_port_shape()) {
          coordinate = pin->get_location();
        }
      }
      if (coordinate == nullptr) {
        continue;
      }
      const int64_t pin_x = coordinate->get_x();
      const int64_t pin_y = coordinate->get_y();
      if (placed_pins++ == 0U) {
        bounds = {pin_x, pin_y, pin_x, pin_y};
      } else {
        bounds = {std::min(bounds.xmin, pin_x), std::min(bounds.ymin, pin_y), std::max(bounds.xmax, pin_x), std::max(bounds.ymax, pin_y)};
      }
    }
  }
  if (placed_pins < 2U || (bounds.xmin == bounds.xmax && bounds.ymin == bounds.ymax)) {
    return;
  }
  if (route == nullptr || !std::cmp_equal(placed_pins, net->get_pin_number()) || !completeSignalRoute(*route, bounds, placed_pins)) {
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
  if (_idb_design == nullptr || _idb_design->get_net_list() == nullptr) {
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
  for (auto* net : _idb_design->get_net_list()->get_net_list()) {
    const auto route = net == nullptr ? signal_routes.end() : signal_routes.find(net->get_net_name());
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
  if (_idb_design == nullptr || _idb_layout == nullptr || _idb_design->get_net_list() == nullptr || _idb_layout->get_die() == nullptr) {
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
  if (_idb_design == nullptr || _idb_layout == nullptr || _idb_design->get_net_list() == nullptr || _idb_layout->get_die() == nullptr) {
    return nullptr;
  }
  auto* die = _idb_layout->get_die();
  const ClockWireRect die_bounds{die->get_llx(), die->get_lly(), die->get_urx(), die->get_ury()};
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

namespace {

auto ApplyCalibratedLayerModel(ClockWireTechnology& technology, const std::shared_ptr<const RcModelProvider>& provider) -> void
{
  for (std::size_t index = 0; index < technology.layers.size(); ++index) {
    auto& facts = technology.layers[index];
    const double width_um = static_cast<double>(facts.width_dbu) / technology.dbu_per_um;
    const double spacing_um = facts.spacing_dbu.has_value() && *facts.spacing_dbu > 0 ? static_cast<double>(*facts.spacing_dbu) / technology.dbu_per_um
                                                                                      : std::numeric_limits<double>::infinity();
    const auto base_plate = index == 0U ? PlateContext::kOpen : PlateContext::kBelow;
    const auto calibrated = provider->queryWire(
        {.layer_name = facts.name, .width_um = width_um, .spacing_um = std::numeric_limits<double>::infinity(), .length_um = 1.0, .plate = base_plate});
    if (!calibrated)
      throw std::runtime_error("RC provider has no mapping for layer " + facts.name);
    if (!std::isfinite(calibrated->resistance_ohm) || calibrated->resistance_ohm < 0.0 || !std::isfinite(calibrated->physical_load_pf)
        || calibrated->physical_load_pf < 0.0)
      throw std::runtime_error("RC provider returned invalid values for layer " + facts.name);
    facts.sheet_resistance_ohm = calibrated->resistance_ohm * width_um;
    const auto isolated = calibrated;
    const auto isolated_wide = provider->queryWire({.layer_name = facts.name,
                                                    .width_um = kDoubleWidthScale * width_um,
                                                    .spacing_um = std::numeric_limits<double>::infinity(),
                                                    .length_um = 1.0,
                                                    .plate = base_plate});
    if (!isolated || !isolated_wide)
      throw std::runtime_error("RC provider has no isolated capacitance mapping for layer " + facts.name);
    const double area = std::max(0.0, (isolated_wide->physical_load_pf - isolated->physical_load_pf) / width_um);
    facts.area_capacitance_pf_per_um2 = area;
    facts.edge_capacitance_pf_per_um = std::max(0.0, kHalf * (isolated->physical_load_pf - area * width_um));
    if (facts.spacing_dbu.has_value() && *facts.spacing_dbu > 0) {
      const auto queried_min_spacing
          = provider->queryWire({.layer_name = facts.name, .width_um = width_um, .spacing_um = spacing_um, .length_um = 1.0, .plate = base_plate});
      if (!queried_min_spacing)
        throw std::runtime_error("RC provider has no minimum-spacing mapping for layer " + facts.name);
      facts.sidewall_capacitance_pf_per_um = std::max(0.0, kHalf * (queried_min_spacing->physical_load_pf - isolated->physical_load_pf));
    }
  }
}

auto ApplyCalibratedViaModel(ClockWireTechnology& technology, const std::shared_ptr<const RcModelProvider>& provider) -> void
{
  for (std::size_t index = 0; index < technology.vias.size(); ++index) {
    auto& via = technology.vias[index];
    if (!via || index + 1U >= technology.layers.size() || via->bottom_metal.empty())
      continue;
    const auto width_dbu = std::ranges::max(via->bottom_metal, [](const auto& lhs, const auto& rhs) -> bool {
      return std::max(lhs.xmax - lhs.xmin, lhs.ymax - lhs.ymin) < std::max(rhs.xmax - rhs.xmin, rhs.ymax - rhs.ymin);
    });
    const double width_um = static_cast<double>(std::max(width_dbu.xmax - width_dbu.xmin, width_dbu.ymax - width_dbu.ymin)) / technology.dbu_per_um;
    const auto calibrated = provider->queryVia({.via_name = via->name,
                                                .bottom_layer = technology.layers[index].name,
                                                .top_layer = technology.layers[index + 1U].name,
                                                .width_um = width_um,
                                                .length_um = width_um});
    if (!calibrated)
      throw std::runtime_error("RC provider has no mapping for via " + via->name);
    if (!std::isfinite(calibrated->resistance_ohm) || calibrated->resistance_ohm < 0.0)
      throw std::runtime_error("RC provider returned invalid via resistance for " + via->name);
    via->resistance_ohm = calibrated->resistance_ohm;
    via->capacitance_pf = calibrated->capacitance_pf;
  }
}

auto applyExternalLayerCalibration(ClockWireTechnology& technology, const std::optional<RcModelOptions>& options) -> std::shared_ptr<const RcModelProvider>
{
  if (!options.has_value() || !RcModelProvider::hasExternalArtifact(options.value())) {
    return nullptr;
  }
  auto provider = RcModelProvider::create(options.value());
  ApplyCalibratedLayerModel(technology, provider);
  const auto& report = provider->report();
  CTSLOG.info(Loc::current(), "iCTS layered RC provider selected_provider=", report.selected_provider, ", artifact_path=", report.artifact_path,
              ", artifact_sha256=", report.artifact_sha256, ", process_fingerprint=", report.process_fingerprint, ", corner=", report.corner,
              ", clamp_count=", report.clamp_count, ", load_seconds=", report.load_seconds, ", bytes_resident=", report.bytes_resident);
  return provider;
}

auto applyExternalViaCalibration(ClockWireTechnology& technology, const std::shared_ptr<const RcModelProvider>& provider) -> void
{
  if (provider != nullptr) {
    ApplyCalibratedViaModel(technology, provider);
  }
}

auto markMacroBypassEligibility(ClockWireTechnology& technology, const std::vector<idb::IdbLayerRouting*>& layers, const std::vector<bool>& configured,
                                std::size_t first_clock_layer) -> void
{
  bool contiguous = true;
  for (std::size_t index = 0; index < layers.size(); ++index) {
    auto& facts = technology.layers[index];
    facts.clock_configured = configured[index];
    facts.macro_bypass_eligible = configured[index];
    if (index <= first_clock_layer) {
      continue;
    }
    const auto& incoming = technology.vias[index - 1U];
    contiguous = contiguous && incoming && std::isfinite(incoming->resistance_ohm) && incoming->resistance_ohm > 0;
    const auto pitch = facts.preferred_pitch_dbu;
    const auto min_width = layers[index]->get_min_width() > 0 ? layers[index]->get_min_width() : layers[index]->get_width();
    if (configured[index] || !contiguous || pitch <= 0 || min_width > pitch) {
      continue;
    }
    const auto low_across = [&](const ClockWireRect& rect) -> int64_t { return facts.horizontal ? rect.ymin : rect.xmin; };
    const auto high_across = [&](const ClockWireRect& rect) -> int64_t { return facts.horizontal ? rect.ymax : rect.xmax; };
    const auto& top = incoming->top_metal;
    const auto low = std::ranges::min(top, {}, low_across);
    const auto high = std::ranges::max(top, {}, high_across);
    facts.macro_bypass_eligible = high_across(high) - low_across(low) <= pitch;
  }
}

auto populateClockWireLayer(ClockWireTechnology& technology, idb::IdbLayerRouting* layer) -> void
{
  const double area_cap = wrapper_io::LefLayerCapacitanceOrZero(layer->get_capacitance()).value_or(0.0);
  const double edge_cap = wrapper_io::LefLayerCapacitanceOrZero(layer->get_edge_capacitance()).value_or(0.0);
  technology.layers.push_back({.name = layer->get_name(),
                               .id = static_cast<int32_t>(static_cast<unsigned char>(layer->get_id())),
                               .order = layer->get_order(),
                               .horizontal = layer->is_horizontal(),
                               .width_dbu = layer->get_width(),
                               .sheet_resistance_ohm = layer->get_resistance(),
                               .area_capacitance_pf_per_um2 = area_cap,
                               .edge_capacitance_pf_per_um = edge_cap,
                               .spacing_dbu = std::nullopt,
                               .thickness_dbu = std::nullopt,
                               .height_dbu = std::nullopt,
                               .tracks = {}});
  auto& facts = technology.layers.back();
  // Compare LEF pitch across preferred tracks. DEF track grids govern
  // placement and can be sparser than the technology pitch.
  facts.preferred_pitch_dbu = layer->is_horizontal() ? layer->get_pitch_y() : layer->get_pitch_x();
  const auto spacing = layer->get_spacing(layer->get_width());
  if (spacing >= 0)
    facts.spacing_dbu = spacing;
  if (layer->get_thickness() > 0)
    facts.thickness_dbu = layer->get_thickness();
  if (layer->get_height() > 0)
    facts.height_dbu = layer->get_height();
  for (auto* grid : layer->get_track_grid_list()) {
    auto* track = grid == nullptr ? nullptr : grid->get_track();
    if (track != nullptr && track->get_pitch() > 0 && grid->get_track_num() > 0)
      facts.tracks.push_back({track->is_track_vertical(), track->get_start(), track->get_pitch(), grid->get_track_num()});
  }
  for (const bool vertical : {false, true}) {
    const auto found = std::ranges::any_of(facts.tracks, [vertical](const auto& track) -> bool { return track.vertical == vertical; });
    const auto pitch = vertical ? layer->get_pitch_x() : layer->get_pitch_y();
    if (!found && pitch > 0)
      facts.tracks.push_back({vertical, vertical ? layer->get_offset_x() : layer->get_offset_y(), pitch, std::nullopt});
  }
}

auto populateClockWireLayers(ClockWireTechnology& technology, const std::vector<idb::IdbLayerRouting*>& layers) -> void
{
  for (auto* layer : layers)
    populateClockWireLayer(technology, layer);
}

auto assignClockWireDirections(ClockWireTechnology& technology, std::size_t configured_layer, const WrapperSignalRoutingAuthority& authority) -> bool
{
  if (authority.complete()) {
    if (!authority.horizontal.has_value() || !authority.vertical.has_value())
      return false;
    const auto horizontal_id = authority.horizontal.value().id;
    const auto vertical_id = authority.vertical.value().id;
    bool horizontal_found = false;
    bool vertical_found = false;
    for (std::size_t i = 0; i < technology.layers.size(); ++i) {
      if (technology.layers[i].id == horizontal_id) {
        technology.horizontal_layer = i;
        horizontal_found = true;
      }
      if (technology.layers[i].id == vertical_id) {
        technology.vertical_layer = i;
        vertical_found = true;
      }
    }
    return horizontal_found && vertical_found;
  }
  technology.horizontal_layer = configured_layer - 1U;
  technology.vertical_layer = technology.horizontal_layer;
  for (std::size_t i = technology.horizontal_layer; i < technology.layers.size(); ++i) {
    if (technology.layers[i].horizontal != technology.layers[technology.horizontal_layer].horizontal) {
      (technology.layers[i].horizontal ? technology.horizontal_layer : technology.vertical_layer) = i;
      break;
    }
  }
  return true;
}

auto collectClockWireVias(ClockWireTechnology& technology, idb::IdbVias* vias) -> void
{
  technology.vias.resize(technology.layers.size() - 1U);
  std::vector<std::tuple<bool, bool, int, long double, std::string>> preference(technology.vias.size(), {true, true, 0, 0, ""});
  if (vias == nullptr)
    return;
  for (auto* via : vias->get_via_list()) {
    auto* master = via == nullptr ? nullptr : via->get_instance();
    if (master == nullptr || !std::isfinite(master->get_resistance()) || master->get_resistance() <= 0)
      continue;
    auto* bottom = master->get_bottom_layer_shape();
    auto* top = master->get_top_layer_shape();
    auto low = layerIndex(technology, bottom == nullptr ? nullptr : bottom->get_layer());
    auto high = layerIndex(technology, top == nullptr ? nullptr : top->get_layer());
    if (!low || !high || *high != *low + 1U)
      continue;
    ClockWireVia value{master->get_name(), master->get_resistance(), copyMetal(bottom), copyMetal(top), 0.0};
    if (value.bottom_metal.empty() || value.top_metal.empty())
      continue;
    const auto direction_penalty
        = metalDirectionPenalty(value.bottom_metal, technology.layers[*low]) + metalDirectionPenalty(value.top_metal, technology.layers[*high]);
    const auto rank = std::tuple{!master->is_default(), !master->isOneCut(), direction_penalty, metalArea(value), value.name};
    if (!technology.vias[*low] || rank < preference[*low]) {
      technology.vias[*low] = std::move(value);
      preference[*low] = rank;
    }
  }
}

}  // namespace

auto Wrapper::queryClockWireTechnology(int configured_layer, const std::vector<unsigned>& clock_layers, const Config* config) const
    -> std::optional<ClockWireTechnology>
{
  if (_idb_layout == nullptr || _idb_layout->get_units() == nullptr || _idb_layout->get_layers() == nullptr || configured_layer <= 0) {
    return std::nullopt;
  }
  ClockWireTechnology result;
  result.dbu_per_um = _idb_layout->get_units()->get_micron_dbu();
  if (result.dbu_per_um <= 0) {
    return std::nullopt;
  }
  std::vector<idb::IdbLayerRouting*> layers;
  std::shared_ptr<const RcModelProvider> rc_provider;
  for (auto* raw : _idb_layout->get_layers()->get_routing_layers()) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(raw);
    if (layer == nullptr || layer->get_width() <= 0 || !std::isfinite(layer->get_resistance()) || layer->get_resistance() <= 0
        || !wrapper_io::LefLayerCapacitanceOrZero(layer->get_capacitance()).has_value()
        || !wrapper_io::LefLayerCapacitanceOrZero(layer->get_edge_capacitance()).has_value()) {
      return std::nullopt;
    }
    layers.push_back(layer);
  }
  std::ranges::sort(layers, {}, &idb::IdbLayerRouting::get_order);
  if (static_cast<std::size_t>(configured_layer) > layers.size()) {
    return std::nullopt;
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
      result.clock_stack_top_order = layers[i]->get_order();
    }
  }
  populateClockWireLayers(result, layers);
  const auto effective_options = config != nullptr ? std::optional{config->rcModelOptions()} : _rc_model_options;
  rc_provider = applyExternalLayerCalibration(result, effective_options);

  // Detailed-route prediction uses the declared platform routing anchor, also used
  // by the signal RC authority. The CTS characterization layer remains separate.
  const auto authority = queryConfiguredSignalRoutingAuthority();
  if (!assignClockWireDirections(result, static_cast<std::size_t>(configured_layer), authority))
    return std::nullopt;
  collectClockWireVias(result, _idb_layout->get_via_list());
  applyExternalViaCalibration(result, rc_provider);
  markMacroBypassEligibility(result, layers, configured, first_clock_layer);
  return result;
}

auto Wrapper::queryClockPinLayers(const Pin& pin) const -> std::vector<int32_t>
{
  const auto* instance = pin.get_inst();
  const bool placed_port = pin.is_io() || instance == nullptr;
  return queryPinRoutingLayers(placed_port ? std::string{} : instance->get_cell_master(), pin.get_name());
}

auto Wrapper::queryPinRoutingLayers(const std::string& master_name, const std::string& pin_name) const -> std::vector<int32_t>
{
  std::vector<int32_t> result;
  if (master_name.empty()) {
    auto* pin = _idb_design == nullptr ? nullptr : _idb_design->get_io_pin_list()->find_pin(pin_name);
    if (pin != nullptr) {
      pin->visit_port_shapes([&](const idb::IdbPin::PortShape& port) { appendLayer(result, port.shape); });
    }
  } else {
    auto* master = _idb_layout == nullptr ? nullptr : _idb_layout->get_cell_master_list()->find_cell_master(master_name);
    auto* term = master == nullptr ? nullptr : master->findTerm(pin_name);
    if (term != nullptr) {
      for (auto* port : term->get_port_list()) {
        if (port == nullptr)
          continue;
        for (auto* shape : port->get_layer_shape())
          appendLayer(result, shape);
      }
    }
  }
  std::ranges::sort(result);
  const auto duplicates = std::ranges::unique(result);
  result.erase(duplicates.begin(), duplicates.end());
  return result;
}

}  // namespace icts
