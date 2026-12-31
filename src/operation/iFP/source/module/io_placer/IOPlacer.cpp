// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
//
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "IOPlacer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <vector>

#include "DataManager.hpp"
#include "DieBuilder.hpp"
#include "FPInterface.hpp"
#include "IOCellPlacer.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"

namespace ifp {

namespace {

struct EdgeAxis
{
  const char* name;
  bool vertical;
  bool increasing;
  int64_t along_low;
  int64_t along_high;
  int64_t low;
  int64_t high;
};

struct PinShape
{
  IOPin* pin;
  std::string layer;
  PlanarRect rect;
  int32_t x;
  int32_t y;
  int32_t spacing;
};

struct PinTracks
{
  EdgeAxis axis;
  std::string layer;
  int32_t width;
  int32_t depth;
  int32_t spacing;
  int64_t pitch;
  int64_t first;
  int64_t last;
  int64_t stride;
  int64_t count = 0;
  int64_t capacity() const { return last < first ? 0 : (last - first) / stride + 1; }

  PinShape shape(IOPin& pin, int64_t along) const
  {
    if (along < first || along > last || (along - first) % pitch != 0) {
      FPLOG.error(Loc::current(), "IO pin '", pin.get_name(), "' is outside the legal tracks on ", axis.name, ".");
    }
    const int32_t a = along - width / 2;
    const int32_t b = axis.increasing ? axis.low : axis.high - depth;
    const int32_t center = axis.increasing ? axis.low + depth / 2 : axis.high - depth / 2;
    const int32_t coord = along;
    if (axis.vertical) {
      return {&pin, layer, {b, a, b + depth, a + width}, center, coord, spacing};
    }
    return {&pin, layer, {a, b, a + width, b + depth}, coord, center, spacing};
  }
};

int32_t trackPitch(const RoutingLayer& layer)
{
  const auto pitch = layer.get_prefer_direction() == Direction::kHorizontal ? layer.get_pitch_y() : layer.get_pitch_x();
  return pitch > 0 ? pitch : layer.get_prefer_track_pitch();
}

int64_t snapTrack(int64_t value, const RoutingLayer& layer, bool up)
{
  const int64_t pitch = trackPitch(layer);
  const auto offset = layer.get_prefer_direction() == Direction::kHorizontal ? layer.get_offset_y() : layer.get_offset_x();
  const auto origin = offset < 0 ? std::max(layer.get_prefer_track_offset(), 0) : offset;
  const int64_t mod = ((value - origin) % pitch + pitch) % pitch;
  return value - mod + (up && mod ? pitch : 0);
}

PinTracks makeTracks(const EdgeAxis& axis, const RoutingLayer& layer, const RoutingLayer& access, bool from_file)
{
  const int32_t width = layer.get_min_width();
  const int64_t pitch = trackPitch(layer);
  const int64_t half = (int64_t{width} + 1) / 2;
  const int64_t min_depth = (int64_t{layer.get_min_area()} + width - 1) / width;
  const int64_t distance = std::max(half, min_depth - half);
  const auto boundary = axis.increasing ? axis.low : axis.high;
  const auto track = snapTrack(boundary + (axis.increasing ? distance : -distance), access, axis.increasing);
  const int64_t depth = std::abs(track - boundary) + half;
  if (depth > INT32_MAX || depth > axis.high - axis.low) {
    FPLOG.error(Loc::current(), "Cannot fit IO pin depth on ", axis.name, " for layer '", layer.get_name(), "'.");
  }
  const int32_t spacing = std::max(layer.get_spacing(), FPI.getRoutingLayerSpacing(layer.get_name(), width, depth));
  const int64_t stride = (int64_t{width} + spacing + pitch - 1) / pitch * pitch;
  const auto& die = FPDM.getDatabase().get_die();
  const int64_t guard = from_file ? 0 : trackPitch(access);
  const int64_t lo = std::max(axis.along_low, (axis.vertical ? die.get_ll_y() : die.get_ll_x()) + guard);
  const int64_t hi = std::min(axis.along_high, (axis.vertical ? die.get_ur_y() : die.get_ur_x()) - guard);
  const int64_t first = snapTrack(lo + width / 2, layer, true);
  const int64_t last = snapTrack(hi - half, layer, false);
  if (first < INT32_MIN || first > INT32_MAX || last < INT32_MIN || last > INT32_MAX || stride <= 0) {
    FPLOG.error(Loc::current(), "IO track bounds outside the supported DBU range on ", axis.name, ".");
  }
  return {axis, layer.get_name(), width, static_cast<int32_t>(depth), spacing, pitch, first, last, stride};
}

using EdgeTracks = std::array<std::vector<PinTracks>, 4>;
using EdgeShadows = std::array<std::vector<std::pair<int64_t, int64_t>>, 4>;

double computeRectUnionArea(const std::vector<std::array<int64_t, 4>>& rects)
{
  if (rects.empty()) {
    return 0.0;
  }
  std::vector<int64_t> xs;
  xs.reserve(rects.size() * 2);
  for (const auto& r : rects) {
    if (r[2] > r[0] && r[3] > r[1]) {
      xs.push_back(r[0]);
      xs.push_back(r[2]);
    }
  }
  if (xs.size() < 2) {
    return 0.0;
  }
  std::sort(xs.begin(), xs.end());
  xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
  double area = 0.0;
  std::vector<std::pair<int64_t, int64_t>> ys;
  ys.reserve(rects.size());
  for (size_t i = 0; i + 1 < xs.size(); ++i) {
    const int64_t x0 = xs[i];
    const int64_t x1 = xs[i + 1];
    if (x1 <= x0) {
      continue;
    }
    ys.clear();
    for (const auto& r : rects) {
      if (r[0] <= x0 && r[2] >= x1 && r[3] > r[1]) {
        ys.emplace_back(r[1], r[3]);
      }
    }
    if (ys.empty()) {
      continue;
    }
    std::sort(ys.begin(), ys.end());
    int64_t cur_lo = ys[0].first;
    int64_t cur_hi = ys[0].second;
    int64_t covered_y = 0;
    for (size_t j = 1; j < ys.size(); ++j) {
      if (ys[j].first <= cur_hi) {
        cur_hi = std::max(cur_hi, ys[j].second);
      } else {
        covered_y += cur_hi - cur_lo;
        cur_lo = ys[j].first;
        cur_hi = ys[j].second;
      }
    }
    covered_y += cur_hi - cur_lo;
    area += static_cast<double>(x1 - x0) * static_cast<double>(covered_y);
  }
  return area;
}

std::vector<const RoutingLayer*> resolveActiveSignalLayers(const Database& db, const Config& config)
{
  const auto& layers = db.get_routing_layer_list();
  const auto& name_map = db.get_routing_layer_name_to_idx_map();
  if (layers.empty()) {
    return {};
  }
  int32_t bot_idx = -1;
  int32_t top_idx = -1;
  if (!config.macro_route_bottom_layer.empty()) {
    if (const auto it = name_map.find(config.macro_route_bottom_layer); it != name_map.end()) {
      bot_idx = it->second;
    }
  }
  if (!config.macro_route_top_layer.empty()) {
    if (const auto it = name_map.find(config.macro_route_top_layer); it != name_map.end()) {
      top_idx = it->second;
    }
  }
  int32_t max_io_min_width = 0;
  int32_t min_io_idx = static_cast<int32_t>(layers.size());
  for (const auto& name : config.io_pin_layer_name_list) {
    if (const auto it = name_map.find(name); it != name_map.end()) {
      min_io_idx = std::min(min_io_idx, it->second);
      max_io_min_width = std::max(max_io_min_width, layers[it->second].get_min_width());
    }
  }
  if (bot_idx < 0) {
    bot_idx = min_io_idx < static_cast<int32_t>(layers.size()) ? min_io_idx : 0;
  }
  if (top_idx < 0 || top_idx < bot_idx) {
    top_idx = static_cast<int32_t>(layers.size()) - 1;
    if (max_io_min_width > 0) {
      while (top_idx > bot_idx && layers[top_idx].get_min_width() > 4 * max_io_min_width) {
        --top_idx;
      }
    }
  }
  std::vector<const RoutingLayer*> active;
  for (int32_t idx = std::max(0, bot_idx); idx <= std::min<int32_t>(top_idx, static_cast<int32_t>(layers.size()) - 1); ++idx) {
    if (layers[idx].get_prefer_direction() != Direction::kNone) {
      active.push_back(&layers[idx]);
    }
  }
  return active;
}

bool macroBlocksPerpendicularEscape(const Database& db, const Instance& inst, const CellMaster& master,
                                    const std::vector<const RoutingLayer*>& signal_layers, bool edge_is_vertical)
{
  const PlanarRect box = inst.get_bounding_rect();
  const double box_area = static_cast<double>(box.get_width()) * static_cast<double>(box.get_height());
  const double master_area = static_cast<double>(master.get_width()) * static_cast<double>(master.get_height());
  if (box_area <= 0.0 || master_area <= 0.0) {
    return false;
  }
  const Direction perp_dir = edge_is_vertical ? Direction::kHorizontal : Direction::kVertical;
  std::vector<const RoutingLayer*> perp_layers;
  for (const auto* layer : signal_layers) {
    if (layer->get_prefer_direction() == perp_dir) {
      perp_layers.push_back(layer);
    }
  }
  if (perp_layers.empty()) {
    return false;
  }

  // Collect master-local OBS/PG obstruction rectangles by layer.
  std::map<std::string, std::vector<std::array<int64_t, 4>>> obs_by_layer;
  for (const auto* shapes : {&master.get_obstruction_shapes(), &master.get_obs_only_shapes(), &master.get_pg_pin_shapes()}) {
    for (const auto& shape : *shapes) {
      const int64_t x0 = std::min(shape.get_ll_x(), shape.get_ur_x());
      const int64_t y0 = std::min(shape.get_ll_y(), shape.get_ur_y());
      const int64_t x1 = std::max(shape.get_ll_x(), shape.get_ur_x());
      const int64_t y1 = std::max(shape.get_ll_y(), shape.get_ur_y());
      if (x1 > x0 && y1 > y0) {
        obs_by_layer[shape.get_layer_name()].push_back({x0, y0, x1, y1});
      }
    }
  }

  // Collect world-coordinate macro routing blockages intersecting this macro by layer.
  std::map<std::string, std::vector<std::array<int64_t, 4>>> blk_by_layer;
  for (const auto& blk : db.get_macro_routing_blockage_list()) {
    const int64_t x0 = std::max<int64_t>(box.get_ll_x(), blk.rect.get_ll_x());
    const int64_t y0 = std::max<int64_t>(box.get_ll_y(), blk.rect.get_ll_y());
    const int64_t x1 = std::min<int64_t>(box.get_ur_x(), blk.rect.get_ur_x());
    const int64_t y1 = std::min<int64_t>(box.get_ur_y(), blk.rect.get_ur_y());
    if (x1 > x0 && y1 > y0) {
      blk_by_layer[blk.layer_name].push_back({x0, y0, x1, y1});
    }
  }

  if (obs_by_layer.empty() && blk_by_layer.empty()) {
    return false;
  }

  constexpr double kBlockedCoverageThreshold = 0.50;
  for (const auto* layer : perp_layers) {
    bool layer_blocked = false;
    if (const auto bit = blk_by_layer.find(layer->get_name()); bit != blk_by_layer.end()) {
      if (computeRectUnionArea(bit->second) >= kBlockedCoverageThreshold * box_area) {
        layer_blocked = true;
      }
    }
    if (!layer_blocked) {
      if (const auto oit = obs_by_layer.find(layer->get_name()); oit != obs_by_layer.end()) {
        // Inflate OBS/PG shapes by wire clearance (spacing + min_width/2) so dense
        // PG stripe arrays whose inter-stripe gaps cannot fit a signal track are
        // accurately recognized as blocking straight-through routing.
        const int64_t inflate = std::max<int64_t>(0, int64_t{layer->get_spacing()} + layer->get_min_width() / 2);
        const int64_t mw = master.get_width();
        const int64_t mh = master.get_height();
        std::vector<std::array<int64_t, 4>> inflated;
        inflated.reserve(oit->second.size());
        for (const auto& r : oit->second) {
          const int64_t x0 = std::max<int64_t>(0, r[0] - inflate);
          const int64_t y0 = std::max<int64_t>(0, r[1] - inflate);
          const int64_t x1 = std::min<int64_t>(mw, r[2] + inflate);
          const int64_t y1 = std::min<int64_t>(mh, r[3] + inflate);
          if (x1 > x0 && y1 > y0) {
            inflated.push_back({x0, y0, x1, y1});
          }
        }
        if (computeRectUnionArea(inflated) >= kBlockedCoverageThreshold * master_area) {
          layer_blocked = true;
        }
      }
    }
    if (!layer_blocked) {
      return false;
    }
  }
  return true;
}

EdgeShadows collectMacroEdgeShadows(const Database& db, const Config& config, const EdgeTracks& tracks)
{
  EdgeShadows shadows;
  const auto signal_layers = resolveActiveSignalLayers(db, config);
  if (signal_layers.empty()) {
    return shadows;
  }
  const auto& die = db.get_die();
  const auto& core = db.get_core();
  const int64_t dbu = db.get_micron_dbu();
  const int64_t halo_dbu = dbu > 0 ? std::llround(std::max(0.0, config.macro_placement_halo) * dbu) : 0;

  const std::array<int64_t, 4> core_margins{
      std::max<int64_t>(0, int64_t{core.get_ll_x()} - die.get_ll_x()),
      std::max<int64_t>(0, int64_t{die.get_ur_x()} - core.get_ur_x()),
      std::max<int64_t>(0, int64_t{core.get_ll_y()} - die.get_ll_y()),
      std::max<int64_t>(0, int64_t{die.get_ur_y()} - core.get_ur_y()),
  };
  std::array<int64_t, 4> max_shadow_gap{};
  std::array<int64_t, 4> half_pin_widths{};
  for (size_t e = 0; e < 4; ++e) {
    int64_t min_pitch = std::numeric_limits<int64_t>::max();
    int64_t max_w = 0;
    for (const auto& layer : tracks[e]) {
      min_pitch = std::min(min_pitch, layer.pitch);
      max_w = std::max<int64_t>(max_w, layer.width);
    }
    if (min_pitch == std::numeric_limits<int64_t>::max()) {
      min_pitch = 0;
    }
    max_shadow_gap[e] = std::max<int64_t>(core_margins[e] + std::max<int64_t>(halo_dbu, 20 * min_pitch),
                                          2 * core_margins[e] + 10 * min_pitch);
    half_pin_widths[e] = (max_w + 1) / 2;
  }

  for (const auto& inst : db.get_instance_list()) {
    if (!inst.get_macro() || !inst.get_placed() || inst.is_delete_instance()) {
      continue;
    }
    const auto mit = db.get_cell_master_map().find(inst.get_master_name());
    if (mit == db.get_cell_master_map().end()) {
      continue;
    }
    const auto& master = mit->second;
    if (master.get_pad() || master.get_pad_filler() || master.get_spacer() || master.get_corner()) {
      continue;
    }
    const PlanarRect box = inst.get_bounding_rect();
    if (box.get_width() <= 0 || box.get_height() <= 0) {
      continue;
    }
    const std::array<int64_t, 4> gaps{
        int64_t{box.get_ll_x()} - die.get_ll_x(),
        int64_t{die.get_ur_x()} - box.get_ur_x(),
        int64_t{box.get_ll_y()} - die.get_ll_y(),
        int64_t{die.get_ur_y()} - box.get_ur_y(),
    };
    const std::array<std::pair<int64_t, int64_t>, 4> spans{
        std::pair<int64_t, int64_t>{box.get_ll_y(), box.get_ur_y()},
        std::pair<int64_t, int64_t>{box.get_ll_y(), box.get_ur_y()},
        std::pair<int64_t, int64_t>{box.get_ll_x(), box.get_ur_x()},
        std::pair<int64_t, int64_t>{box.get_ll_x(), box.get_ur_x()},
    };
    const bool blocks_vertical_edge = macroBlocksPerpendicularEscape(db, inst, master, signal_layers, true);
    const bool blocks_horizontal_edge = macroBlocksPerpendicularEscape(db, inst, master, signal_layers, false);
    for (size_t e = 0; e < 4; ++e) {
      if (tracks[e].empty()) {
        continue;
      }
      const bool blocks = (e < 2) ? blocks_vertical_edge : blocks_horizontal_edge;
      if (!blocks || gaps[e] > max_shadow_gap[e]) {
        continue;
      }
      shadows[e].emplace_back(spans[e].first - half_pin_widths[e], spans[e].second + half_pin_widths[e]);
    }
  }

  for (auto& intervals : shadows) {
    if (intervals.size() <= 1) {
      continue;
    }
    std::sort(intervals.begin(), intervals.end());
    std::vector<std::pair<int64_t, int64_t>> merged;
    merged.push_back(intervals.front());
    for (size_t i = 1; i < intervals.size(); ++i) {
      if (intervals[i].first <= merged.back().second) {
        merged.back().second = std::max(merged.back().second, intervals[i].second);
      } else {
        merged.push_back(intervals[i]);
      }
    }
    intervals.swap(merged);
  }
  return shadows;
}

bool hasAnyShadow(const EdgeShadows& shadows)
{
  return std::ranges::any_of(shadows, [](const auto& intervals) { return !intervals.empty(); });
}

int64_t shadowEscapeDistance(int64_t coord, const std::vector<std::pair<int64_t, int64_t>>& intervals)
{
  for (const auto& [lo, hi] : intervals) {
    if (coord >= lo && coord <= hi) {
      return std::min(coord - lo, hi - coord);
    }
  }
  return -1;
}

EdgeTracks buildTracks(bool from_file)
{
  const auto& db = FPDM.getDatabase();
  const auto& core = db.get_core();
  const auto& die = db.get_die();
  const EdgeAxis axes[] = {{"LEFT", true, true, core.get_ll_y(), core.get_ur_y(), die.get_ll_x(), die.get_ur_x()},
                           {"RIGHT", true, false, core.get_ll_y(), core.get_ur_y(), die.get_ll_x(), die.get_ur_x()},
                           {"BOTTOM", false, true, core.get_ll_x(), core.get_ur_x(), die.get_ll_y(), die.get_ur_y()},
                           {"TOP", false, false, core.get_ll_x(), core.get_ur_x(), die.get_ll_y(), die.get_ur_y()}};
  std::vector<const RoutingLayer*> horizontal, vertical;
  std::set<std::string> seen;
  for (const auto& name : FPDM.getConfig().io_pin_layer_name_list) {
    auto it = db.get_routing_layer_name_to_idx_map().find(name);
    if (!seen.insert(name).second || it == db.get_routing_layer_name_to_idx_map().end()) {
      continue;
    }
    const auto& layer = db.get_routing_layer_list().at(it->second);
    if (layer.get_min_width() <= 0 || trackPitch(layer) <= 0 || layer.get_prefer_direction() == Direction::kNone) {
      FPLOG.warn(Loc::current(), "Ignoring invalid IO pin layer '", name, "'.");
      continue;
    }
    (layer.get_prefer_direction() == Direction::kHorizontal ? horizontal : vertical).push_back(&layer);
  }
  if (horizontal.empty() || vertical.empty()) {
    FPLOG.error(Loc::current(), "IO pins require horizontal and vertical routing layers.");
  }
  EdgeTracks tracks;
  for (size_t i = 0; i < tracks.size(); ++i) {
    const auto& axis = axes[i];
    const auto& access = axis.vertical ? vertical.front() : horizontal.front();
    for (const auto* layer : axis.vertical ? horizontal : vertical) {
      tracks[i].push_back(makeTracks(axis, *layer, *access, from_file));
    }
  }
  return tracks;
}

std::vector<PinShape> placeIOPinsFromFile(const EdgeTracks& tracks, size_t signal_count)
{
  auto& db = FPDM.getDatabase();
  const auto& path = FPDM.getConfig().input_io_pin_path;
  std::ifstream file(path);
  if (!file) {
    FPLOG.error(Loc::current(), "Failed to open IO pin placement file '", path, "'.");
  }
  std::vector<PinShape> shapes;
  std::set<std::string> seen;
  std::string line;
  int32_t line_num = 0;
  while (std::getline(file, line)) {
    ++line_num;
    std::istringstream input(line.substr(0, line.find('#')));
    std::string name, edge, layer, extra;
    double micron;
    if (!(input >> name)) {
      continue;
    }
    if (!(input >> edge >> micron >> layer) || input >> extra) {
      FPLOG.error(Loc::current(), "Malformed IO pin placement at line ", line_num, ".");
    }
    const auto it = db.get_io_pin_name_to_idx_map().find(name);
    if (it == db.get_io_pin_name_to_idx_map().end() || !seen.insert(name).second) {
      FPLOG.error(Loc::current(), "Unknown or duplicate IO pin '", name, "'.");
    }
    auto& pin = db.get_io_pin_list().at(it->second);
    if (pin.get_special_net()) {
      FPLOG.error(Loc::current(), "Special-net pin '", name, "' cannot be placed as a signal pin.");
    }
    const double dbu = micron * db.get_micron_dbu();
    if (!std::isfinite(dbu) || dbu < INT32_MIN || dbu > INT32_MAX) {
      FPLOG.error(Loc::current(), "IO pin offset outside supported range at line ", line_num, ".");
    }
    std::transform(edge.begin(), edge.end(), edge.begin(), [](unsigned char c) { return std::toupper(c); });
    const PinTracks* selected = nullptr;
    for (const auto& candidates : tracks) {
      for (const auto& candidate : candidates) {
        if (edge == candidate.axis.name && layer == candidate.layer) {
          selected = &candidate;
        }
      }
    }
    if (!selected) {
      FPLOG.error(Loc::current(), "Invalid edge or layer for IO pin '", name, "'.");
    }
    shapes.push_back(selected->shape(pin, std::llround(dbu)));
  }
  if (shapes.size() != signal_count) {
    FPLOG.error(Loc::current(), "Expected ", signal_count, " signal IO pins in '", path, "', found ", shapes.size(), ".");
  }
  return shapes;
}

std::vector<PinShape> autoPlacePins(EdgeTracks& tracks, const std::vector<IOPin*>& pins, const EdgeShadows& shadows)
{
  if (!hasAnyShadow(shadows)) {
    std::array<int64_t, 4> slots{}, counts{};
    int64_t total = 0;
    for (size_t i = 0; i < tracks.size(); ++i) {
      for (const auto& layer : tracks[i]) {
        slots[i] += layer.capacity();
      }
      total += slots[i];
    }
    const int64_t num = pins.size();
    if (num > total) {
      FPLOG.error(Loc::current(), "IO pins exceed legal track capacity (", num, " pins, ", total, " slots).");
    }
    int64_t remaining = num;
    for (size_t i = 0; i < counts.size(); ++i) {
      counts[i] = static_cast<int64_t>(static_cast<long double>(num) * slots[i] / total);
      remaining -= counts[i];
    }
    for (size_t i = 0; remaining > 0; i = (i + 1) % counts.size()) {
      if (counts[i] < slots[i]) {
        ++counts[i];
        --remaining;
      }
    }
    std::vector<PinShape> shapes;
    for (size_t i = 0; i < tracks.size(); ++i) {
      auto& layers = tracks[i];
      for (size_t j = 0; counts[i] > 0; j = (j + 1) % layers.size()) {
        if (layers[j].count < layers[j].capacity()) {
          ++layers[j].count;
          --counts[i];
        }
      }
      for (const auto& layer : layers) {
        const int64_t n = layer.count;
        if (!n) {
          continue;
        }
        const auto span = std::min(layer.capacity() - 1, (n - 1) * 10);
        const int64_t start = n == 1 ? layer.capacity() / 2 : (layer.capacity() - 1 - span) / 2;
        for (int64_t j = 0; j < n; ++j) {
          const int64_t index = n == 1 ? start : start + j * (span / (n - 1)) + std::min(j, span % (n - 1));
          shapes.push_back(layer.shape(*pins[shapes.size()], layer.first + index * layer.stride));
        }
      }
    }
    return shapes;
  }

  // Partition each (edge, layer)'s legal track coordinates into unobstructed
  // (clear) slots and macro-shadowed slots, preferring clear slots first.
  struct LayerSlots
  {
    std::vector<int64_t> clear_coords;
    std::vector<std::pair<int64_t, int64_t>> shadow_coords;  // (escape_dist, coord)
    int64_t clear_count = 0;
    int64_t shadow_count = 0;
  };
  std::array<std::vector<LayerSlots>, 4> edge_slots;
  std::array<int64_t, 4> clear_slots_by_edge{}, shadow_slots_by_edge{};
  int64_t total_clear = 0;
  int64_t total_shadow = 0;
  for (size_t e = 0; e < tracks.size(); ++e) {
    edge_slots[e].resize(tracks[e].size());
    for (size_t l = 0; l < tracks[e].size(); ++l) {
      const auto& layer = tracks[e][l];
      const int64_t cap = layer.capacity();
      auto& ls = edge_slots[e][l];
      ls.clear_coords.reserve(static_cast<size_t>(cap));
      for (int64_t k = 0; k < cap; ++k) {
        const int64_t coord = layer.first + k * layer.stride;
        const int64_t dist = shadowEscapeDistance(coord, shadows[e]);
        if (dist < 0) {
          ls.clear_coords.push_back(coord);
        } else {
          ls.shadow_coords.emplace_back(dist, coord);
        }
      }
      std::sort(ls.shadow_coords.begin(), ls.shadow_coords.end());
      clear_slots_by_edge[e] += static_cast<int64_t>(ls.clear_coords.size());
      shadow_slots_by_edge[e] += static_cast<int64_t>(ls.shadow_coords.size());
    }
    total_clear += clear_slots_by_edge[e];
    total_shadow += shadow_slots_by_edge[e];
  }

  const int64_t num = static_cast<int64_t>(pins.size());
  const int64_t total = total_clear + total_shadow;
  if (num > total) {
    FPLOG.error(Loc::current(), "IO pins exceed legal track capacity (", num, " pins, ", total, " slots).");
  }

  auto distribute = [](int64_t demand, const std::array<int64_t, 4>& cap_by_edge, int64_t total_cap) {
    std::array<int64_t, 4> alloc{};
    if (demand <= 0 || total_cap <= 0) {
      return alloc;
    }
    int64_t remaining = demand;
    for (size_t e = 0; e < alloc.size(); ++e) {
      alloc[e] = std::min(cap_by_edge[e], static_cast<int64_t>(static_cast<long double>(demand) * cap_by_edge[e] / total_cap));
      remaining -= alloc[e];
    }
    for (size_t e = 0; remaining > 0; e = (e + 1) % alloc.size()) {
      if (alloc[e] < cap_by_edge[e]) {
        ++alloc[e];
        --remaining;
      }
    }
    return alloc;
  };

  const int64_t clear_demand = std::min(num, total_clear);
  const int64_t shadow_demand = num - clear_demand;
  const auto clear_counts = distribute(clear_demand, clear_slots_by_edge, total_clear);
  const auto shadow_counts = distribute(shadow_demand, shadow_slots_by_edge, total_shadow);

  FPLOG.info(Loc::current(), "IOPlacer macro-shadow avoidance: pins=", num, ", clear_slots=", total_clear, ", shadowed_slots=", total_shadow,
             ", placed_clear=", clear_demand, ", placed_shadowed=", shadow_demand);

  std::vector<PinShape> shapes;
  shapes.reserve(pins.size());
  for (size_t e = 0; e < tracks.size(); ++e) {
    auto& layers = tracks[e];
    auto& slots = edge_slots[e];
    int64_t rem_clear = clear_counts[e];
    for (size_t l = 0; rem_clear > 0; l = (l + 1) % layers.size()) {
      if (slots[l].clear_count < static_cast<int64_t>(slots[l].clear_coords.size())) {
        ++slots[l].clear_count;
        --rem_clear;
      }
    }
    int64_t rem_shadow = shadow_counts[e];
    for (size_t l = 0; rem_shadow > 0; l = (l + 1) % layers.size()) {
      if (slots[l].shadow_count < static_cast<int64_t>(slots[l].shadow_coords.size())) {
        ++slots[l].shadow_count;
        --rem_shadow;
      }
    }
    for (size_t l = 0; l < layers.size(); ++l) {
      const auto& layer = layers[l];
      const auto& ls = slots[l];
      std::vector<int64_t> chosen;
      chosen.reserve(static_cast<size_t>(ls.clear_count + ls.shadow_count));
      if (ls.clear_count > 0) {
        const int64_t cap = static_cast<int64_t>(ls.clear_coords.size());
        const int64_t n = ls.clear_count;
        const int64_t span = std::min(cap - 1, (n - 1) * 10);
        const int64_t start = n == 1 ? cap / 2 : (cap - 1 - span) / 2;
        for (int64_t j = 0; j < n; ++j) {
          const int64_t index = n == 1 ? start : start + j * (span / (n - 1)) + std::min(j, span % (n - 1));
          chosen.push_back(ls.clear_coords[static_cast<size_t>(index)]);
        }
      }
      for (int64_t j = 0; j < ls.shadow_count; ++j) {
        chosen.push_back(ls.shadow_coords[static_cast<size_t>(j)].second);
      }
      std::sort(chosen.begin(), chosen.end());
      for (int64_t coord : chosen) {
        shapes.push_back(layer.shape(*pins[shapes.size()], coord));
      }
    }
  }
  return shapes;
}

void checkPinSpacing(const std::vector<PinShape>& shapes)
{
  for (size_t i = 0; i < shapes.size(); ++i) {
    const auto& a = shapes[i];
    for (size_t j = 0; j < i; ++j) {
      const auto& b = shapes[j];
      if (a.layer != b.layer) {
        continue;
      }
      const int64_t spacing = std::max(a.spacing, b.spacing);
      const int64_t dx = int64_t{std::max(a.rect.get_ll_x(), b.rect.get_ll_x())} - std::min(a.rect.get_ur_x(), b.rect.get_ur_x());
      const int64_t dy = int64_t{std::max(a.rect.get_ll_y(), b.rect.get_ll_y())} - std::min(a.rect.get_ur_y(), b.rect.get_ur_y());
      if (dx >= spacing || dy >= spacing) {
        continue;
      }
      if (dx <= 0 || dy <= 0 || dx * dx + dy * dy < spacing * spacing) {
        FPLOG.error(Loc::current(), "IO pins '", a.pin->get_name(), "' and '", b.pin->get_name(), "' overlap or violate spacing on ", a.layer, ".");
      }
    }
  }
}

}  // namespace
void IOPlacer::initInst()
{
  if (_ip_instance == nullptr) {
    _ip_instance = new IOPlacer();
  }
}

IOPlacer& IOPlacer::getInst()
{
  if (_ip_instance == nullptr) {
    FPLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_ip_instance;
}

void IOPlacer::destroyInst()
{
  if (_ip_instance != nullptr) {
    delete _ip_instance;
    _ip_instance = nullptr;
  }
}

// function

void IOPlacer::place()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  Config& config = FPDM.getConfig();
  if (config.io_placer_mode == IOPlacerMode::kIOCell) {
    placeIOCell();
  } else {
    placePins(config.io_pin_placement_mode == PlacementMode::kFile);
  }

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void IOPlacer::placeAuto()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  Config& config = FPDM.getConfig();
  if (config.io_placer_mode == IOPlacerMode::kIOCell) {
    placeIOCell();
    FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }
  placePins(false);
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

bool IOPlacer::planDieForIO()
{
  Config& config = FPDM.getConfig();
  if (config.io_cell_mode != PlacementMode::kAuto) {
    FPLOG.info(Loc::current(), "IO capacity auto-resize applies to io_cell.mode=auto only; skipping.");
    return true;
  }
  Database& database = FPDM.getDatabase();
  if (database.get_micron_dbu() <= 0) {
    FPLOG.error(Loc::current(), "Cannot check IO capacity with an invalid micron DBU.");
    return false;
  }
  const double dbu = database.get_micron_dbu();

  if (_io_cell_placer == nullptr) {
    _io_cell_placer = std::make_unique<IOCellPlacer>(config);
  }
  IOCellPlacer& placer = *_io_cell_placer;
  IOCapacityReport report = placer.checkCapacity();

  std::ofstream report_file;
  if (!config.ip_temp_directory_path.empty()) {
    report_file.open(config.ip_temp_directory_path + "io_capacity.rpt");
  }
  auto write_report = [&](const IOCapacityReport& current, double die_width, double die_height) {
    if (!report_file.is_open()) {
      return;
    }
    report_file << "IO capacity check\n";
    report_file << "die " << die_width << " x " << die_height << " um\n";
    for (const auto& side : current.sides) {
      report_file << side.edge_name << " (DBU): line=" << side.line_length << " power=" << side.power_length << " signal=" << side.signal_length
                  << " free=" << side.free_length << " deficit=" << side.deficit;
      if (!side.error.empty()) {
        report_file << " error=" << side.error;
      }
      report_file << "\n";
    }
    report_file << "capacity: " << (current.fits ? "PASS" : "FAIL") << "\n";
    report_file.flush();
  };

  // Recheck after site rounding, ring redistribution and exact filler alignment.
  constexpr int32_t kMaxAttempts = 4;
  for (int32_t attempt = 0; attempt < kMaxAttempts; ++attempt) {
    const double die_width = (int64_t{database.get_die().get_ur_x()} - database.get_die().get_ll_x()) / dbu;
    const double die_height = (int64_t{database.get_die().get_ur_y()} - database.get_die().get_ll_y()) / dbu;
    write_report(report, die_width, die_height);
    if (!report.error.empty()) {
      FPLOG.error(Loc::current(), report.error);
      return false;
    }
    FPLOG.info(Loc::current(), "IO capacity check (attempt ", attempt, "): ", report.fits ? "PASS" : "FAIL", " (die ", die_width, " x ", die_height, " um).");
    if (report.fits) {
      return true;
    }
    if (!config.io_cell_auto_resize) {
      FPLOG.error(Loc::current(), "IO cell capacity is insufficient and auto resize is disabled.");
      return false;
    }
    for (const auto& side : report.sides) {
      if (side.deficit > 0) {
        FPLOG.warn(Loc::current(), "  ", side.edge_name, ": line=", side.line_length, " required=", side.required_line, " deficit=", side.deficit);
      }
    }
    if (attempt + 1 == kMaxAttempts) {
      break;
    }

    const double required_die_width = report.required_die_width_dbu > 0 ? report.required_die_width_dbu / dbu : die_width;
    const double required_die_height = report.required_die_height_dbu > 0 ? report.required_die_height_dbu / dbu : die_height;
    if (config.die_mode == DieMode::kDieSize) {
      config.die_width_micron = required_die_width;
      config.die_height_micron = required_die_height;
    } else if (config.die_mode == DieMode::kDieUtil) {
      const Core& core = database.get_core();
      const double core_width = core.get_width() / dbu;
      const double core_height = core.get_height() / dbu;
      if (core_width <= 0.0 || core_height <= 0.0) {
        FPLOG.error(Loc::current(), "Cannot grow die_util with an invalid core size.");
      }
      const double dx = required_die_width - die_width;
      const double dy = required_die_height - die_height;
      if (report.active_spans_fit) {
        // Site pitch and filler gcd can be incompatible. Keep the core intact
        // and extend just the upper margins to close the remaining filler gaps.
        config.die_margin_right_micron = std::round(config.die_margin_right_micron * dbu) / dbu + dx;
        config.die_margin_top_micron = std::round(config.die_margin_top_micron * dbu) / dbu + dy;
      } else {
        const double scale = 1.0 + std::max(dx / core_width, dy / core_height);
        const double utilization = config.die_utilization / (scale * scale);
        if (!std::isfinite(utilization) || utilization <= 0) {
          FPLOG.error(Loc::current(), "Invalid adjusted IO die utilization.");
        }
        config.die_utilization = utilization;
      }
    } else {
      FPLOG.error(Loc::current(), "IO cell capacity is insufficient and die_builder.mode is not set.");
    }

    DieBuilder::initInst();
    FPDB.build();
    DieBuilder::destroyInst();
    report = placer.checkCapacity();
  }

  FPLOG.error(Loc::current(), "IO cell capacity is still insufficient after ", kMaxAttempts, " attempt(s).");
  return false;
}

void IOPlacer::placeIOCell()
{
  if (_io_cell_placer == nullptr) {
    _io_cell_placer = std::make_unique<IOCellPlacer>(FPDM.getConfig());
  }
  _io_cell_placer->place();
}

void IOPlacer::placePins(bool from_file)
{
  auto& db = FPDM.getDatabase();
  {
    const auto& masters = db.get_cell_master_map();
    size_t unplaced_pad_count = 0;
    std::string first_unplaced_pad;
    for (const auto& inst : db.get_instance_list()) {
      if (inst.is_delete_instance() || !inst.is_from_netlist() || inst.get_placed()) {
        continue;
      }
      auto it = masters.find(inst.get_master_name());
      if (it != masters.end() && (it->second.get_pad() || it->second.get_pad_filler() || it->second.get_corner())) {
        ++unplaced_pad_count;
        if (first_unplaced_pad.empty()) {
          first_unplaced_pad = inst.get_name();
        }
      }
    }
    if (unplaced_pad_count > 0) {
      FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Cannot run io_pin placement with ", unplaced_pad_count,
                          " unplaced netlist CLASS PAD IO cell(s) (e.g. '", first_unplaced_pad, "'); configure io_placer.mode = 'io_cell'.");
    }
  }
  std::vector<IOPin*> signals;
  for (auto& pin : db.get_io_pin_list()) {
    if (!pin.get_special_net()) {
      signals.push_back(&pin);
    }
  }
  if (!from_file && (signals.empty() || FPDM.getConfig().io_pin_layer_name_list.empty())) {
    return;
  }
  if (db.get_micron_dbu() <= 0) {
    FPLOG.error(Loc::current(), "Invalid micron DBU for IO pins.");
  }
  auto tracks = buildTracks(from_file);
  const auto shadows = from_file ? EdgeShadows{} : collectMacroEdgeShadows(db, FPDM.getConfig(), tracks);
  auto shapes = from_file ? placeIOPinsFromFile(tracks, signals.size()) : autoPlacePins(tracks, signals, shadows);
  checkPinSpacing(shapes);
  buildNetIOPinIndex();
  for (const auto& [pin, layer, rect, x, y, spacing] : shapes) {
    pin->get_port_list().clear();
    pin->get_new_port_list().clear();
    auto& port = pin->get_new_port_list().emplace_back();
    port.set_layer_name(layer);
    port.set_rect(rect.get_ll_x() - x, rect.get_ll_y() - y, rect.get_ur_x() - x, rect.get_ur_y() - y);
    if (pin->get_port_exist()) {
      port.set_placed(true);
      port.set_coord(x, y);
    }
    pin->set_direct_location(!pin->get_port_exist());
    pin->set_coord(x, y);
    pin->set_orient(PlacementOrientation::kN);
    pin->set_placed(true);
    pin->set_fixed(from_file);
    pin->set_updated(true);
    updateNetIOPin(*pin);
  }
}

void IOPlacer::buildNetIOPinIndex()
{
  _io_pin_to_net_pin_map.clear();
  for (Net& net : FPDM.getDatabase().get_net_list()) {
    for (NetPin& net_pin : net.get_net_pin_list()) {
      if (net_pin.get_io()) {
        _io_pin_to_net_pin_map[net_pin.get_pin_name()].push_back(&net_pin);
      }
    }
  }
}

void IOPlacer::updateNetIOPin(IOPin& io_pin)
{
  auto iter = _io_pin_to_net_pin_map.find(io_pin.get_name());
  if (iter == _io_pin_to_net_pin_map.end()) {
    return;
  }
  for (NetPin* net_pin : iter->second) {
    net_pin->set_coord(io_pin.get_x(), io_pin.get_y());
    net_pin->set_placed(io_pin.get_placed());
  }
}

// private

IOPlacer::~IOPlacer() = default;

IOPlacer* IOPlacer::_ip_instance = nullptr;

}  // namespace ifp
