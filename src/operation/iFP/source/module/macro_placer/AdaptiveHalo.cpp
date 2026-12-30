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
#include <limits>
#include <numeric>
#include <tuple>

#include "Logger.hpp"
#include "MPPlacementUtil.hpp"
#include "Utility.hpp"

namespace ifp::mp {
namespace {

constexpr double kTolerance = 1e-6;

struct HaloScale
{
  double dbu, row;
  double roundUm(double value) const { return std::nearbyint(value * dbu) / dbu; }
  double snap(double value) const { return roundUm(std::nearbyint(value / row) * row); }
  double snapDown(double value) const { return roundUm(std::floor(std::max(0.0, value) / row + 1e-9) * row); }
  double snapUp(double value) const { return roundUm(std::ceil(std::max(0.0, value) / row - kTolerance) * row); }
};

const std::vector<Row>& activeRows(const Database& database)
{
  return database.get_new_row_list().empty() ? database.get_row_list() : database.get_new_row_list();
}

// Prefer the smaller (single-height) value on a frequency tie.
int mostFrequent(const std::map<int, int>& counts)
{
  int value = 0, best = 0;
  for (auto [size, count] : counts) {
    if (count > best) {
      value = size;
      best = count;
    }
  }
  return value;
}

template <typename Measure>
int referencedSiteSize(const Database& database, Measure measure)
{
  auto size = [&](const std::string& name) {
    auto it = database.get_site_map().find(name);
    return it == database.get_site_map().end() ? 0 : measure(it->second);
  };
  if (int core = size(database.get_core().get_core_site_name()); core > 0) {
    return core;
  }
  std::map<int, int> counts;
  for (const auto& row : activeRows(database)) {
    if (int value = size(row.get_site_name()); value > 0) {
      ++counts[value];
    }
  }
  return mostFrequent(counts);
}

const Site* uniqueCoreSite(const Database& database)
{
  const Site* result = nullptr;
  for (const auto& [name, site] : database.get_site_map()) {
    if (site.get_site_class() == SiteClass::kCore && site.get_height() > 0 && site.get_width() > 0) {
      if (result) {
        return nullptr;
      }
      result = &site;
    }
  }
  return result;
}

double rowHeight(const Database& database)
{
  const double dbu = database.get_micron_dbu();
  if (dbu <= 0) {
    throw std::invalid_argument("Macro placement requires positive DBU per micron");
  }
  if (int height = referencedSiteSize(database, [](const Site& site) { return site.get_height(); }); height > 0) {
    return height / dbu;
  }
  std::map<int, int> heights;
  std::set<int64_t> origins;
  for (const auto& row : activeRows(database)) {
    origins.insert(row.get_y());
    if (row.get_height() > 0) {
      ++heights[row.get_height()];
    }
  }
  if (!heights.empty()) {
    return mostFrequent(heights) / dbu;
  }
  if (origins.size() > 1) {
    std::vector<int64_t> deltas;
    for (auto it = std::next(origins.begin()); it != origins.end(); ++it) {
      deltas.push_back(*it - *std::prev(it));
    }
    std::sort(deltas.begin(), deltas.end());
    return deltas[deltas.size() / 2] / dbu;
  }
  if (const auto* site = uniqueCoreSite(database)) {
    FPLOG.warn(Loc::current(), "Inferring row height from the only CORE site.");
    return site->get_height() / dbu;
  }
  for (const auto& cell : database.get_instance_list()) {
    auto it = database.get_cell_master_map().find(cell.get_master_name());
    if (it != database.get_cell_master_map().end() && isMovableStdcell(cell, it->second) && it->second.get_height() > 0) {
      ++heights[it->second.get_height()];
    }
  }
  if (!heights.empty()) {
    FPLOG.warn(Loc::current(), "Inferring row height from standard-cell instances.");
    return mostFrequent(heights) / dbu;
  }
  throw std::invalid_argument("Cannot infer row height for macro placement or adaptive/dynamic halos");
}

const RoutingLayer* findLayer(const Database& database, const std::string& name)
{
  for (const auto& layer : database.get_routing_layer_list()) {
    if (layer.get_name() == name) {
      return &layer;
    }
  }
  return nullptr;
}

std::vector<std::string> signalLayers(const Database& database, const Config& config)
{
  const auto* bottom = findLayer(database, config.macro_route_bottom_layer);
  const auto* top = findLayer(database, config.macro_route_top_layer);
  if ((!bottom && !config.macro_route_bottom_layer.empty()) || (!top && !config.macro_route_top_layer.empty())
      || (bottom && top && bottom->get_order() > top->get_order())) {
    throw std::invalid_argument("Invalid macro signal routing layer interval");
  }
  std::vector<const RoutingLayer*> layers;
  for (const auto& layer : database.get_routing_layer_list()) {
    if ((!bottom || layer.get_order() >= bottom->get_order()) && (!top || layer.get_order() <= top->get_order())) {
      layers.push_back(&layer);
    }
  }
  std::stable_sort(layers.begin(), layers.end(), [](auto* first, auto* second) { return first->get_order() < second->get_order(); });
  std::vector<std::string> names;
  for (auto* layer : layers) {
    names.push_back(layer->get_name());
  }
  return names;
}

int layerPitch(const RoutingLayer& layer)
{
  if (layer.get_prefer_track_pitch() > 0) {
    return layer.get_prefer_track_pitch();
  }
  if (layer.get_prefer_direction() == Direction::kHorizontal) {
    return layer.get_pitch_y();
  }
  return layer.get_prefer_direction() == Direction::kVertical ? layer.get_pitch_x() : 0;
}

double trackPitch(const std::vector<RoutingLayerInfo>& layers, size_t first, double row)
{
  std::vector<double> pitches;
  for (size_t i = first; i < layers.size() && pitches.size() < 4; ++i) {
    if (layers[i].pitch_um > 0) {
      pitches.push_back(layers[i].pitch_um);
    }
  }
  if (!pitches.empty()) {
    std::sort(pitches.begin(), pitches.end());
    return pitches[pitches.size() / 2];
  }
  if (first && layers.front().pitch_um > 0) {
    return layers.front().pitch_um;
  }
  FPLOG.warn(Loc::current(), "No preferred signal pitch. Using row height / 8 for halo estimation only.");
  return row / 8.0;
}

RoutingProfile routingProfile(const Database& database, const Config& config, const std::vector<std::string>& names, double row)
{
  RoutingProfile profile;
  const double dbu = database.get_micron_dbu();
  for (const auto& name : names) {
    const auto& layer = *findLayer(database, name);
    const auto dir = layer.get_prefer_direction();
    int pitch = 0;
    for (const auto* tracks : {&database.get_new_track_list(), &database.get_track_list()}) {
      for (const auto& track : *tracks) {
        if (track.get_layer_name() == name) {
          pitch = dir == Direction::kHorizontal ? track.get_y_pitch() : dir == Direction::kVertical ? track.get_x_pitch() : 0;
          if (pitch > 0) {
            break;
          }
        }
      }
      if (pitch > 0) {
        break;
      }
    }
    const int32_t width_dbu = layer.get_wire_width() > 0 ? layer.get_wire_width() : layer.get_min_width();
    const double wire_width_um = width_dbu > 0 ? width_dbu / dbu : 0.0;
    profile.interval_layers.push_back({name, dir, (pitch > 0 ? pitch : layerPitch(layer)) / dbu, wire_width_um, layer.get_resistance_per_sq(),
                                       layer.get_capacitance_per_sq_um(), layer.get_edge_capacitance_per_um()});
  }
  const size_t first = config.macro_route_bottom_layer.empty() && names.size() > 1 ? 1 : 0;
  profile.track_pitch_um = trackPitch(profile.interval_layers, first, row);
  for (size_t i = first; i < names.size(); ++i) {
    const auto& layer = profile.interval_layers[i];
    if (layer.pitch_um <= 0 || (layer.direction != Direction::kHorizontal && layer.direction != Direction::kVertical)) {
      if (layer.direction != Direction::kVertical) {
        profile.unknown_h = true;
        profile.unknown_h_layers.push_back(layer.name);
      }
      if (layer.direction != Direction::kHorizontal) {
        profile.unknown_v = true;
        profile.unknown_v_layers.push_back(layer.name);
      }
    } else if (!config.macro_route_top_layer.empty() || layer.pitch_um <= 4.0 * profile.track_pitch_um) {
      profile.capacity_layers.push_back(layer);
    }
  }
  return profile;
}

double unionArea(const std::vector<std::array<int32_t, 4>>& rects)
{
  if (rects.empty()) {
    return 0.0;
  }
  std::vector<int32_t> xs;
  xs.reserve(rects.size() * 2);
  for (const auto& r : rects) {
    xs.push_back(r[0]);
    xs.push_back(r[2]);
  }
  std::sort(xs.begin(), xs.end());
  xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
  double total = 0.0;
  std::vector<std::pair<int32_t, int32_t>> ys;
  for (size_t i = 0; i + 1 < xs.size(); ++i) {
    const int32_t x0 = xs[i], x1 = xs[i + 1];
    ys.clear();
    for (const auto& r : rects) {
      if (r[0] <= x0 && r[2] >= x1) {
        ys.emplace_back(r[1], r[3]);
      }
    }
    if (ys.empty()) {
      continue;
    }
    std::sort(ys.begin(), ys.end());
    double covered_y = 0.0;
    int32_t cur_lo = ys.front().first, cur_hi = ys.front().second;
    for (size_t j = 1; j < ys.size(); ++j) {
      if (ys[j].first > cur_hi) {
        covered_y += static_cast<double>(static_cast<int64_t>(cur_hi) - cur_lo);
        cur_lo = ys[j].first;
        cur_hi = ys[j].second;
      } else {
        cur_hi = std::max(cur_hi, ys[j].second);
      }
    }
    covered_y += static_cast<double>(static_cast<int64_t>(cur_hi) - cur_lo);
    total += static_cast<double>(static_cast<int64_t>(x1) - x0) * covered_y;
  }
  return total;
}

std::vector<std::string> availableLayers(const CellMaster& master, const std::vector<std::string>& layers, double threshold)
{
  const double area = static_cast<double>(master.get_width()) * master.get_height();
  if (area <= 0) {
    return layers;
  }
  std::map<std::string, std::vector<std::array<int32_t, 4>>> by_layer;
  for (const auto* shapes : {&master.get_obs_only_shapes(), &master.get_pg_pin_shapes()}) {
    for (const auto& shape : *shapes) {
      const int32_t x0 = std::min(shape.get_ll_x(), shape.get_ur_x());
      const int32_t y0 = std::min(shape.get_ll_y(), shape.get_ur_y());
      const int32_t x1 = std::max(shape.get_ll_x(), shape.get_ur_x());
      const int32_t y1 = std::max(shape.get_ll_y(), shape.get_ur_y());
      if (x1 > x0 && y1 > y0) {
        by_layer[shape.get_layer_name()].push_back({x0, y0, x1, y1});
      }
    }
  }
  std::vector<std::string> available;
  for (const auto& name : layers) {
    const auto it = by_layer.find(name);
    const double covered = it == by_layer.end() ? 0.0 : unionArea(it->second);
    if (covered < threshold * area) {
      available.push_back(name);
    }
  }
  return available;
}

std::optional<std::string> soleLayer(const CellMaster& master, const std::vector<std::string>& interval)
{
  auto available = availableLayers(master, interval, 0.85);
  return available.size() == 1 ? std::optional{available.front()} : std::nullopt;
}

struct CoreCells
{
  std::vector<int> macros;
  double stdcell_area = 0;
  double core_area = 0;
};

CoreCells coreCells(const Database& database, bool placed_only, const Core& core)
{
  const double dbu = database.get_micron_dbu();
  CoreCells result;
  result.core_area = (core.get_width() / dbu) * (core.get_height() / dbu);
  const auto& instances = database.get_instance_list();
  for (size_t idx = 0; idx < instances.size(); ++idx) {
    const auto& cell = instances[idx];
    auto it = database.get_cell_master_map().find(cell.get_master_name());
    if (cell.is_delete_instance() || it == database.get_cell_master_map().end() || isPeripheral(it->second)) {
      continue;
    }
    const CellMaster& master = it->second;
    if (!cell.get_macro()) {
      if (isMovableStdcell(cell, master)) {
        result.stdcell_area += (master.get_width() / dbu) * (master.get_height() / dbu);
      }
      continue;
    }
    if (outsideCore(cell, core) || (placed_only && !cell.get_placed() && !cell.get_fixed())) {
      continue;
    }
    result.macros.push_back(idx);
  }
  return result;
}

int escapeLayers(const AdaptiveHaloPlan& plan)
{
  return plan.signal_layers.empty() ? 2 : std::max(1, static_cast<int>(plan.signal_layers.size()) / 2);
}

enum Side
{
  kLeft,
  kBottom,
  kRight,
  kTop
};

Side nearestSide(const CellMaster& master, double center_x, double center_y, PlacementOrientation orient)
{
  const std::array<double, 4> distances{center_y, master.get_height() - center_y, center_x, master.get_width() - center_x};
  const std::array<Point, 4> normals{{{0, -1}, {0, 1}, {-1, 0}, {1, 0}}};
  auto nearest = std::min_element(distances.begin(), distances.end()) - distances.begin();
  const auto [normal_x, normal_y] = orientPoint(normals[nearest], 0, 0, orient);
  if (normal_x != 0) {
    return normal_x < 0 ? kLeft : kRight;
  }
  return normal_y < 0 ? kBottom : kTop;
}

using Edges = std::array<double, 4>;

std::array<int, 4> signalPinCountsBySide(const CellMaster& master, PlacementOrientation orient)
{
  std::array<int, 4> counts{};
  int total_shapes = 0;
  for (const auto& shape : master.get_signal_pin_shapes()) {
    const double x = 0.5 * shape.get_ll_x() + 0.5 * shape.get_ur_x();
    const double y = 0.5 * shape.get_ll_y() + 0.5 * shape.get_ur_y();
    ++counts[nearestSide(master, x, y, orient)];
    ++total_shapes;
  }
  // Pin shapes need not correspond one-to-one with pins.
  const int pin_count = master.get_signal_pin_count();
  if (pin_count > 0 && total_shapes > 0 && total_shapes != pin_count) {
    for (auto& count : counts) {
      if (count > 0) {
        count = std::max(1, static_cast<int>(std::lround(static_cast<double>(count) * pin_count / total_shapes)));
      }
    }
  }
  return counts;
}

struct PinDemand
{
  std::array<bool, 4> is_pin_side{};
  Edges side_flux{};
  double total_flux = 0.0;
  double relief = 1.0;
  int available_layers = 0;

