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
#include <numeric>
#include <tuple>

#include "Logger.hpp"
#include "MPPlacementUtil.hpp"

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
    profile.interval_layers.push_back({name, dir, (pitch > 0 ? pitch : layerPitch(layer)) / dbu});
  }
  const size_t first = config.macro_route_bottom_layer.empty() && names.size() > 1 ? 1 : 0;
  profile.track_pitch_um = trackPitch(profile.interval_layers, first, row);
  for (size_t i = first; i < names.size(); ++i) {
    const auto& layer = profile.interval_layers[i];
    if (layer.pitch_um <= 0 || (layer.direction != Direction::kHorizontal && layer.direction != Direction::kVertical)) {
      profile.unknown_h |= layer.direction != Direction::kVertical;
      profile.unknown_v |= layer.direction != Direction::kHorizontal;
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

CoreCells coreCells(const Database& database, bool placed_only)
{
  const auto& core = database.get_core();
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
  double total_flux = 0;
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

Edges outwardEdges(const PlanarRect& rect, double dbu)
{
  return {-(rect.get_ll_x() / dbu), -(rect.get_ll_y() / dbu), rect.get_ur_x() / dbu, rect.get_ur_y() / dbu};
}

double importedHaloArea(const Instance& instance, const Core& core, double dbu)
{
  const auto& halo = instance.get_imported_placement_halo_rect();
  const auto w = std::min(halo.get_ur_x(), core.get_ur_x()) - std::max(halo.get_ll_x(), core.get_ll_x());
  const auto h = std::min(halo.get_ur_y(), core.get_ur_y()) - std::max(halo.get_ll_y(), core.get_ll_y());
  return (std::max(0, w) / dbu) * (std::max(0, h) / dbu);
}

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

AdaptiveHaloPlan deriveAdaptiveHaloAndSpacing(const Database& database, const Config& config)
{
  AdaptiveHaloPlan plan;
  plan.signal_layers = signalLayers(database, config);
  const double row = plan.row_height_um = rowHeight(database);
  plan.routing = routingProfile(database, config, plan.signal_layers, row);
  plan.track_pitch_um = plan.routing.track_pitch_um;
  const HaloScale units{static_cast<double>(database.get_micron_dbu()), row};
  const double minimum = plan.min_halo_um = units.snap(4 * row);
  const auto cells = coreCells(database, false);
  const double dbu = database.get_micron_dbu();
  std::map<std::string, int> counts, movable_counts, automatic_counts;
  double occupied = 0;
  for (int idx : cells.macros) {
    const auto& cell = database.get_instance_list()[idx];
    ++counts[cell.get_master_name()];
    if (!cell.get_fixed() || !cell.get_placed()) {
      ++movable_counts[cell.get_master_name()];
    }
    if (cell.has_imported_placement_halo()) {
      occupied += importedHaloArea(cell, database.get_core(), dbu);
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

std::map<int32_t, PlanarRect> computeDynamicMacroHalos(const Database& database, const Config&, const AdaptiveHaloPlan& plan)
{
  std::map<int32_t, PlanarRect> result;
  const double dbu = database.get_micron_dbu();
  const double row = plan.row_height_um;
  const HaloScale units{dbu, row};
  const double base = plan.nonpin_halo_um;
  const double scale = plan.user_scale;
  const double base_auto = plan.nonpin_auto_um > kTolerance ? plan.nonpin_auto_um : (scale > kTolerance ? base / scale : plan.min_halo_um);
  const auto cells = coreCells(database, true);
  if (base <= kTolerance && plan.pin_halo_ref_um <= kTolerance) {
    for (int idx : cells.macros) {
      const auto& cell = database.get_instance_list()[idx];
      result.emplace(idx, cell.has_imported_placement_halo() ? cell.get_imported_placement_halo_rect() : cell.get_bounding_rect());
    }
    return result;
  }
  const auto core = outwardEdges(database.get_core(), dbu);
  std::vector<MacroBody> bodies;
  double occupied = 0;
  for (int idx : cells.macros) {
    const auto& instance = database.get_instance_list()[idx];
    const auto& master = database.get_cell_master_map().at(instance.get_master_name());
    const auto& rect = instance.get_bounding_rect();
    bodies.push_back({idx, outwardEdges(rect, dbu), pinDemand(master, instance.get_orient(), plan)});
    auto& body = bodies.back();
    if (instance.has_imported_placement_halo()) {
      body.has_fixed_halo = true;
      const auto halo = outwardEdges(instance.get_imported_placement_halo_rect(), dbu);
      for (int side = 0; side < 4; ++side) {
        body.fixed_side_halo[side] = halo[side] - body.edges[side];
      }
      occupied += importedHaloArea(instance, database.get_core(), dbu);
    } else {
      occupied += (rect.get_width() / dbu + 2 * base) * (rect.get_height() / dbu + 2 * base);
    }
  }
  const double free_area = std::max(kTolerance, cells.core_area - occupied);
  const double util = cells.stdcell_area / free_area;
  const double min_live = std::max(0.0, plan.nonpin_seam_max_um - 2 * base);
  const double ramp = std::clamp((0.65 - util) / 0.25, 0.0, 1.0);
  double extra_area = 0;
  for (auto& body : bodies) {
    if (body.has_fixed_halo) {
      result.emplace(body.index, database.get_instance_list()[body.index].get_imported_placement_halo_rect());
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
        // Only this side can expand toward a fixed halo.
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
    result.emplace(body.index, PlanarRect(-edge(kLeft), -edge(kBottom), edge(kRight), edge(kTop)));
  }
  return result;
}

std::vector<MacroRoutingBlockage> computeSoleLayerBlockages(const Database& database, const Config& config)
{
  std::vector<MacroRoutingBlockage> result;
  const auto signal_layers = signalLayers(database, config);
  std::map<std::string, std::optional<std::string>> cache;
  for (int idx : coreCells(database, true).macros) {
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
  std::map<std::string, Point> over_cache;
  for (auto& macro : macros) {
    auto [entry, inserted] = over_cache.try_emplace(macro.master_name);
    if (inserted) {
      const auto& master = database.get_cell_master_map().at(macro.master_name);
      auto available = availableLayers(master, candidate_layers, 0.50);
      if (config.macro_sole_layer_blockage) {
        if (auto blocked = soleLayer(master, plan.signal_layers)) {
          std::erase(available, *blocked);
        }
      }
      entry->second = sum_caps(available);
    }
    macro.over_h_tracks_per_um = entry->second.first;
    macro.over_v_tracks_per_um = entry->second.second;
  }
}

}  // namespace ifp::mp
