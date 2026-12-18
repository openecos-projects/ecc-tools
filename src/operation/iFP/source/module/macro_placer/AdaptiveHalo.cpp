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

#include "MPPlacementUtil.hpp"

namespace ifp::mp {
namespace {

constexpr double kTolerance = 1e-6;

double roundUm(double value)
{
  return std::nearbyint(value * 10000) / 10000;
}

double snap(double value, double row)
{
  return roundUm(std::nearbyint(value / row) * row);
}

double snapDown(double value, double row)
{
  return row <= 0 ? 0 : roundUm(std::floor(std::max(0.0, value) / row + 1e-9) * row);
}

double snapUp(double value, double row)
{
  return roundUm(std::ceil(std::max(0.0, value) / row - kTolerance) * row);
}

double rowHeight(const Database& database)
{
  const double dbu = database.get_micron_dbu();
  const auto& rows = database.get_new_row_list().empty() ? database.get_row_list() : database.get_new_row_list();
  std::set<int> origins;
  for (const auto& row : rows) {
    origins.insert(row.get_y());
  }
  if (origins.size() > 1) {
    std::vector<int> deltas;
    for (auto it = std::next(origins.begin()); it != origins.end(); ++it) {
      deltas.push_back(*it - *std::prev(it));
    }
    std::sort(deltas.begin(), deltas.end());
    return deltas[deltas.size() / 2] / dbu;
  }
  const auto site = database.get_site_map().find(database.get_core().get_core_site_name());
  if (site != database.get_site_map().end() && site->second.get_height() > 0) {
    return site->second.get_height() / dbu;
  }
  if (!rows.empty() && rows.front().get_height() > 0) {
    return rows.front().get_height() / dbu;
  }
  std::vector<int> heights;
  for (const auto& [name, candidate] : database.get_site_map()) {
    if (candidate.get_site_class() == SiteClass::kCore && candidate.get_height() > 0) {
      heights.push_back(candidate.get_height());
    }
  }
  if (heights.empty()) {
    for (const auto& [name, master] : database.get_cell_master_map()) {
      if (!isPeripheral(master) && !master.get_block() && master.get_height() > 0) {
        heights.push_back(master.get_height());
      }
    }
  }
  std::sort(heights.begin(), heights.end());
  return heights.empty() ? 1.4 : heights[heights.size() / 2] / dbu;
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
  return layer.get_pitch_x() > 0 ? layer.get_pitch_x() : layer.get_pitch_y();
}

double trackPitch(const Database& database, const std::vector<std::string>& layers, bool skip_first)
{
  std::vector<int> pitches;
  const auto& tracks = database.get_new_track_list().empty() ? database.get_track_list() : database.get_new_track_list();
  for (size_t idx = tracks.size() > 1 ? 1 : 0; idx < tracks.size() && idx < 5; ++idx) {
    const auto& track = tracks[idx];
    const int pitch = std::min(track.get_x_pitch(), track.get_y_pitch());
    if (pitch > 0) {
      pitches.push_back(pitch);
    }
  }
  if (pitches.empty()) {
    for (size_t idx = skip_first && layers.size() > 1 ? 1 : 0; idx < layers.size() && pitches.size() < 4; ++idx) {
      const int pitch = layerPitch(*findLayer(database, layers[idx]));
      if (pitch > 0) {
        pitches.push_back(pitch);
      }
    }
  }
  std::sort(pitches.begin(), pitches.end());
  return pitches.empty() ? 0.2 : static_cast<double>(pitches[pitches.size() / 2]) / database.get_micron_dbu();
}

std::vector<std::string> availableLayers(const CellMaster& master, const std::vector<std::string>& layers, double threshold)
{
  std::map<std::string, double> covered;
  for (const auto* shapes : {&master.get_obs_only_shapes(), &master.get_pg_pin_shapes()}) {
    for (const auto& shape : *shapes) {
      covered[shape.get_layer_name()] += std::abs(static_cast<double>(shape.get_width()) * shape.get_height());
    }
  }
  const double area = static_cast<double>(master.get_width()) * master.get_height();
  if (area <= 0) {
    return layers;
  }
  std::vector<std::string> available;
  for (const auto& name : layers) {
    if (covered[name] < threshold * area) {
      available.push_back(name);
    }
  }
  return available;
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
      auto name = cell.get_master_name();
      std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return std::toupper(ch); });
      if (!master.get_block() && !cell.get_fixed() && !cell.get_cover() && !name.starts_with("FILL") && !name.starts_with("ENDCAP")
          && !name.starts_with("TAP")) {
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
  const int over = availableLayers(master, plan.signal_layers, 0.50).size();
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
  plan.track_pitch_um = trackPitch(database, plan.signal_layers, config.macro_route_bottom_layer.empty());
  const double minimum = plan.min_halo_um = snap(4 * row, row);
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
  std::tuple<bool, double, int, std::string> best;
  for (const auto& [name, count] : movable_counts.empty() ? counts : movable_counts) {
    const auto& master = database.get_cell_master_map().at(name);
    const double area = (master.get_width() / dbu) * (master.get_height() / dbu);
    best = std::max(best, std::make_tuple(count >= 2, std::nearbyint(area * count * 100), master.get_signal_pin_count(), name));
  }
  const auto& dominant_master = std::get<3>(best);
  PinDemand dominant;
  if (!counts.empty()) {
    dominant = pinDemand(database.get_cell_master_map().at(dominant_master), PlacementOrientation::kN, plan);
  }
  const double nonpin_spacious = snap(minimum * (1.0 + dominant.relief), row);

  // Congestion depends on unscaled pin escape demand.
  for (const auto& [name, count] : automatic_counts) {
    const auto& master = database.get_cell_master_map().at(name);
    const auto pins = name == dominant_master ? dominant : pinDemand(master, PlacementOrientation::kN, plan);
    const double reference = 0.5 * (nonpin_spacious + snap(nonpin_spacious + pins.escape(), row));
    occupied += count * (master.get_width() / dbu + 2 * reference) * (master.get_height() / dbu + 2 * reference);
  }
  const double u_free_spacious = cells.stdcell_area / std::max(1.0, cells.core_area - occupied);
  const double compactness = cells.stdcell_area == 0 && !counts.empty() ? 1.0 : std::clamp((u_free_spacious - 0.36) / 0.14, 0.0, 1.0);
  plan.regime = compactness >= 0.5 ? "compact_asymmetric" : "spacious";
  const double nonpin_auto = plan.nonpin_auto_um = snap((1.0 - compactness) * nonpin_spacious + compactness * minimum, row);
  const double dominant_pin_halo_ideal_um = counts.empty() ? nonpin_auto : snap(nonpin_auto + dominant.escape(), row);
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
    plan.nonpin_halo_um = snap(nonpin_auto * scale, row);
    plan.pin_halo_ref_um = std::max(plan.nonpin_halo_um, snap(pin_open_auto * scale, row));
    plan.spacing_um = roundUm(plan.nonpin_halo_um + plan.pin_halo_ref_um);
  }
  plan.edge_inset_um = scale <= kTolerance ? 0.0 : snap(plan.nonpin_halo_um * (1.0 - compactness), row);
  plan.nonpin_seam_max_um = roundUm(2 * plan.nonpin_halo_um + std::max(8.0, 32.0 / escapeLayers(plan)) * row);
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
  const double free_area = std::max(1.0, cells.core_area - occupied);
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
      const double ideal = pin ? std::max(base, snap((base_auto + side_escape) * scale, row)) : base;
      const double floor_halo = body.floor_halo[side] = pin ? std::max(base, snap(0.65 * ideal, row)) : base;
      const auto [gap, neighbor] = facingGap(body, side, bodies, core);
      const bool neighbor_fixed = neighbor && neighbor->has_fixed_halo;
      const double neighbor_base = neighbor_fixed ? neighbor->fixed_side_halo[side ^ 2] : base;
      const bool facing_pin = neighbor && neighbor->pins.is_pin_side[side ^ 2];
      double& halo = body.halo[side];
      if (!neighbor && gap <= base + 0.5 * min_live + kTolerance) {
        halo = std::max(base, snapUp(gap, row));
      } else if (neighbor_fixed && gap <= ideal + neighbor_base + min_live + kTolerance) {
        // Only this side can expand toward a fixed halo.
        const double room = std::max(0.0, gap - neighbor_base);
        halo = room >= base - kTolerance ? std::max(base, snapDown(room, row)) : std::min(room, snapDown(room, row));
      } else if (!pin) {
        if (neighbor && !neighbor_fixed && !facing_pin && gap <= 2 * base + min_live + kTolerance) {
          halo = std::max(base, snapUp(gap / 2, row));
        }
      } else if (neighbor && !neighbor_fixed && gap <= ideal + (facing_pin ? ideal : base) + min_live + kTolerance) {
        halo = std::max(base, snapUp(facing_pin ? gap / 2 : gap - base, row));
      } else {
        const double target = snap(floor_halo + ramp * (ideal - floor_halo), row);
        const double clear = std::max(0.0, gap - (neighbor ? base + neighbor_base : base));
        const double share = facing_pin ? 0.25 : 0.35;
        halo = std::clamp(target, base, base + snapDown(clear * share, row));
        if (neighbor_fixed) {
          halo = std::min(halo, snapDown(std::max(0.0, gap - neighbor_base), row));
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
        body.halo[side] = body.floor_halo[side] + snapDown(body.budgeted[side] * area_scale, row);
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
        body.halo[side] = std::min(body.halo[side], snapDown(room[side], row));
      }
    }
    auto edge = [&](int side) {
      const double expanded = std::max(body.edges[side], std::min(core[side], body.edges[side] + roundUm(body.halo[side])));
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
  std::map<std::string, std::vector<std::string>> cache;
  for (int idx : coreCells(database, true).macros) {
    const auto& instance = database.get_instance_list()[idx];
    const auto& name = instance.get_master_name();
    auto [entry, inserted] = cache.try_emplace(name);
    if (inserted) {
      entry->second = availableLayers(database.get_cell_master_map().at(name), signal_layers, 0.85);
    }
    if (entry->second.size() == 1) {
      result.push_back({entry->second.front(), instance.get_bounding_rect(), true});
    }
  }
  return result;
}

}  // namespace ifp::mp