  double escape() const
  {
    const double max_side = *std::max_element(side_flux.begin(), side_flux.end());
    return max_side > 0 ? max_side : total_flux;
  }
};

PinDemand pinDemand(const CellMaster& master, PlacementOrientation orient, const AdaptiveHaloPlan& plan)
{
  PinDemand demand;
  const auto counts = signalPinCountsBySide(master, orient);
  const int total = master.get_signal_pin_count() > 0 ? master.get_signal_pin_count() : std::accumulate(counts.begin(), counts.end(), 0);
  const int threshold = total >= 16 && *std::max_element(counts.begin(), counts.end()) < 16 ? std::max(8, total / 8) : 16;
  const int over = demand.available_layers = availableLayers(master, plan.signal_layers, 0.50).size();
  demand.relief = over <= 1 ? 1.0 : 1.0 / (1.0 + 0.5 * (over - 1));
  auto two_sided_escape = [&](int pins) { return pins * plan.track_pitch_um / (2.0 * escapeLayers(plan) * 0.80) * demand.relief; };
  demand.total_flux = total >= 16 ? two_sided_escape(total) : 0.0;
  for (int side = 0; side < 4; ++side) {
    demand.is_pin_side[side] = counts[side] >= threshold;
    demand.side_flux[side] = demand.is_pin_side[side] ? two_sided_escape(counts[side]) : 0.0;
  }
  return demand;
}

PinDemand orientPinDemand(const PinDemand& local_demand, PlacementOrientation orient)
{
  if (orient == PlacementOrientation::kN) {
    return local_demand;
  }
  static constexpr std::array<Point, 4> kNormals{{{-1, 0}, {0, -1}, {1, 0}, {0, 1}}};
  PinDemand oriented = local_demand;
  oriented.is_pin_side.fill(false);
  oriented.side_flux.fill(0.0);
  for (int side = 0; side < 4; ++side) {
    const auto [nx, ny] = orientPoint(kNormals[side], 0, 0, orient);
    const int target = nx != 0 ? (nx < 0 ? kLeft : kRight) : (ny < 0 ? kBottom : kTop);
    oriented.is_pin_side[target] = local_demand.is_pin_side[side];
    oriented.side_flux[target] = local_demand.side_flux[side];
  }
  return oriented;
}

Edges outwardEdges(const PlanarRect& rect, double dbu)
{
  return {-(rect.get_ll_x() / dbu), -(rect.get_ll_y() / dbu), rect.get_ur_x() / dbu, rect.get_ur_y() / dbu};
}

double clippedRectArea(const PlanarRect& rect, const Box& core_um, double dbu)
{
  const double width = std::min(rect.get_ur_x() / dbu, core_um[2]) - std::max(rect.get_ll_x() / dbu, core_um[0]);
  const double height = std::min(rect.get_ur_y() / dbu, core_um[3]) - std::max(rect.get_ll_y() / dbu, core_um[1]);
  return std::max(0.0, width) * std::max(0.0, height);
}

struct HaloEvalBody
{
  int id = -1;
  PlanarRect body_dbu;
  PinDemand pins;
  bool has_fixed_halo = false;
  PlanarRect fixed_halo_dbu;
};

struct RowRun
{
  int32_t ll_x = 0, ur_x = 0, site_origin_x = 0, site_pitch = 0, y_first = 0, row_height = 0, count = 0;
};

struct BufferSiteBand
{
  int64_t x_first_2dbu = 0, x_last_2dbu = 0, y_first_2dbu = 0, y_last_2dbu = 0, site_pitch_2dbu = 0, row_pitch_2dbu = 0;
};

struct MacroBody
{
  int index;
  Edges edges;
  PinDemand pins;
  Edges halo{};
  Edges floor_halo{};
  Edges budgeted{};
  bool has_fixed_halo = false;
  Edges fixed_side_halo{};
  PlanarRect fixed_halo_dbu;
};

std::pair<double, const MacroBody*> facingGap(const MacroBody& body, int side, const std::vector<MacroBody>& bodies, const Edges& core)
{
  const int opposite = side ^ 2;
  const int cross = side ^ 1;
  double gap = core[side] - body.edges[side];
  double nearest = gap;
  const MacroBody* neighbor = nullptr;
  for (const auto& other : bodies) {
    if (&body == &other || other.edges[cross] + other.fixed_side_halo[cross] + body.edges[cross ^ 2] <= kTolerance
        || other.edges[cross ^ 2] + other.fixed_side_halo[cross ^ 2] + body.edges[cross] <= kTolerance) {
      continue;
    }
    const double body_gap = -other.edges[opposite] - body.edges[side];
    const double clear_gap = body_gap - other.fixed_side_halo[opposite];
    if (body_gap >= -kTolerance && clear_gap < nearest) {
      neighbor = &other;
      nearest = clear_gap;
      gap = body_gap;
    }
  }
  return {std::max(0.0, gap), neighbor};
}

double siteWidth(const Database& database)
{
  int width = referencedSiteSize(database, [](const Site& site) { return site.get_width(); });
  if (width <= 0) {
    if (const auto* site = uniqueCoreSite(database)) {
      width = site->get_width();
    } else {
      throw std::invalid_argument("Cannot infer site width for movable macros");
    }
  }
  return static_cast<double>(width) / database.get_micron_dbu();
}

}  // namespace

std::string localPinSide(const CellMaster& master)
{
  static constexpr std::array<const char*, 4> names{"left", "bottom", "right", "top"};
  const auto counts = signalPinCountsBySide(master, PlacementOrientation::kN);
  const auto dominant = std::max_element(counts.begin(), counts.end());
  return *dominant ? names[dominant - counts.begin()] : "";
}

AdaptiveHaloPlan deriveAdaptiveHaloAndSpacing(const Database& database, const Config& config, const Core* sizing_core)
{
  AdaptiveHaloPlan plan;
  plan.signal_layers = signalLayers(database, config);
  const auto& core = sizing_core ? *sizing_core : database.get_core();
  const double dbu = database.get_micron_dbu();
  const double row = plan.row_height_um = sizing_core ? database.get_site_map().at(core.get_core_site_name()).get_height() / dbu : rowHeight(database);
  plan.routing = routingProfile(database, config, plan.signal_layers, row);
  plan.track_pitch_um = plan.routing.track_pitch_um;
  const HaloScale units{static_cast<double>(database.get_micron_dbu()), row};
  const double minimum = plan.min_halo_um = units.snap(4 * row);
  const auto cells = coreCells(database, false, core);
  const Box core_um{core.get_ll_x() / dbu, core.get_ll_y() / dbu, core.get_ur_x() / dbu, core.get_ur_y() / dbu};
  std::map<std::string, int> counts, movable_counts, automatic_counts;
  double occupied = 0;
  for (int idx : cells.macros) {
    const auto& cell = database.get_instance_list()[idx];
    ++counts[cell.get_master_name()];
    if (!cell.get_fixed() || !cell.get_placed()) {
      ++movable_counts[cell.get_master_name()];
    }
    if (cell.has_imported_placement_halo()) {
      occupied += clippedRectArea(cell.get_imported_placement_halo_rect(), core_um, dbu);
    } else {
      ++automatic_counts[cell.get_master_name()];
    }
  }
  std::map<std::string, PinDemand> demands;
  auto demand = [&](const std::string& name) -> const PinDemand& {
    auto [it, added] = demands.try_emplace(name);
    if (added) {
      it->second = pinDemand(database.get_cell_master_map().at(name), PlacementOrientation::kN, plan);
    }
    return it->second;
  };
  std::tuple<bool, double, int, double, int, int, int, std::string> best;
  for (const auto& [name, count] : movable_counts.empty() ? counts : movable_counts) {
    const auto& master = database.get_cell_master_map().at(name);
    const double area = (master.get_width() / dbu) * (master.get_height() / dbu);
    const auto& pins = demand(name);
    best = std::max(best, std::make_tuple(count >= 2, std::nearbyint(area * count * 100), master.get_signal_pin_count(), pins.escape(), -pins.available_layers,
                                          master.get_width(), master.get_height(), name));
  }
  const auto& dominant_master = std::get<std::string>(best);
  PinDemand dominant;
  if (!counts.empty()) {
    dominant = demand(dominant_master);
  }
  const double nonpin_spacious = units.snap(minimum * (1.0 + dominant.relief));

  // Congestion depends on unscaled pin escape demand.
  for (const auto& [name, count] : automatic_counts) {
    const auto& master = database.get_cell_master_map().at(name);
    const auto& pins = demand(name);
    const double reference = 0.5 * (nonpin_spacious + units.snap(nonpin_spacious + pins.escape()));
    occupied += count * (master.get_width() / dbu + 2 * reference) * (master.get_height() / dbu + 2 * reference);
  }
  const double u_free_spacious = cells.stdcell_area / std::max(kTolerance, cells.core_area - occupied);
  const double compactness = cells.stdcell_area == 0 && !counts.empty() ? 1.0 : std::clamp((u_free_spacious - 0.36) / 0.14, 0.0, 1.0);
  plan.regime = compactness >= 0.5 ? "compact_asymmetric" : "spacious";
  const double nonpin_auto = plan.nonpin_auto_um = units.snap((1.0 - compactness) * nonpin_spacious + compactness * minimum);
  const double dominant_pin_halo_ideal_um = counts.empty() ? nonpin_auto : units.snap(nonpin_auto + dominant.escape());
  const double pin_open_auto = std::max(nonpin_auto, dominant_pin_halo_ideal_um);
  const double spacious_halo_um = 0.5 * (nonpin_auto + pin_open_auto);

  double scale = 1.0;
  if (config.macro_placement_halo_explicit) {
    scale = spacious_halo_um > kTolerance ? std::max(0.0, config.macro_placement_halo) / spacious_halo_um : 0.0;
  }
  plan.user_scale = scale;
  if (scale <= kTolerance) {
    plan.nonpin_halo_um = plan.pin_halo_ref_um = plan.spacing_um = 0.0;
  } else {
    plan.nonpin_halo_um = units.snap(nonpin_auto * scale);
    plan.pin_halo_ref_um = std::max(plan.nonpin_halo_um, units.snap(pin_open_auto * scale));
    plan.spacing_um = units.roundUm(plan.nonpin_halo_um + plan.pin_halo_ref_um);
  }
  plan.edge_inset_um = scale <= kTolerance ? 0.0 : units.snap(plan.nonpin_halo_um * (1.0 - compactness));
  plan.nonpin_seam_max_um = units.roundUm(2 * plan.nonpin_halo_um + std::max(8.0, 32.0 / escapeLayers(plan)) * row);
  if (config.macro_spacing_micron >= 0) {
    plan.spacing_um = config.macro_spacing_micron;
  }
  return plan;
}

struct BufferAccessContext
{
  AdaptiveHaloPlan halo_plan;
  Box physical_core_um{};
  PlacementGrid grid;
  double stdcell_area_um2 = 0.0;
  double core_area_um2 = 0.0;
  double site_width_um = 0.0;
  double row_height_um = 0.0;
  double static_halo_um = 0.0;
  int64_t rail_margin_dbu = 0;
  int32_t min_pg_channel_width_dbu = 0;
  int64_t min_buffer_width_dbu = 0;
  bool dynamic_halo = false;
  std::vector<RowRun> row_runs;
  std::map<std::string, PinDemand> master_pin_demands;
  std::vector<HaloEvalBody> fixed_bodies;
};

namespace {

int64_t floorDiv(int64_t a, int64_t b)
{
  int64_t q = a / b;
  const int64_t r = a % b;
  return r != 0 && ((r < 0) != (b < 0)) ? q - 1 : q;
}

int64_t alignSite(int64_t x, int64_t origin, int64_t step, bool up)
{
  return origin + (up ? -floorDiv(origin - x, step) : floorDiv(x - origin, step)) * step;
}

std::vector<PlanarRect> evaluateMacroHalos(const std::vector<HaloEvalBody>& input_bodies, const BufferAccessContext& context)
{
  std::vector<PlanarRect> result(input_bodies.size());
  const double dbu = static_cast<double>(context.grid.dbu_per_um);
  if (input_bodies.empty() || dbu <= 0.0) {
    return result;
  }
  if (!context.dynamic_halo) {
    const int64_t margin = static_cast<int64_t>(std::clamp(std::round(context.static_halo_um * dbu), 0.0, static_cast<double>(UINT32_MAX)));
    for (size_t i = 0; i < input_bodies.size(); ++i) {
      const auto& body = input_bodies[i];
      result[i]
          = body.has_fixed_halo
                ? body.fixed_halo_dbu
                : PlanarRect(std::max<int64_t>(INT32_MIN, body.body_dbu.get_ll_x() - margin), std::max<int64_t>(INT32_MIN, body.body_dbu.get_ll_y() - margin),
                             std::min<int64_t>(INT32_MAX, body.body_dbu.get_ur_x() + margin), std::min<int64_t>(INT32_MAX, body.body_dbu.get_ur_y() + margin));
    }
    return result;
  }

  const auto& plan = context.halo_plan;
  const double row = plan.row_height_um;
  const HaloScale units{dbu, row};
  const double base = plan.nonpin_halo_um;
  const double scale = plan.user_scale;
  const double base_auto = plan.nonpin_auto_um > kTolerance ? plan.nonpin_auto_um : (scale > kTolerance ? base / scale : plan.min_halo_um);
  if (base <= kTolerance && plan.pin_halo_ref_um <= kTolerance) {
    for (size_t i = 0; i < input_bodies.size(); ++i) {
      result[i] = input_bodies[i].has_fixed_halo ? input_bodies[i].fixed_halo_dbu : input_bodies[i].body_dbu;
    }
    return result;
  }

  const Edges core{-context.physical_core_um[0], -context.physical_core_um[1], context.physical_core_um[2], context.physical_core_um[3]};
  std::vector<MacroBody> bodies;
  bodies.reserve(input_bodies.size());
  double occupied = 0.0;
  for (size_t i = 0; i < input_bodies.size(); ++i) {
    const auto& source = input_bodies[i];
    bodies.push_back({static_cast<int>(i), outwardEdges(source.body_dbu, dbu), source.pins});
    auto& body = bodies.back();
    if (source.has_fixed_halo) {
      body.has_fixed_halo = true;
      body.fixed_halo_dbu = source.fixed_halo_dbu;
      const auto halo = outwardEdges(source.fixed_halo_dbu, dbu);
      for (int side = 0; side < 4; ++side) {
        body.fixed_side_halo[side] = halo[side] - body.edges[side];
      }
      occupied += clippedRectArea(source.fixed_halo_dbu, context.physical_core_um, dbu);
    } else {
      occupied += (source.body_dbu.get_width() / dbu + 2 * base) * (source.body_dbu.get_height() / dbu + 2 * base);
    }
  }
  const double free_area = std::max(kTolerance, context.core_area_um2 - occupied);
  const double util = context.stdcell_area_um2 / free_area;
  const double min_live = std::max(0.0, plan.nonpin_seam_max_um - 2 * base);
  const double ramp = std::clamp((0.65 - util) / 0.25, 0.0, 1.0);
  double extra_area = 0.0;
  for (auto& body : bodies) {
    if (body.has_fixed_halo) {
      result[body.index] = body.fixed_halo_dbu;
      continue;
    }
    body.halo.fill(base);
    for (int side = 0; side < 4; ++side) {
      const bool pin = body.pins.is_pin_side[side];
      const int cross = side ^ 1;
      const bool wall_blocked
          = pin && (core[cross] - body.edges[cross] <= base + row + kTolerance || core[cross ^ 2] - body.edges[cross ^ 2] <= base + row + kTolerance);
      const double side_escape = body.pins.side_flux[side] * (wall_blocked ? 1.25 : 1.0);
      const double ideal = pin ? std::max(base, units.snap((base_auto + side_escape) * scale)) : base;
      const double floor_halo = body.floor_halo[side] = pin ? std::max(base, units.snap(0.65 * ideal)) : base;
      const auto [gap, neighbor] = facingGap(body, side, bodies, core);
      const bool neighbor_fixed = neighbor && neighbor->has_fixed_halo;
      const double neighbor_base = neighbor_fixed ? neighbor->fixed_side_halo[side ^ 2] : base;
      const bool facing_pin = neighbor && neighbor->pins.is_pin_side[side ^ 2];
      double& halo = body.halo[side];
      if (!neighbor && gap <= base + 0.5 * min_live + kTolerance) {
        halo = std::max(base, units.snapUp(gap));
      } else if (neighbor_fixed && gap <= ideal + neighbor_base + min_live + kTolerance) {
        const double room = std::max(0.0, gap - neighbor_base);
        halo = room >= base - kTolerance ? std::max(base, units.snapDown(room)) : std::min(room, units.snapDown(room));
      } else if (!pin) {
        if (neighbor && !neighbor_fixed && !facing_pin && gap <= 2 * base + min_live + kTolerance) {
          halo = std::max(base, units.snapUp(gap / 2));
        }
      } else if (neighbor && !neighbor_fixed && gap <= ideal + (facing_pin ? ideal : base) + min_live + kTolerance) {
        halo = std::max(base, units.snapUp(facing_pin ? gap / 2 : gap - base));
      } else {
        const double target = units.snap(floor_halo + ramp * (ideal - floor_halo));
        const double clear = std::max(0.0, gap - (neighbor ? base + neighbor_base : base));
        const double share = facing_pin ? 0.25 : 0.35;
        halo = std::clamp(target, base, base + units.snapDown(clear * share));
        if (neighbor_fixed) {
          halo = std::min(halo, units.snapDown(std::max(0.0, gap - neighbor_base)));
        }
        body.budgeted[side] = std::max(0.0, halo - floor_halo);
        extra_area += body.budgeted[side] * (body.edges[side ^ 1] + body.edges[side ^ 3]);
      }
    }
  }
  const double area_scale = extra_area > 0.05 * free_area ? 0.05 * free_area / extra_area : 1.0;
  for (auto& body : bodies) {
    if (body.has_fixed_halo) {
      continue;
    }
    for (int side = 0; side < 4; ++side) {
      if (body.budgeted[side] > kTolerance && area_scale < 1) {
        body.halo[side] = body.floor_halo[side] + units.snapDown(body.budgeted[side] * area_scale);
      }
    }
    // Adjacent halo sides can jointly reach a diagonal obstacle missed by facing-gap checks.
    for (const auto& fixed : bodies) {
      if (!fixed.has_fixed_halo) {
        continue;
      }
      Edges room{};
      bool separated = false;
      for (int side = 0; side < 4; ++side) {
        room[side] = -fixed.edges[side ^ 2] - fixed.fixed_side_halo[side ^ 2] - body.edges[side];
        separated |= body.halo[side] <= room[side] + kTolerance;
      }
      if (!separated) {
        const auto side = std::max_element(room.begin(), room.end()) - room.begin();
        body.halo[side] = std::min(body.halo[side], units.snapDown(room[side]));
      }
    }
    auto edge = [&](int side) {
      const double expanded = std::max(body.edges[side], std::min(core[side], body.edges[side] + units.roundUm(body.halo[side])));
      return static_cast<int32_t>(std::llround(expanded * dbu));
    };
    result[body.index] = PlanarRect(-edge(kLeft), -edge(kBottom), edge(kRight), edge(kTop));
  }
  return result;
}

std::vector<RowRun> compressRowsToRuns(const std::vector<Row>& rows, const Database& database)
{
  struct RowKey
  {
    int32_t ll_x, ur_x, site_origin_x, site_pitch, row_height, ll_y;
  };
  std::vector<RowKey> items;
  items.reserve(rows.size());
  for (const auto& row : rows) {
    auto it = database.get_site_map().find(row.get_site_name());
    if (it == database.get_site_map().end() || it->second.get_width() <= 0) {
      continue;
    }
    const int32_t row_height = row.get_ur_y() - row.get_ll_y();
    if (row_height <= 0 || row.get_ur_x() <= row.get_ll_x()) {
      continue;
    }
    items.push_back({row.get_ll_x(), row.get_ur_x(), row.get_site_origin_x(), it->second.get_width(), row_height, row.get_ll_y()});
  }
  std::sort(items.begin(), items.end(), [](const RowKey& a, const RowKey& b) {
    return std::tie(a.ll_x, a.ur_x, a.site_origin_x, a.site_pitch, a.row_height, a.ll_y)
           < std::tie(b.ll_x, b.ur_x, b.site_origin_x, b.site_pitch, b.row_height, b.ll_y);
  });
  std::vector<RowRun> runs;
  for (const auto& item : items) {
    if (!runs.empty()) {
      auto& prev = runs.back();
      if (prev.ll_x == item.ll_x && prev.ur_x == item.ur_x && prev.site_origin_x == item.site_origin_x && prev.site_pitch == item.site_pitch
          && prev.row_height == item.row_height && item.ll_y == prev.y_first + prev.count * prev.row_height) {
        ++prev.count;
        continue;
      }
    }
    runs.push_back({item.ll_x, item.ur_x, item.site_origin_x, item.site_pitch, item.ll_y, item.row_height, 1});
  }
  return runs;
}

void emitBand(int32_t xl, int32_t xh, const RowRun& run, int32_t row_begin, int32_t row_end, int32_t min_channel_width_dbu, int64_t buffer_width_dbu,
              std::vector<BufferSiteBand>& bands)
{
  if (xh - xl < min_channel_width_dbu) {
    return;
  }
  const int64_t x_first = alignSite(xl, run.site_origin_x, run.site_pitch, true);
  const int64_t x_last = alignSite(static_cast<int64_t>(xh) - buffer_width_dbu, run.site_origin_x, run.site_pitch, false);
  if (x_first > x_last) {
    return;
  }
  const int64_t y_first = static_cast<int64_t>(run.y_first) + static_cast<int64_t>(row_begin) * run.row_height;
  const int64_t y_last = static_cast<int64_t>(run.y_first) + static_cast<int64_t>(row_end - 1) * run.row_height;
  bands.push_back({2 * x_first + buffer_width_dbu, 2 * x_last + buffer_width_dbu, 2 * y_first + run.row_height, 2 * y_last + run.row_height, 2 * run.site_pitch,
                   2 * static_cast<int64_t>(run.row_height)});
}

void mergeAdjacentBands(std::vector<BufferSiteBand>& bands)
{
  if (bands.size() <= 1) {
    return;
  }
  std::sort(bands.begin(), bands.end(), [](const BufferSiteBand& a, const BufferSiteBand& b) {
    return std::tie(a.x_first_2dbu, a.x_last_2dbu, a.site_pitch_2dbu, a.row_pitch_2dbu, a.y_first_2dbu, a.y_last_2dbu)
           < std::tie(b.x_first_2dbu, b.x_last_2dbu, b.site_pitch_2dbu, b.row_pitch_2dbu, b.y_first_2dbu, b.y_last_2dbu);
  });
  size_t out = 0;
  for (const auto& cur : bands) {
    if (out > 0) {
      auto& prev = bands[out - 1];
      if (prev.x_first_2dbu == cur.x_first_2dbu && prev.x_last_2dbu == cur.x_last_2dbu && prev.site_pitch_2dbu == cur.site_pitch_2dbu
          && prev.row_pitch_2dbu == cur.row_pitch_2dbu && cur.y_first_2dbu == prev.y_last_2dbu + prev.row_pitch_2dbu) {
        prev.y_last_2dbu = cur.y_last_2dbu;
        continue;
      }
    }
    bands[out++] = cur;
  }
  bands.resize(out);
}

std::vector<BufferSiteBand> buildBufferSiteBands(const std::vector<PlanarRect>& halos, const BufferAccessContext& context)
{
  std::vector<BufferSiteBand> bands;
  std::vector<RowRun> runs = context.row_runs;
  if (runs.empty()) {
    const double dbu = static_cast<double>(context.grid.dbu_per_um);
    const int32_t site_pitch = static_cast<int32_t>(std::llround(context.site_width_um * dbu));
    const int32_t row_height = static_cast<int32_t>(std::llround(context.row_height_um * dbu));
    if (dbu > 0.0 && site_pitch > 0 && row_height > 0) {
      const int32_t ll_x = static_cast<int32_t>(std::ceil(context.physical_core_um[0] * dbu - kEps));
      const int32_t ll_y = static_cast<int32_t>(std::ceil(context.physical_core_um[1] * dbu - kEps));
      const int32_t ur_x = static_cast<int32_t>(std::floor(context.physical_core_um[2] * dbu + kEps));
      const int32_t ur_y = static_cast<int32_t>(std::floor(context.physical_core_um[3] * dbu + kEps));
      const int32_t count = ur_y > ll_y ? (ur_y - ll_y) / row_height : 0;
      if (ur_x > ll_x && count > 0) {
        runs.push_back({ll_x, ur_x, ll_x, site_pitch, ll_y, row_height, count});
      }
    }
  }
  struct BlockedSpan
  {
    int32_t row_begin, row_end, x_lo, x_hi;
  };
  std::vector<BlockedSpan> spans;
  std::vector<int32_t> breaks;
  std::vector<std::pair<int32_t, int32_t>> active_x;

  for (const auto& run : runs) {
    if (run.count <= 0 || run.site_pitch <= 0 || run.row_height <= 0 || run.ur_x <= run.ll_x) {
      continue;
    }
    const int64_t buffer_width_dbu = std::max<int64_t>(run.site_pitch, context.min_buffer_width_dbu);
    spans.clear();
    breaks = {0, run.count};
    for (const auto& halo : halos) {
      if (halo.get_ll_x() >= halo.get_ur_x() || halo.get_ll_y() >= halo.get_ur_y()) {
        continue;
      }
      const int64_t row_begin_raw = floorDiv(static_cast<int64_t>(halo.get_ll_y()) - context.rail_margin_dbu - run.y_first, run.row_height);
      const int64_t row_end_raw = -floorDiv(run.y_first - (static_cast<int64_t>(halo.get_ur_y()) + context.rail_margin_dbu), run.row_height);
      const int32_t row_begin = static_cast<int32_t>(std::clamp<int64_t>(row_begin_raw, 0, run.count));
      const int32_t row_end = static_cast<int32_t>(std::clamp<int64_t>(row_end_raw, 0, run.count));
      if (row_begin >= row_end) {
        continue;
      }
      const int64_t x_lo = std::max<int64_t>(run.ll_x, alignSite(halo.get_ll_x(), run.site_origin_x, run.site_pitch, false));
      const int64_t x_hi = std::min<int64_t>(run.ur_x, alignSite(halo.get_ur_x(), run.site_origin_x, run.site_pitch, true));
      if (x_lo >= x_hi) {
        continue;
      }
      spans.push_back({row_begin, row_end, static_cast<int32_t>(x_lo), static_cast<int32_t>(x_hi)});
      breaks.push_back(row_begin);
      breaks.push_back(row_end);
    }
    std::sort(breaks.begin(), breaks.end());
    breaks.erase(std::unique(breaks.begin(), breaks.end()), breaks.end());

    for (size_t break_idx = 0; break_idx + 1 < breaks.size(); ++break_idx) {
      const int32_t band_begin = breaks[break_idx], band_end = breaks[break_idx + 1];
      if (band_begin >= band_end) {
        continue;
      }
      active_x.clear();
      for (const auto& span : spans) {
        if (span.row_begin <= band_begin && span.row_end >= band_end) {
          active_x.emplace_back(span.x_lo, span.x_hi);
        }
      }
      std::sort(active_x.begin(), active_x.end());
      int32_t cursor_x = run.ll_x;
      for (const auto& [lo, hi] : active_x) {
        if (cursor_x < lo) {
          emitBand(cursor_x, lo, run, band_begin, band_end, context.min_pg_channel_width_dbu, buffer_width_dbu, bands);
        }
        cursor_x = std::max(cursor_x, hi);
      }
      if (cursor_x < run.ur_x) {
        emitBand(cursor_x, run.ur_x, run, band_begin, band_end, context.min_pg_channel_width_dbu, buffer_width_dbu, bands);
      }
    }
  }
  mergeAdjacentBands(bands);
  return bands;
}

HaloEvalBody makeHaloBody(int id, const MPMacro& macro, const BufferAccessContext& context)
{
  const double dbu = static_cast<double>(context.grid.dbu_per_um);
  HaloEvalBody body;
  body.id = id;
  body.body_dbu = PlanarRect(static_cast<int32_t>(std::llround(macro.x * dbu)), static_cast<int32_t>(std::llround(macro.y * dbu)),
                             static_cast<int32_t>(std::llround((macro.x + macro.w) * dbu)), static_cast<int32_t>(std::llround((macro.y + macro.h) * dbu)));
  if (auto it = context.master_pin_demands.find(macro.master_name); it != context.master_pin_demands.end()) {
    body.pins = orientPinDemand(it->second, macro.orient);
  }
  return body;
}

int64_t nearestBufferDistance2Dbu(int64_t query_x_2dbu, int64_t query_y_2dbu, const std::vector<BufferSiteBand>& bands)
{
  auto axis_distance = [](int64_t query, int64_t first, int64_t last, int64_t pitch) -> int64_t {
    if (query <= first) {
      return first - query;
    }
    if (query >= last) {
      return query - last;
    }
    if (pitch <= 0) {
      return 0;
    }
    const int64_t rem = (query - first) % pitch;
    return std::min(rem, pitch - rem);
  };
  int64_t best = std::numeric_limits<int64_t>::max();
  for (const auto& band : bands) {
    const int64_t dx = axis_distance(query_x_2dbu, band.x_first_2dbu, band.x_last_2dbu, band.site_pitch_2dbu);
    if (dx >= best) {
      continue;
    }
    const int64_t dy = axis_distance(query_y_2dbu, band.y_first_2dbu, band.y_last_2dbu, band.row_pitch_2dbu);
    if (dy < best - dx) {
      best = dx + dy;
    }
  }
  return best;
}

BufferAccessMetrics evaluateBufferAccessOnBands(const Macros& placed, const std::vector<BufferSiteBand>& bands, const BufferAccessContext& context,
                                                double reach_um, bool include_fixed)
{
  BufferAccessMetrics metrics;
  metrics.band_count = static_cast<int>(bands.size());
  metrics.has_capacity = !bands.empty();
  const double dbu = static_cast<double>(context.grid.dbu_per_um);
  if (placed.empty() || dbu <= 0.0) {
    return metrics;
  }
  if (bands.empty()) {
    metrics.max_distance_um = INFINITY;
    metrics.p95_distance_um = INFINITY;
    metrics.excess = reach_um > kEps ? 1.0 : 0.0;
    metrics.worst_macro_index = 0;
    metrics.violating_count = reach_um > kEps ? static_cast<int>(placed.size()) : 0;
    return metrics;
  }

  std::vector<double> distances;
  distances.reserve(placed.size());
  for (size_t i = 0; i < placed.size(); ++i) {
    const auto& macro = placed[i];
    Point pin_point{macro.x + 0.5 * macro.w, macro.y + 0.5 * macro.h};
    if (macro.pin_side == "left" || macro.pin_side == "bottom" || macro.pin_side == "right" || macro.pin_side == "top") {
      const Point local = macro.pin_side == "left"     ? Point{0.0, 0.5 * macro.h}
                          : macro.pin_side == "bottom" ? Point{0.5 * macro.w, 0.0}
                          : macro.pin_side == "right"  ? Point{macro.w, 0.5 * macro.h}
                                                       : Point{0.5 * macro.w, macro.h};
      const auto [dx, dy] = orientPoint(local, macro.w, macro.h, macro.orient);
      pin_point = {macro.x + dx, macro.y + dy};
    }
    const int64_t query_x_2dbu = std::llround(2.0 * pin_point.first * dbu);
    const int64_t query_y_2dbu = std::llround(2.0 * pin_point.second * dbu);
    const int64_t dist_2dbu = nearestBufferDistance2Dbu(query_x_2dbu, query_y_2dbu, bands);
    const double distance_um = dist_2dbu == std::numeric_limits<int64_t>::max() ? INFINITY : static_cast<double>(dist_2dbu) / (2.0 * dbu);
    distances.push_back(distance_um);
    if (distance_um > metrics.max_distance_um || metrics.worst_macro_index < 0) {
      metrics.max_distance_um = distance_um;
      metrics.worst_macro_index = static_cast<int>(i);
    }
    if (reach_um > kEps && distance_um > reach_um + kEps) {
      double isolated_um = 0.0;
      if (macro.pin_side.empty() || std::max(macro.w, macro.h) > reach_um + kEps) {
        std::vector<HaloEvalBody> single;
        single.reserve(1 + (include_fixed ? context.fixed_bodies.size() : 0));
        single.push_back(makeHaloBody(static_cast<int>(i), macro, context));
        if (include_fixed) {
          for (const auto& fixed_body : context.fixed_bodies) {
            if (macro.instance_idx >= 0 && fixed_body.id == macro.instance_idx) {
              continue;
            }
            single.push_back(fixed_body);
          }
        }
        const auto isolated_bands = buildBufferSiteBands(evaluateMacroHalos(single, context), context);
        if (!isolated_bands.empty()) {
          const int64_t isolated_2dbu = nearestBufferDistance2Dbu(query_x_2dbu, query_y_2dbu, isolated_bands);
          if (isolated_2dbu != std::numeric_limits<int64_t>::max()) {
            isolated_um = static_cast<double>(isolated_2dbu) / (2.0 * dbu);
          }
        }
      }
      const double allowed = std::max(reach_um, isolated_um);
      const double excess = !std::isfinite(distance_um) ? 1.0 : (distance_um <= allowed + kEps ? 0.0 : (distance_um - allowed) / distance_um);
      if (excess > kEps) {
        ++metrics.violating_count;
        metrics.excess = std::max(metrics.excess, excess);
      }
    }
  }
  std::sort(distances.begin(), distances.end());
  const size_t p95_idx = std::min(distances.size() - 1, static_cast<size_t>(std::floor(0.95 * (distances.size() - 1))));
  metrics.p95_distance_um = distances[p95_idx];
  return metrics;
}

}  // namespace

std::map<int32_t, PlanarRect> computeDynamicMacroHalos(const Database& database, const Config&, const AdaptiveHaloPlan& plan)
{
  const double dbu = database.get_micron_dbu();
  const auto& core = database.get_core();
  const auto cells = coreCells(database, true, core);
  BufferAccessContext context;
  context.halo_plan = plan;
  context.physical_core_um = {core.get_ll_x() / dbu, core.get_ll_y() / dbu, core.get_ur_x() / dbu, core.get_ur_y() / dbu};
  context.grid = {database.get_micron_dbu(), std::max(1, database.get_manufacture_grid())};
  context.stdcell_area_um2 = cells.stdcell_area;
  context.core_area_um2 = cells.core_area;
  context.row_height_um = plan.row_height_um;
  context.dynamic_halo = true;

  std::map<std::string, PinDemand> local_demands;
  std::vector<HaloEvalBody> bodies;
  bodies.reserve(cells.macros.size());
  for (int idx : cells.macros) {
    const auto& instance = database.get_instance_list()[idx];
    const auto& master_name = instance.get_master_name();
    auto [it, added] = local_demands.try_emplace(master_name);
    if (added) {
      it->second = pinDemand(database.get_cell_master_map().at(master_name), PlacementOrientation::kN, plan);
    }
    HaloEvalBody body;
    body.id = idx;
    body.body_dbu = instance.get_bounding_rect();
    body.pins = orientPinDemand(it->second, instance.get_orient());
    body.has_fixed_halo = instance.has_imported_placement_halo();
    if (body.has_fixed_halo) {
      body.fixed_halo_dbu = instance.get_imported_placement_halo_rect();
    }
    bodies.push_back(std::move(body));
  }
  const auto halos = evaluateMacroHalos(bodies, context);
  std::map<int32_t, PlanarRect> result;
  for (size_t i = 0; i < bodies.size(); ++i) {
    result.emplace(bodies[i].id, halos[i]);
  }
  return result;
}

std::shared_ptr<const BufferAccessContext> buildBufferAccessContext(const Database& database, const Config& config, const AdaptiveHaloPlan& plan,
                                                                    int32_t min_pg_channel_width_dbu, const Core* sizing_core)
{
  auto context = std::make_shared<BufferAccessContext>();
  const double dbu = static_cast<double>(database.get_micron_dbu());
  const auto& core = sizing_core ? *sizing_core : database.get_core();
  context->halo_plan = plan;
  if (!config.macro_adaptive_halo_spacing) {
    context->halo_plan.nonpin_halo_um = config.macro_placement_halo;
  }
  context->physical_core_um = {core.get_ll_x() / dbu, core.get_ll_y() / dbu, core.get_ur_x() / dbu, core.get_ur_y() / dbu};
  context->grid = {database.get_micron_dbu(), std::max(1, database.get_manufacture_grid())};
  context->core_area_um2 = (core.get_width() / dbu) * (core.get_height() / dbu);
  context->row_height_um = plan.row_height_um;
  context->static_halo_um = config.macro_adaptive_halo_spacing ? plan.nonpin_halo_um : config.macro_placement_halo;
  context->dynamic_halo = config.macro_dynamic_halo;
  context->min_pg_channel_width_dbu = std::max(0, min_pg_channel_width_dbu);

  for (const auto& rail : config.pg_rail_list) {
    const int32_t width = FPUTIL.transMicronToDBU(rail.get_width_micron(), database.get_micron_dbu());
    if (width > 0) {
      context->rail_margin_dbu = std::max<int64_t>(context->rail_margin_dbu, width / 2 + 1);
    }
  }

  if (!sizing_core) {
    context->row_runs = compressRowsToRuns(database.get_row_list(), database);
  }
  if (!context->row_runs.empty()) {
    context->site_width_um = context->row_runs.front().site_pitch / dbu;
  } else if (auto it = database.get_site_map().find(core.get_core_site_name()); it != database.get_site_map().end() && it->second.get_width() > 0) {
    context->site_width_um = it->second.get_width() / dbu;
  }
  const int64_t site_pitch = std::max<int64_t>(1, std::llround(context->site_width_um * dbu));
  const int64_t row_height_dbu = std::max<int64_t>(1, std::llround(context->row_height_um * dbu));
  std::vector<int64_t> single_io_widths;
  for (const auto& [name, master] : database.get_cell_master_map()) {
    if (master.get_block() || isPeripheral(master) || master.get_sequential() || master.get_width() <= 0 || master.get_height() != row_height_dbu
        || master.get_signal_pin_count() != 2) {
      continue;
    }
    int input_pins = 0, output_pins = 0, other_pins = 0;
    const auto& pg_pins = master.get_pg_pin_types();
    for (const auto& [pin_name, dir] : master.get_pin_directions()) {
      if (pg_pins.contains(pin_name)) {
        continue;
      }
      if (dir == IOPinDirection::kInput) {
        ++input_pins;
      } else if (dir == IOPinDirection::kOutput) {
        ++output_pins;
      } else {
        ++other_pins;
      }
    }
    if (input_pins == 1 && output_pins == 1 && other_pins == 0) {
      single_io_widths.push_back(master.get_width());
    }
  }
  int64_t inferred_buffer_width_dbu = 0;
  if (!single_io_widths.empty()) {
    std::sort(single_io_widths.begin(), single_io_widths.end());
    const size_t p95_idx = std::min(single_io_widths.size() - 1, static_cast<size_t>(std::floor(0.95 * (single_io_widths.size() - 1))));
    inferred_buffer_width_dbu = alignSite(single_io_widths[p95_idx], 0, site_pitch, true);
  }
  context->min_buffer_width_dbu = std::max<int64_t>({site_pitch, context->min_pg_channel_width_dbu, inferred_buffer_width_dbu});

  const auto& instances = database.get_instance_list();
  for (size_t idx = 0; idx < instances.size(); ++idx) {
    const auto& cell = instances[idx];
    auto it = database.get_cell_master_map().find(cell.get_master_name());
    if (cell.is_delete_instance() || it == database.get_cell_master_map().end() || isPeripheral(it->second)) {
      continue;
    }
    const CellMaster& master = it->second;
    if (!cell.get_macro()) {
      if (isMovableStdcell(cell, master)) {
        context->stdcell_area_um2 += (master.get_width() / dbu) * (master.get_height() / dbu);
      }
      continue;
    }
    auto [pin_iter, added] = context->master_pin_demands.try_emplace(cell.get_master_name());
    if (added) {
      pin_iter->second = pinDemand(master, PlacementOrientation::kN, context->halo_plan);
    }
    if (!outsideCore(cell, core) && cell.get_fixed() && cell.get_placed()) {
      HaloEvalBody body;
      body.id = static_cast<int>(idx);
      body.body_dbu = cell.get_bounding_rect();
      body.pins = orientPinDemand(pin_iter->second, cell.get_orient());
      body.has_fixed_halo = cell.has_imported_placement_halo();
      if (body.has_fixed_halo) {
        body.fixed_halo_dbu = cell.get_imported_placement_halo_rect();
      }
      context->fixed_bodies.push_back(std::move(body));
    }
  }
  return context;
}

ArrayChannels arrayChannels(const DrcAwareOptions& opts)
{
  if (!opts.buffer_access || !(opts.buffer_reach_um.value_or(0.0) > 0.0)) {
    return {};
  }
  const auto& context = *opts.buffer_access;
  const auto& plan = context.halo_plan;
  const double dbu = context.grid.dbu_per_um;
  const double row = opts.row_height_um;
  const double site = std::max(context.site_width_um, opts.site_width_um);
  double halo = std::max(opts.halo_um, context.static_halo_um);
  double min_live = 2 * row;
  if (context.dynamic_halo) {
    // A seam at the closing threshold is consumed by the two facing halos.
    min_live = std::max(min_live, plan.nonpin_seam_max_um - 2 * plan.nonpin_halo_um);
    const HaloScale units{dbu, row};
    for (const auto& [name, pins] : context.master_pin_demands) {
      const double flux = *std::max_element(pins.side_flux.begin(), pins.side_flux.end());
      if (flux > 0) {
        // Include the wall penalty used by evaluateMacroHalos for a blocked escape direction.
        halo = std::max(halo, units.snap((plan.nonpin_auto_um + 1.25 * flux) * plan.user_scale));
      }
    }
  }
  // One extra pitch absorbs outward site/row rounding at the two cut edges.
  const double width = snapRowUp(std::max(min_live, context.min_buffer_width_dbu / dbu), 0, site) + site;
  const double height = min_live + row + 2 * context.rail_margin_dbu / dbu;
  return {*opts.buffer_reach_um, 2 * halo + width, 2 * halo + height};
}

std::optional<double> resolveBufferReach(const Config& config, const AdaptiveHaloPlan& plan, std::string* source)
{
  if (!config.macro_adaptive_halo_spacing) {
    if (source) {
      *source = "disabled";
    }
    return std::nullopt;
  }
  // Single-hop wire reach from distributed RC on the uppermost H/V signal layers:
  // r = R_sq / W, c_eff = C_area * W + 4 * C_edge, L = sqrt(2 * tau / (r * c_eff)).
  constexpr double kMaxPureWireElmorePs = 50.0;
  const auto& layers = !plan.routing.capacity_layers.empty() ? plan.routing.capacity_layers : plan.routing.interval_layers;
  std::optional<std::pair<std::string, double>> top_h_rc, top_v_rc;
  for (const auto& layer : layers) {
    if (layer.resistance_per_sq <= kEps || layer.wire_width_um <= kEps) {
      continue;
    }
    const double c_eff = layer.capacitance_per_sq_um * layer.wire_width_um + 4.0 * layer.edge_capacitance_per_um;
    if (c_eff <= kEps) {
      continue;
    }
    const double rc_ps_per_um2 = (layer.resistance_per_sq / layer.wire_width_um) * c_eff;
    if (layer.direction == Direction::kHorizontal) {
      top_h_rc = {layer.name, rc_ps_per_um2};
    } else if (layer.direction == Direction::kVertical) {
      top_v_rc = {layer.name, rc_ps_per_um2};
    }
  }
  if (top_h_rc || top_v_rc) {
    const double rc_eff = (top_h_rc && top_v_rc) ? 0.5 * (top_h_rc->second + top_v_rc->second) : (top_h_rc ? top_h_rc->second : top_v_rc->second);
    if (source) {
      *source = "lef_rc_model(" + (top_v_rc ? top_v_rc->first : "") + (top_v_rc && top_h_rc ? "+" : "") + (top_h_rc ? top_h_rc->first : "") + ")";
    }
    return std::sqrt(2.0 * kMaxPureWireElmorePs / rc_eff);
  }
  if (source) {
    *source = "disabled_no_rc";
  }
  return std::nullopt;
}

BufferAccessMetrics evaluateBufferAccess(const Macros& placed, const BufferAccessContext& context, double reach_um, bool include_fixed)
{
  std::vector<HaloEvalBody> bodies;
  bodies.reserve(placed.size() + (include_fixed ? context.fixed_bodies.size() : 0));
  for (size_t i = 0; i < placed.size(); ++i) {
    bodies.push_back(makeHaloBody(static_cast<int>(i), placed[i], context));
  }
  if (include_fixed) {
    bodies.insert(bodies.end(), context.fixed_bodies.begin(), context.fixed_bodies.end());
  }
  return evaluateBufferAccessOnBands(placed, buildBufferSiteBands(evaluateMacroHalos(bodies, context), context), context, reach_um, include_fixed);
}

BufferAccessMetrics evaluateBufferAccessOnRows(const Macros& placed, const std::vector<Row>& usable_rows, const Database& database,
                                               const BufferAccessContext& context, double reach_um, bool include_fixed)
{
  std::vector<BufferSiteBand> bands;
  for (const auto& run : compressRowsToRuns(usable_rows, database)) {
    const int64_t buffer_width_dbu = std::max<int64_t>(run.site_pitch, context.min_buffer_width_dbu);
    emitBand(run.ll_x, run.ur_x, run, 0, run.count, context.min_pg_channel_width_dbu, buffer_width_dbu, bands);
  }
  mergeAdjacentBands(bands);
  return evaluateBufferAccessOnBands(placed, bands, context, reach_um, include_fixed);
}

BufferAccessMetrics evaluateCornerBufferAccess(const Layout& layout, const Macros& macros, const BufferAccessContext& context, Point anchor_origin_um,
                                               double reach_um)
{
  Macros placed;
  placed.reserve(layout.positions.size());
  for (const auto& [idx, pos] : layout.positions) {
    MPMacro item = macros[idx];
    item.x = anchor_origin_um.first + pos.first;
    item.y = anchor_origin_um.second + pos.second;
    item.orient = orientMacroInward(item, context.physical_core_um, false, false);
    placed.push_back(std::move(item));
  }
  return evaluateBufferAccess(placed, context, reach_um, false);
}

std::vector<MacroRoutingBlockage> computeSoleLayerBlockages(const Database& database, const Config& config)
{
  std::vector<MacroRoutingBlockage> result;
  const auto signal_layers = signalLayers(database, config);
  std::map<std::string, std::optional<std::string>> cache;
  for (int idx : coreCells(database, true, database.get_core()).macros) {
    const auto& instance = database.get_instance_list()[idx];
    const auto& name = instance.get_master_name();
    auto [entry, inserted] = cache.try_emplace(name);
    if (inserted) {
      entry->second = soleLayer(database.get_cell_master_map().at(name), signal_layers);
    }
    if (entry->second) {
      result.push_back({*entry->second, instance.get_bounding_rect(), true});
    }
  }
  return result;
}

void populateMacroRoutingCapacities(const Database& database, const Config& config, const AdaptiveHaloPlan& plan, Macros& macros, DrcAwareOptions& opts)
{
  opts.site_width_um = siteWidth(database);
  const auto& profile = plan.routing;
  std::vector<std::string> candidate_layers;
  for (const auto& layer : profile.capacity_layers) {
    candidate_layers.push_back(layer.name);
  }
  auto sum_caps = [&](const std::vector<std::string>& names) {
    Point capacity{};
    for (const auto& layer : profile.capacity_layers) {
      if (std::find(names.begin(), names.end(), layer.name) != names.end()) {
        (layer.direction == Direction::kHorizontal ? capacity.first : capacity.second) += 1.0 / layer.pitch_um;
      }
    }
    return capacity;
  };
  const auto [h_cap, v_cap] = sum_caps(candidate_layers);
  opts.h_tracks_per_um = candidate_layers.empty() || profile.unknown_h ? std::nullopt : std::optional{h_cap};
  opts.v_tracks_per_um = candidate_layers.empty() || profile.unknown_v ? std::nullopt : std::optional{v_cap};
  struct OverMacroInfo
  {
    Point capacity{};
    bool unknown_h = false;
    bool unknown_v = false;
  };
  std::map<std::string, OverMacroInfo> over_cache;
  for (auto& macro : macros) {
    auto [entry, inserted] = over_cache.try_emplace(macro.master_name);
    if (inserted) {
      const auto& master = database.get_cell_master_map().at(macro.master_name);
      auto available = availableLayers(master, candidate_layers, 0.50);
      auto blocked = config.macro_sole_layer_blockage ? soleLayer(master, plan.signal_layers) : std::nullopt;
      if (blocked) {
        std::erase(available, *blocked);
      }
      entry->second.capacity = sum_caps(available);
      auto has_unknown_over = [&](const std::vector<std::string>& layers) {
        if (layers.empty()) {
          return false;
        }
        auto avail = availableLayers(master, layers, 0.50);
        if (blocked) {
          std::erase(avail, *blocked);
        }
        return !avail.empty();
      };
      if (profile.unknown_h) {
        entry->second.unknown_h = has_unknown_over(profile.unknown_h_layers);
      }
      if (profile.unknown_v) {
        entry->second.unknown_v = has_unknown_over(profile.unknown_v_layers);
      }
    }
    macro.over_h_tracks_per_um = entry->second.capacity.first;
    macro.over_v_tracks_per_um = entry->second.capacity.second;
    macro.unknown_over_h = entry->second.unknown_h;
    macro.unknown_over_v = entry->second.unknown_v;
  }
}

}  // namespace ifp::mp
