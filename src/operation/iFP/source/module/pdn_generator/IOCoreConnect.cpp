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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#include <algorithm>
#include <climits>
#include <cmath>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IOCoreTasks.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

namespace {

inline int32_t ceilDivInt32(int64_t num, int64_t den)
{
  return (num <= 0 || den <= 0) ? 0 : static_cast<int32_t>((num + den - 1) / den);
}

inline int32_t snapNearestGrid(int64_t value, int32_t grid)
{
  const int64_t g = std::max<int64_t>(1, grid);
  const int64_t lo = FPUTIL.alignDown(static_cast<int32_t>(value), static_cast<int32_t>(g));
  const int64_t hi = lo + g;
  return (value - lo <= hi - value) ? static_cast<int32_t>(lo) : static_cast<int32_t>(hi);
}

inline bool positiveOverlap(const PlanarRect& first, const PlanarRect& second)
{
  return first.get_ll_x() < second.get_ur_x() && second.get_ll_x() < first.get_ur_x() && first.get_ll_y() < second.get_ur_y()
         && second.get_ll_y() < first.get_ur_y();
}

inline bool rectContained(const PlanarRect& inner, const PlanarRect& outer)
{
  return inner.get_ll_x() >= outer.get_ll_x() && inner.get_ll_y() >= outer.get_ll_y() && inner.get_ur_x() <= outer.get_ur_x()
         && inner.get_ur_y() <= outer.get_ur_y();
}

inline PlanarRect rectOverlap(const PlanarRect& first, const PlanarRect& second)
{
  const int32_t ll_x = std::max(first.get_ll_x(), second.get_ll_x());
  const int32_t ll_y = std::max(first.get_ll_y(), second.get_ll_y());
  const int32_t ur_x = std::min(first.get_ur_x(), second.get_ur_x());
  const int32_t ur_y = std::min(first.get_ur_y(), second.get_ur_y());
  if (ll_x >= ur_x || ll_y >= ur_y) {
    return PlanarRect(0, 0, 0, 0);
  }
  return PlanarRect(ll_x, ll_y, ur_x, ur_y);
}

inline int32_t pinRouteWidth(const InstancePinShape& pin, DieSide side, const RoutingLayer* layer, int32_t target_width)
{
  if (layer == nullptr || target_width < layer->get_min_width() || (layer->get_max_width() > 0 && target_width > layer->get_max_width())) {
    return 0;
  }
  const int32_t span = (side == DieSide::kLeft || side == DieSide::kRight) ? pin.get_height() : pin.get_width();
  return target_width <= span ? target_width : 0;
}

inline PGSegment makeIOLine(const std::string& net, const std::string& layer, int32_t width, const PlanarCoord& start, const PlanarCoord& end)
{
  PGSegment line;
  line.set_net_name(net);
  line.set_layer_name(layer);
  line.set_type(PGSegmentType::kIoWire);
  line.set_width(width);
  line.set_start_coord(start.get_x(), start.get_y());
  line.set_end_coord(end.get_x(), end.get_y());
  line.set_generated(true);
  return line;
}

inline bool coversPinCrossSection(const PlanarRect& wire, const InstancePinShape& pin, DieSide side)
{
  if (!positiveOverlap(wire, pin)) {
    return false;
  }
  if (side == DieSide::kLeft) {
    return wire.get_ur_x() >= pin.get_ur_x() && wire.get_ll_x() < pin.get_ur_x();
  }
  if (side == DieSide::kRight) {
    return wire.get_ll_x() <= pin.get_ll_x() && wire.get_ur_x() > pin.get_ll_x();
  }
  if (side == DieSide::kBottom) {
    return wire.get_ur_y() >= pin.get_ur_y() && wire.get_ll_y() < pin.get_ur_y();
  }
  return wire.get_ll_y() <= pin.get_ll_y() && wire.get_ur_y() > pin.get_ll_y();
}

inline PlanarRect ioContactBox(const PGSegment& segment)
{
  const int32_t hw = segment.get_width() / 2;
  return PlanarRect(std::min(segment.get_start_x(), segment.get_end_x()) - hw, std::min(segment.get_start_y(), segment.get_end_y()) - hw,
                    std::max(segment.get_start_x(), segment.get_end_x()) + hw, std::max(segment.get_start_y(), segment.get_end_y()) + hw);
}

inline bool coversStripeCrossSection(const PlanarRect& wire, const PGSegment& stripe)
{
  const PlanarRect stripe_box = segmentRect(stripe);
  if (!positiveOverlap(wire, stripe_box)) {
    return false;
  }
  if (stripe.is_horizontal()) {
    return wire.get_ll_y() <= stripe_box.get_ll_y() && wire.get_ur_y() >= stripe_box.get_ur_y();
  }
  if (stripe.is_vertical()) {
    return wire.get_ll_x() <= stripe_box.get_ll_x() && wire.get_ur_x() >= stripe_box.get_ur_x();
  }
  return false;
}

inline int32_t snapIOTangentInside(int32_t value, int32_t low, int32_t high, int32_t width, int32_t grid)
{
  const int32_t min_center = low + width / 2;
  const int32_t max_center = high - width / 2;
  if (min_center > max_center) {
    return INT32_MIN;
  }
  int32_t result = FPUTIL.alignDown(value, grid);
  if (result < min_center) {
    result = FPUTIL.alignUp(min_center, grid);
  }
  if (result > max_center) {
    result = FPUTIL.alignDown(max_center, grid);
  }
  return result >= min_center && result <= max_center ? result : INT32_MIN;
}

inline PlanarCoord ioRouteStart(DieSide side, const InstancePinShape& pin, int32_t width, int32_t tangent, int32_t grid)
{
  const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
  const int32_t tangent_coord = normal_x ? snapIOTangentInside(tangent, pin.get_ll_y(), pin.get_ur_y(), width, grid)
                                         : snapIOTangentInside(tangent, pin.get_ll_x(), pin.get_ur_x(), width, grid);
  if (tangent_coord == INT32_MIN) {
    return PlanarCoord(INT32_MIN, INT32_MIN);
  }
  if (side == DieSide::kLeft) {
    const int32_t x = FPUTIL.alignUp(std::max(pin.get_ll_x(), pin.get_ur_x() - width), grid);
    return x < pin.get_ur_x() ? PlanarCoord(x, tangent_coord) : PlanarCoord(INT32_MIN, INT32_MIN);
  }
  if (side == DieSide::kRight) {
    const int32_t x = FPUTIL.alignDown(std::min(pin.get_ur_x(), pin.get_ll_x() + width), grid);
    return x > pin.get_ll_x() ? PlanarCoord(x, tangent_coord) : PlanarCoord(INT32_MIN, INT32_MIN);
  }
  if (side == DieSide::kBottom) {
    const int32_t y = FPUTIL.alignUp(std::max(pin.get_ll_y(), pin.get_ur_y() - width), grid);
    return y < pin.get_ur_y() ? PlanarCoord(tangent_coord, y) : PlanarCoord(INT32_MIN, INT32_MIN);
  }
  const int32_t y = FPUTIL.alignDown(std::min(pin.get_ur_y(), pin.get_ll_y() + width), grid);
  return y > pin.get_ll_y() ? PlanarCoord(tangent_coord, y) : PlanarCoord(INT32_MIN, INT32_MIN);
}

inline PlanarCoord ioInnerBoundaryPoint(DieSide side, const PlanarRect& box, int32_t tangent)
{
  if (side == DieSide::kLeft) {
    return PlanarCoord(box.get_ur_x(), tangent);
  }
  if (side == DieSide::kRight) {
    return PlanarCoord(box.get_ll_x(), tangent);
  }
  if (side == DieSide::kBottom) {
    return PlanarCoord(tangent, box.get_ur_y());
  }
  return PlanarCoord(tangent, box.get_ll_y());
}

inline PlanarCoord directExtensionTarget(DieSide side, const PGSegment& target, const PlanarCoord& start)
{
  const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;
  if (target.is_horizontal() && normal_x) {
    return PlanarCoord(side == DieSide::kLeft ? target.get_start_x() : target.get_end_x(), start.get_y());
  }
  if (target.is_vertical() && !normal_x) {
    return PlanarCoord(start.get_x(), side == DieSide::kBottom ? target.get_start_y() : target.get_end_y());
  }
  return PlanarCoord(INT32_MIN, INT32_MIN);
}

inline PlanarCoord bridgeInnerBoundary(DieSide side, const PGSegment& target, const PlanarCoord& start)
{
  if (target.is_horizontal()) {
    const int32_t x_low = target.get_ll_x() + target.get_width() / 2;
    const int32_t x_high = target.get_ur_x() - target.get_width() / 2;
    if (start.get_x() < x_low || start.get_x() > x_high) {
      return PlanarCoord(INT32_MIN, INT32_MIN);
    }
    return side == DieSide::kBottom ? PlanarCoord(start.get_x(), target.get_ur_y()) : PlanarCoord(start.get_x(), target.get_ll_y());
  }
  if (target.is_vertical()) {
    const int32_t y_low = target.get_ll_y() + target.get_width() / 2;
    const int32_t y_high = target.get_ur_y() - target.get_width() / 2;
    if (start.get_y() < y_low || start.get_y() > y_high) {
      return PlanarCoord(INT32_MIN, INT32_MIN);
    }
    return side == DieSide::kLeft ? PlanarCoord(target.get_ur_x(), start.get_y()) : PlanarCoord(target.get_ll_x(), start.get_y());
  }
  return PlanarCoord(INT32_MIN, INT32_MIN);
}

inline PlanarCoord crossLayerBridgeOuterBoundary(DieSide side, const PGSegment& target, const PlanarCoord& start, int32_t width, int32_t grid,
                                                 bool align_outer = true)
{
  const PlanarRect target_box = wireRect(target);
  const int32_t half = width / 2;
  if (target.is_vertical() && (side == DieSide::kLeft || side == DieSide::kRight)) {
    if (start.get_y() - half < target_box.get_ll_y() || start.get_y() + half > target_box.get_ur_y()) {
      return PlanarCoord(INT32_MIN, INT32_MIN);
    }
    const int32_t end_x = side == DieSide::kLeft ? (align_outer ? FPUTIL.alignUp(target_box.get_ur_x(), grid) : target_box.get_ur_x())
                                                 : (align_outer ? FPUTIL.alignDown(target_box.get_ll_x(), grid) : target_box.get_ll_x());
    return PlanarCoord(end_x, start.get_y());
  }
  if (target.is_horizontal() && (side == DieSide::kBottom || side == DieSide::kTop)) {
    if (start.get_x() - half < target_box.get_ll_x() || start.get_x() + half > target_box.get_ur_x()) {
      return PlanarCoord(INT32_MIN, INT32_MIN);
    }
    const int32_t end_y = side == DieSide::kBottom ? (align_outer ? FPUTIL.alignUp(target_box.get_ur_y(), grid) : target_box.get_ur_y())
                                                   : (align_outer ? FPUTIL.alignDown(target_box.get_ll_y(), grid) : target_box.get_ll_y());
    return PlanarCoord(start.get_x(), end_y);
  }
  return PlanarCoord(INT32_MIN, INT32_MIN);
}

// Project cut keepouts (and optionally upper-metal OBS) on the normal axis.
inline PGIntervals onPinIntervals(const PGCutGeometryIndex& cuts, const std::vector<std::string>& layers, const PlanarRect& strip, bool normal_x,
                                  bool forward, int32_t min_depth, int32_t grid, int32_t net, const PGGeometryIndex* upper_metal = nullptr,
                                  const std::string& upper_layer = "", int32_t upper_clear = 0)
{
  const int32_t low = normal_x ? strip.get_ll_x() : strip.get_ll_y();
  const int32_t high = normal_x ? strip.get_ur_x() : strip.get_ur_y();
  PGIntervals blocked;
  for (const auto& layer : layers) {
    if (cuts.coversLanding(layer, strip, net)) {
      return {};
    }
    for (const auto& box : cuts.queryBlockingRects(layer, strip, net)) {
      blocked.emplace_back(normal_x ? box.get_ll_x() : box.get_ll_y(), normal_x ? box.get_ur_x() : box.get_ur_y());
    }
  }
  if (upper_metal != nullptr && !upper_layer.empty()) {
    upper_metal->visitNearby(upper_layer, strip, upper_clear, [&](const PGGeometryIndex::Obstacle& obs) {
      if (obs.net == net) {
        return true;
      }
      const int32_t req = std::max(upper_clear, obs.required_spacing);
      if (!rectsConflictWithSpacing(strip, obs.rect, req)) {
        return true;
      }
      blocked.emplace_back((normal_x ? obs.rect.get_ll_x() : obs.rect.get_ll_y()) - req, (normal_x ? obs.rect.get_ur_x() : obs.rect.get_ur_y()) + req);
      return true;
    });
  }
  if (blocked.empty()) {
    return {{low, high}};
  }
  mergePGIntervals(blocked);
  PGIntervals clean;
  int32_t cursor = low;
  for (auto [begin, end] : blocked) {
    if (cursor < begin) {
      clean.emplace_back(cursor, begin);
    }
    cursor = std::max(cursor, end);
  }
  if (cursor < high) {
    clean.emplace_back(cursor, high);
  }
  std::sort(clean.begin(), clean.end(), [forward](auto a, auto b) {
    const int32_t la = a.second - a.first;
    const int32_t lb = b.second - b.first;
    return la != lb ? la > lb : (forward ? a.second > b.second : a.first < b.first);
  });

  PGIntervals landings;
  for (auto [begin, end] : clean) {
    const int32_t lo = FPUTIL.alignDown(std::max(low, begin - min_depth / 2), grid);
    const int32_t hi = FPUTIL.alignUp(std::min(high, end + min_depth / 2), grid);
    if (hi - lo >= min_depth) {
      landings.emplace_back(lo, hi);
    }
    const int32_t inner_lo = FPUTIL.alignUp(begin, grid);
    const int32_t inner_hi = FPUTIL.alignDown(end, grid);
    if (inner_hi - inner_lo >= min_depth && (inner_lo != lo || inner_hi != hi)) {
      landings.emplace_back(inner_lo, inner_hi);
    }
  }
  if (upper_metal == nullptr && std::find(landings.begin(), landings.end(), std::pair{low, high}) == landings.end()) {
    landings.emplace_back(low, high);
  }
  return landings;
}

inline int32_t pgStackMaxWidth(const Database& database, const RoutingLayer& first, const RoutingLayer& second)
{
  const int32_t low_order = std::min(first.get_order(), second.get_order());
  const int32_t high_order = std::max(first.get_order(), second.get_order());
  int32_t cap = INT32_MAX;
  for (const auto& layer : database.get_routing_layer_list()) {
    if (layer.get_order() >= low_order && layer.get_order() <= high_order && layer.get_max_width() > 0) {
      cap = std::min(cap, layer.get_max_width());
    }
  }
  return cap;
}

inline int32_t ioAccessSeparation(const RoutingLayer& layer, int32_t width, const PlanarCoord& start, const PlanarCoord& end, int32_t grid,
                                  int32_t configured_bridge_spacing, int32_t enclosed_channel_gap = 0)
{
  const int32_t length = std::abs(end.get_x() - start.get_x()) + std::abs(end.get_y() - start.get_y());
  int32_t separation = std::max({grid, layer.get_io_spacing(), FPI.getRoutingLayerSpacing(layer.get_name(), width, length)});
  const int32_t gap = length - width;
  if (gap > 0 && layer.get_min_enclosed_area() > 0) {
    separation = std::max(separation, ceilDivInt32(layer.get_min_enclosed_area(), gap));
  }
  if (enclosed_channel_gap > 0 && layer.get_min_enclosed_area() > 0) {
    separation = std::max(separation, ceilDivInt32(layer.get_min_enclosed_area(), enclosed_channel_gap));
  }
  return std::max(separation, configured_bridge_spacing);
}

// Local staging occupancy for multi-finger planning and intra-finger via checks.
struct LocalPlanOccupancy
{
  std::vector<std::tuple<std::string, PlanarRect, int32_t, std::optional<PlanarRect>>> wires;
  std::vector<std::tuple<std::string, PlanarRect, int32_t>> vias;
  std::vector<std::pair<std::string, PlanarRect>> cuts;
  std::vector<std::tuple<std::string, int32_t, int32_t, int32_t>> access_points;  // (pin_layer, tangent, width, sep)

  static std::vector<PlanarRect> subtractRect(const PlanarRect& r, const PlanarRect& cutout)
  {
    const int32_t lx = std::max(r.get_ll_x(), cutout.get_ll_x());
    const int32_t ly = std::max(r.get_ll_y(), cutout.get_ll_y());
    const int32_t ux = std::min(r.get_ur_x(), cutout.get_ur_x());
    const int32_t uy = std::min(r.get_ur_y(), cutout.get_ur_y());
    if (lx >= ux || ly >= uy) {
      return {r};
    }
    std::vector<PlanarRect> pieces;
    if (r.get_ll_x() < lx) {
      pieces.emplace_back(r.get_ll_x(), r.get_ll_y(), lx, r.get_ur_y());
    }
    if (ux < r.get_ur_x()) {
      pieces.emplace_back(ux, r.get_ll_y(), r.get_ur_x(), r.get_ur_y());
    }
    if (r.get_ll_y() < ly) {
      pieces.emplace_back(lx, r.get_ll_y(), ux, ly);
    }
    if (uy < r.get_ur_y()) {
      pieces.emplace_back(lx, uy, ux, r.get_ur_y());
    }
    return pieces;
  }

  bool wireClear(const std::string& layer, const PlanarRect& box, int32_t spacing, const PlanarRect* shared_contact) const
  {
    for (const auto& [w_layer, w_box, w_sep, w_shared] : wires) {
      if (w_layer != layer) {
        continue;
      }
      const int32_t req = std::max(spacing, w_sep);
      if (!rectsConflictWithSpacing(box, w_box, req)) {
        continue;
      }
      const PlanarRect* shared = shared_contact != nullptr ? shared_contact : (w_shared ? &*w_shared : nullptr);
      if (shared != nullptr) {
        bool ok = true;
        for (const auto& a : subtractRect(box, *shared)) {
          for (const auto& b : subtractRect(w_box, *shared)) {
            if (rectsConflictWithSpacing(a, b, req)) {
              ok = false;
              break;
            }
          }
          if (!ok) {
            break;
          }
        }
        if (ok) {
          continue;
        }
      }
      return false;
    }
    for (const auto& [v_layer, v_box, v_keepout] : vias) {
      if (v_layer == layer && rectsConflictWithSpacing(box, v_box, std::max(spacing, v_keepout))) {
        return false;
      }
    }
    return true;
  }

  bool viaShapeClear(const std::string& layer, const PlanarRect& shape, int32_t keepout) const
  {
    for (const auto& [w_layer, w_box, w_sep, w_shared] : wires) {
      if (w_layer == layer && rectsConflictWithSpacing(shape, w_box, std::max(keepout, w_sep))) {
        return false;
      }
    }
    for (const auto& [v_layer, v_box, v_keepout] : vias) {
      if (v_layer == layer && rectsConflictWithSpacing(shape, v_box, std::max(keepout, v_keepout))) {
        return false;
      }
    }
    return true;
  }

  bool cutsClear(const std::vector<InstancePinShape>& cand_cuts) const
  {
    for (const auto& c : cand_cuts) {
      const auto rule = FPI.getCutLayerSpacingRule(c.get_layer_name());
      for (const auto& [o_layer, o_box] : cuts) {
        if (o_layer != c.get_layer_name()) {
          continue;
        }
        const int64_t sx = std::max(int64_t(c.get_ll_x()) - o_box.get_ur_x(), int64_t(o_box.get_ll_x()) - c.get_ur_x());
        const int64_t sy = std::max(int64_t(c.get_ll_y()) - o_box.get_ur_y(), int64_t(o_box.get_ll_y()) - c.get_ur_y());
        if (sx <= 0 && sy <= 0) {
          return false;
        }
        const int64_t perp = -int64_t(rule.prl);
        if (rule.sameNetUsesPrl() && ((sx < rule.prl_spacing && sy < perp) || (sy < rule.prl_spacing && sx < perp))) {
          return false;
        }
        const int64_t dx = std::max<int64_t>(0, sx);
        const int64_t dy = std::max<int64_t>(0, sy);
        const int64_t req = rule.same_net;
        if (dx < req && dy < req && dx * dx + dy * dy < req * req) {
          return false;
        }
      }
    }
    return true;
  }

  bool accessClear(const std::string& pin_layer, int32_t tangent, int32_t width, int32_t sep, int32_t min_sibling_gap) const
  {
    for (const auto& [ap_layer, ap_t, ap_w, ap_sep] : access_points) {
      if (ap_layer != pin_layer) {
        continue;
      }
      const int32_t req_gap = std::max({sep, ap_sep, min_sibling_gap});
      if (std::abs(tangent - ap_t) < (width + ap_w) / 2 + req_gap) {
        return false;
      }
    }
    return true;
  }

  void stageVia(PGSegment& via, int32_t clearance, bool technology_rules)
  {
    for (const auto& shape : viaLayerShapes(via, technology_rules)) {
      const int32_t via_sp = std::max(0, FPI.getRoutingLayerSpacing(shape.get_layer_name(), std::min(shape.get_width(), shape.get_height()),
                                                                    std::max(shape.get_width(), shape.get_height())));
      vias.emplace_back(shape.get_layer_name(), shape, std::max(via_sp, clearance));
    }
    if (technology_rules) {
      for (const auto& cut : FPI.getPGViaCutShapes(via)) {
        cuts.emplace_back(cut.get_layer_name(), PlanarRect(cut.get_ll_x(), cut.get_ll_y(), cut.get_ur_x(), cut.get_ur_y()));
      }
    }
  }
};

// Atomically commits a batch of vias, rolling back both segments and via_key_set
// on any failure and indexing into geometry/cut indexes only after all succeed.
template <typename AddViaFn>
inline bool commitIOViaBatch(Database& database, PGModel& pg_model, const std::string& net_name, int32_t net_idx,
                             const std::vector<PGSegment>& via_specs, bool technology_rules, PGGeometryIndex& geometry,
                             PGCutGeometryIndex& cut_geometry, PGGeometryIndex& io_paths, PGGeometryIndex& existing_vias, AddViaFn&& add_via)
{
  auto& segments = database.get_pg_segment_list();
  auto& via_keys = pg_model.get_via_key_set();
  const size_t seg_before = segments.size();
  std::vector<std::string> inserted_keys;
  inserted_keys.reserve(via_specs.size());

  for (const auto& via_spec : via_specs) {
    const size_t before_one = segments.size();
    if (!add_via(via_spec)) {
      segments.resize(seg_before);
      for (const auto& k : inserted_keys) {
        via_keys.erase(k);
      }
      return false;
    }
    if (segments.size() > before_one) {
      const auto& added = segments.back();
      inserted_keys.push_back(FPUTIL.getString(net_name, "|", added.get_bottom_layer_name(), "|", added.get_top_layer_name(), "|",
                                               added.get_cut_layer_name(), "|", added.get_start_x(), "|", added.get_start_y(), "|",
                                               added.get_via_width(), "|", added.get_via_height(), "|", added.is_followpin_via()));
    }
  }

  for (size_t idx = seg_before; idx < segments.size(); ++idx) {
    PGSegment& added_via = segments[idx];
    addPGSegmentCutGeometry(cut_geometry, database, added_via, technology_rules);
    for (const auto& shape : viaLayerShapes(added_via, technology_rules)) {
      geometry.add(shape.get_layer_name(), shape, net_idx);
      io_paths.add(shape.get_layer_name(), shape, -1);
      existing_vias.add(shape.get_layer_name(), shape, -1);
    }
  }
  return true;
}

struct IORingConnectContext
{
  PGModel& pg_model;
  std::vector<IOPortTask>& tasks;
  const std::map<int32_t, IOStripeMap>& ring_targets;
  PGGeometryIndex& geometry;
  PGCutGeometryIndex& cut_geometry;
  PGGeometryIndex& io_paths;
  PGGeometryIndex& existing_vias;
  bool technology_rules = false;
  int32_t grid = 1;
  int32_t configured_bridge_spacing = 0;
  IOCoreRouteStats& route_stats;
  std::vector<std::string>& contact_details;
  std::vector<IORingPortSummary>& ring_summaries;
};

enum class RingStepMode
{
  kNone,
  kOnPin,
  kMargin
};

inline bool ringSideMatchesDieSide(RingSide ring_side, DieSide die_side)
{
  return (ring_side == RingSide::kLeft && die_side == DieSide::kLeft) || (ring_side == RingSide::kRight && die_side == DieSide::kRight)
         || (ring_side == RingSide::kBottom && die_side == DieSide::kBottom) || (ring_side == RingSide::kTop && die_side == DieSide::kTop);
}

inline int32_t normalGapToBox(DieSide side, const PlanarRect& pin, const PlanarRect& box)
{
  if (side == DieSide::kLeft)
    return box.get_ll_x() - pin.get_ur_x();
  if (side == DieSide::kRight)
    return pin.get_ll_x() - box.get_ur_x();
  if (side == DieSide::kBottom)
    return box.get_ll_y() - pin.get_ur_y();
  return pin.get_ll_y() - box.get_ur_y();
}

struct FacingRingTarget
{
  const ResolvedRingGroup* group = nullptr;
  const ResolvedRingBar* bar = nullptr;
  IOStripeTarget target;
  int32_t ring_spacing = 0;
  int32_t normal_gap = INT32_MAX;
};

struct RingRouteChoice
{
  int32_t strategy_rank = 0;
  int32_t normal_gap = INT32_MAX;
  int32_t total_via_transitions = 0;
  int32_t non_preferred_main = 0;
  int32_t neg_pin_order = 0;
  int32_t neg_route_order = 0;
  int32_t group_idx = 0;
  int32_t ring_idx = 0;
  size_t target_db_idx = 0;
  RingStepMode step_mode = RingStepMode::kNone;
  const FacingRingTarget* ring_target = nullptr;
  const RoutingLayer* pin_layer = nullptr;
  const RoutingLayer* route_layer = nullptr;
  const RoutingLayer* target_layer = nullptr;

  auto sortKey() const
  {
    return std::tie(strategy_rank, normal_gap, total_via_transitions, non_preferred_main, neg_pin_order, neg_route_order, group_idx, ring_idx, target_db_idx);
  }
};

struct IORingFingerProposal
{
  int32_t tangent = 0;
  int32_t pin_width = 0;
  int32_t route_width = 0;
  int32_t separation = 0;
  int64_t bottleneck_via_score = std::numeric_limits<int64_t>::max();
  int32_t step_via_cuts = 0;
  int32_t target_via_cuts = 0;
  bool has_via = false;
  std::string pin_layer;
  std::string route_layer;
  std::string target_layer;
  std::string mode_name;
  size_t target_database_index = 0;
  PlanarCoord start;
  PlanarCoord io_inner;
  PlanarCoord end;
  PlanarRect pin_contact_box;
  PlanarRect stripe_contact_box;
  std::vector<PGSegment> wires;
  std::vector<PGSegment> vias;
  std::vector<std::pair<std::string, PlanarRect>> via_cut_shapes;
  std::vector<std::tuple<std::string, PlanarRect, int32_t>> wire_keepouts;
  std::vector<std::tuple<std::string, PlanarRect, int32_t>> via_keepouts;
};

struct IORingCandidatePlan
{
  const RingRouteChoice* choice = nullptr;
  int32_t finger_width = 0;
  int64_t total_access_width = 0;
  int64_t total_bottleneck_via_score = 0;
  int32_t min_sibling_gap = 0;
  std::vector<IORingFingerProposal> fingers;

  bool empty() const { return fingers.empty(); }

  void finalizeMetrics()
  {
    total_access_width = 0;
    total_bottleneck_via_score = 0;
    min_sibling_gap = INT32_MAX;
    finger_width = fingers.empty() ? 0 : fingers.front().route_width;
    std::vector<std::pair<int32_t, int32_t>> spans;
    spans.reserve(fingers.size());
    for (const auto& f : fingers) {
      total_access_width += f.route_width;
      total_bottleneck_via_score
          += (f.bottleneck_via_score < std::numeric_limits<int64_t>::max()) ? f.bottleneck_via_score : int64_t(f.route_width) * 1000;
      spans.emplace_back(f.tangent - f.route_width / 2, f.tangent + f.route_width / 2);
    }
    std::sort(spans.begin(), spans.end());
    for (size_t i = 1; i < spans.size(); ++i)
      min_sibling_gap = std::min(min_sibling_gap, spans[i].first - spans[i - 1].second);
    if (spans.size() <= 1)
      min_sibling_gap = 0;
  }
};

inline void addProposalToOccupancy(LocalPlanOccupancy& occ, const IORingFingerProposal& prop, const std::optional<PlanarRect>& shared_contact)
{
  for (const auto& [layer, box, sep] : prop.wire_keepouts)
    occ.wires.emplace_back(layer, box, sep, shared_contact);
  for (const auto& [layer, box, keepout] : prop.via_keepouts)
    occ.vias.emplace_back(layer, box, keepout);
  for (const auto& c : prop.via_cut_shapes)
    occ.cuts.push_back(c);
  occ.access_points.emplace_back(prop.pin_layer, prop.tangent, prop.pin_width, prop.separation);
}

inline bool isBetterRingPlan(const IORingCandidatePlan& candidate, const IORingCandidatePlan& best, int32_t min_needed)
{
  if (candidate.empty())
    return false;
  if (best.empty())
    return true;
  const int32_t req = std::max(1, min_needed);
  const int32_t cand_req = std::min(req, static_cast<int32_t>(candidate.fingers.size()));
  const int32_t best_req = std::min(req, static_cast<int32_t>(best.fingers.size()));
  return std::tuple{cand_req, candidate.total_access_width, candidate.total_bottleneck_via_score, candidate.fingers.size(), candidate.min_sibling_gap}
         > std::tuple{best_req, best.total_access_width, best.total_bottleneck_via_score, best.fingers.size(), best.min_sibling_gap};
}

class IORingFingerProber
{
 public:
  IORingFingerProber(IORingConnectContext& ctx, Database& db) : _ctx(ctx), _db(db) {}

  RoutingLayer* findLayer(const std::string& name) const
  {
    const auto it = _db.get_routing_layer_name_to_idx_map().find(name);
    return it == _db.get_routing_layer_name_to_idx_map().end() ? nullptr : &_db.get_routing_layer_list()[it->second];
  }

  std::optional<IORingFingerProposal> probeFinger(const IOPortTask& task, const RingRouteChoice& choice, const InstancePinShape& pin, int32_t width,
                                                  int32_t tangent, int32_t min_sibling_gap, const LocalPlanOccupancy& occ) const
  {
    if (choice.step_mode == RingStepMode::kNone)
      return probeStraightFinger(task, choice, pin, width, tangent, min_sibling_gap, occ);
    int32_t pin_w = choice.pin_layer->get_max_width() > 0 ? std::min(width, choice.pin_layer->get_max_width()) : width;
    pin_w = FPUTIL.alignDown(pin_w, 2 * _ctx.grid);
    if (pin_w < choice.pin_layer->get_min_width())
      return std::nullopt;
    return probeStepUpFinger(task, choice, pin, pin_w, width, tangent, min_sibling_gap, occ);
  }

 private:
  std::pair<int64_t, int32_t> viaScore(PGSegment& via) const
  {
    if (_ctx.technology_rules) {
      const int32_t cuts = FPI.getPGViaCutCount(via);
      return {cuts, cuts};
    }
    return {int64_t(via.get_via_width()) * via.get_via_height(), 1};
  }

  bool accessPointClear(const IOPortTask& task, const std::string& pin_layer, int32_t tangent, int32_t width, int32_t sep, int32_t min_sibling_gap,
                        const LocalPlanOccupancy& occ) const
  {
    if (const auto it = task.access_points.find(pin_layer); it != task.access_points.end()) {
      for (const auto& ap : it->second) {
        if (std::abs(tangent - ap.tangent) < (width + ap.width) / 2 + std::max(sep, ap.separation))
          return false;
      }
    }
    return occ.accessClear(pin_layer, tangent, width, sep, min_sibling_gap);
  }

  void appendViaKeepouts(PGSegment& via, int32_t clearance, IORingFingerProposal& prop) const
  {
    for (const auto& shape : viaLayerShapes(via, _ctx.technology_rules)) {
      const auto* vl = findLayer(shape.get_layer_name());
      const int32_t via_sp = vl == nullptr ? 0
                                           : std::max(0, FPI.getRoutingLayerSpacing(vl->get_name(), std::min(shape.get_width(), shape.get_height()),
                                                                                    std::max(shape.get_width(), shape.get_height())));
      prop.via_keepouts.emplace_back(shape.get_layer_name(), shape, std::max(via_sp, clearance));
    }
    if (_ctx.technology_rules) {
      for (const auto& cut : FPI.getPGViaCutShapes(via))
        prop.via_cut_shapes.emplace_back(cut.get_layer_name(), PlanarRect(cut.get_ll_x(), cut.get_ll_y(), cut.get_ur_x(), cut.get_ur_y()));
    }
  }

  std::optional<PGSegment> checkWire(const std::string& net_name, int32_t net_idx, const RoutingLayer& layer, int32_t width, const PlanarCoord& p1,
                                     const PlanarCoord& p2, int32_t separation, const PlanarRect* shared_target, bool standalone_min_shape,
                                     const LocalPlanOccupancy& occ) const
  {
    const int32_t grid = _ctx.grid;
    if (width < layer.get_min_width() || (layer.get_max_width() > 0 && width > layer.get_max_width()) || width % (2 * grid) != 0 || p1 == p2
        || p1.get_x() % grid || p1.get_y() % grid || p2.get_x() % grid || p2.get_y() % grid)
      return std::nullopt;
    PGSegment line = makeIOLine(net_name, layer.get_name(), width, p1, p2);
    const PlanarRect box = wireRect(line);
    if (!rectContained(box, _db.get_die()))
      return std::nullopt;
    const int32_t length = std::abs(p2.get_x() - p1.get_x()) + std::abs(p2.get_y() - p1.get_y());
    if ((standalone_min_shape && length < layer.get_min_width())
        || int64_t(width) * (standalone_min_shape ? length : (length + width)) < layer.get_min_area())
      return std::nullopt;
    if (!_ctx.geometry.clear(layer.get_name(), box, net_idx, separation) || !_ctx.io_paths.clear(layer.get_name(), box, -2, separation, shared_target)
        || !occ.wireClear(layer.get_name(), box, separation, shared_target))
      return std::nullopt;
    return line;
  }

  std::optional<PGSegment> fitCrossingVia(const std::string& net_name, int32_t net_idx, const RoutingLayer& first_layer, const PlanarRect& first_rect,
                                          const RoutingLayer& second_layer, const PlanarRect& second_rect, int32_t same_net_via_clearance,
                                          const LocalPlanOccupancy& occ) const
  {
    const int32_t grid = _ctx.grid;
    const bool first_lower = first_layer.get_order() < second_layer.get_order();
    const std::string& bottom_layer = first_lower ? first_layer.get_name() : second_layer.get_name();
    const std::string& top_layer = first_lower ? second_layer.get_name() : first_layer.get_name();
    const PlanarRect& bottom_rect = first_lower ? first_rect : second_rect;
    const PlanarRect& top_rect = first_lower ? second_rect : first_rect;
    const PlanarRect overlap = rectOverlap(first_rect, second_rect);
    if (overlap.get_width() <= 0 || overlap.get_height() <= 0)
      return std::nullopt;

    int32_t via_x = FPUTIL.alignDown((overlap.get_ll_x() + overlap.get_ur_x()) / 2, grid);
    int32_t via_y = FPUTIL.alignDown((overlap.get_ll_y() + overlap.get_ur_y()) / 2, grid);
    int32_t via_w = overlap.get_width(), via_h = overlap.get_height();
    const auto [min_w, min_h] = FPI.getPGViaMinSize(bottom_layer, top_layer);
    if (min_w > 0 && min_h > 0) {
      const auto landing = fitLayerCrossingVia(bottom_layer, bottom_rect, top_layer, top_rect, overlap, min_w, min_h, grid);
      if (!landing.has_value())
        return std::nullopt;
      via_x = landing->x;
      via_y = landing->y;
      via_w = landing->width;
      via_h = landing->height;
    } else {
      via_w = FPUTIL.alignDown(via_w, 2 * grid);
      via_h = FPUTIL.alignDown(via_h, 2 * grid);
      if (via_w <= 0 || via_h <= 0)
        return std::nullopt;
    }

    PGSegment probe_via;
    probe_via.set_net_name(net_name);
    probe_via.set_type(PGSegmentType::kVia);
    probe_via.set_bottom_layer_name(bottom_layer);
    probe_via.set_top_layer_name(top_layer);
    probe_via.set_start_coord(via_x, via_y);
    probe_via.set_end_coord(via_x, via_y);
    probe_via.set_generated(true);
    if (!fitVia(probe_via, via_w, via_h))
      return std::nullopt;

    auto legal = [&]() {
      const auto metal = viaLayerShapes(probe_via, _ctx.technology_rules);
      if (metal.empty())
        return false;
      for (const auto& shape : metal) {
        const auto* via_layer = findLayer(shape.get_layer_name());
        if (via_layer == nullptr || (via_layer->get_max_width() > 0 && std::min(shape.get_width(), shape.get_height()) > via_layer->get_max_width())
            || (shape.get_layer_name() == bottom_layer && !rectContained(shape, bottom_rect))
            || (shape.get_layer_name() == top_layer && !rectContained(shape, top_rect)))
          return false;
        const int32_t via_sp = std::max(0, FPI.getRoutingLayerSpacing(via_layer->get_name(), std::min(shape.get_width(), shape.get_height()),
                                                                      std::max(shape.get_width(), shape.get_height())));
        const int32_t keepout = std::max(via_sp, same_net_via_clearance);
        if (!rectContained(shape, _db.get_die()) || !_ctx.geometry.clear(shape.get_layer_name(), shape, net_idx, via_sp)
            || !_ctx.io_paths.clear(shape.get_layer_name(), shape, -2, keepout) || !_ctx.existing_vias.clear(shape.get_layer_name(), shape, -2, keepout)
            || !occ.viaShapeClear(shape.get_layer_name(), shape, keepout))
          return false;
      }
      return viaCutsClear(probe_via, _ctx.cut_geometry, net_idx, _ctx.technology_rules)
             && (!_ctx.technology_rules || occ.cutsClear(FPI.getPGViaCutShapes(probe_via)));
    };

    if (legal())
      return probe_via;
    // Clamp via footprint for narrow intermediate layer MAXWIDTH without shrinking the routing wire itself.
    const int32_t stack_cap = pgStackMaxWidth(_db, first_layer, second_layer);
    if (stack_cap < INT32_MAX && std::min(via_w, via_h) > stack_cap) {
      const int32_t cw = FPUTIL.alignDown(std::min(via_w, stack_cap), 2 * grid);
      const int32_t ch = FPUTIL.alignDown(std::min(via_h, stack_cap), 2 * grid);
      for (auto [tw, th] : {std::pair{via_w, ch}, std::pair{cw, via_h}, std::pair{cw, ch}}) {
        if (tw > 0 && th > 0) {
          probe_via.set_start_coord(via_x, via_y);
          probe_via.set_end_coord(via_x, via_y);
          if (fitVia(probe_via, tw, th) && legal())
            return probe_via;
        }
      }
      probe_via.set_start_coord(via_x, via_y);
      probe_via.set_end_coord(via_x, via_y);
      fitVia(probe_via, via_w, via_h);
    }
    if (min_w > 0 && min_h > 0 && retryCrossingVia(probe_via, bottom_rect, top_rect, overlap, min_w, min_h, grid, _ctx.cut_geometry, net_idx, legal))
      return probe_via;
    return std::nullopt;
  }

  std::optional<IORingFingerProposal> probeStraightFinger(const IOPortTask& task, const RingRouteChoice& choice, const InstancePinShape& pin, int32_t width,
                                                          int32_t tangent, int32_t min_sibling_gap, const LocalPlanOccupancy& occ) const
  {
    const std::string& net_name = task.instance->get_io_cell_net_name();
    const bool normal_x = task.side == DieSide::kLeft || task.side == DieSide::kRight;
    const bool forward = task.side == DieSide::kLeft || task.side == DieSide::kBottom;
    const auto& pin_layer = *choice.pin_layer;
    const auto& target_layer = *choice.target_layer;
    const auto& target = choice.ring_target->target;
    const bool cross_layer = pin_layer.get_name() != target_layer.get_name();

    const PlanarCoord start = ioRouteStart(task.side, pin, width, tangent, _ctx.grid);
    if (start.get_x() == INT32_MIN || start.get_y() == INT32_MIN)
      return std::nullopt;
    const int32_t snapped_t = normal_x ? start.get_y() : start.get_x();
    const PlanarCoord io_inner = ioInnerBoundaryPoint(task.side, pin, snapped_t);
    const PlanarCoord end = crossLayerBridgeOuterBoundary(task.side, target.segment, start, width, _ctx.grid, cross_layer);
    if (end.get_x() == INT32_MIN || end.get_y() == INT32_MIN || io_inner.get_x() % _ctx.grid || io_inner.get_y() % _ctx.grid)
      return std::nullopt;
    const int32_t a0 = normal_x ? start.get_x() : start.get_y();
    const int32_t a1 = normal_x ? io_inner.get_x() : io_inner.get_y();
    const int32_t a2 = normal_x ? end.get_x() : end.get_y();
    if (forward ? (a1 <= a0 || a2 < a1) : (a1 >= a0 || a2 > a1))
      return std::nullopt;

    const PlanarRect target_box = wireRect(target.segment);
    const int32_t channel_gap = !cross_layer ? normalGapToBox(task.side, pin, target_box) : 0;
    const int32_t sep = ioAccessSeparation(pin_layer, width, start, end, _ctx.grid, _ctx.configured_bridge_spacing, channel_gap);
    if (!accessPointClear(task, pin_layer.get_name(), snapped_t, width, sep, min_sibling_gap, occ))
      return std::nullopt;
    const PlanarRect target_seg_box = segmentRect(target.segment);
    auto line = checkWire(net_name, task.net_idx, pin_layer, width, start, end, sep, cross_layer ? nullptr : &target_seg_box, false, occ);
    if (!line)
      return std::nullopt;
    const PlanarRect wire_box = wireRect(*line);
    const int32_t via_clear
        = std::max({sep, pin_layer.get_spacing(), target_layer.get_spacing(), pin_layer.get_prefer_track_pitch(), target_layer.get_prefer_track_pitch()});
    if (cross_layer && !_ctx.existing_vias.clear(pin_layer.get_name(), wire_box, -2, via_clear))
      return std::nullopt;
    const PlanarRect pin_contact = segmentRect(*line);
    if (!coversPinCrossSection(pin_contact, pin, task.side) || !coversStripeCrossSection(wire_box, target.segment))
      return std::nullopt;

    IORingFingerProposal prop{snapped_t, width, width, sep, std::numeric_limits<int64_t>::max(), 0, 0, cross_layer, pin_layer.get_name(),
                              pin_layer.get_name(), target_layer.get_name(), cross_layer ? "cross_layer_bridge" : "straight_bridge", target.database_index,
                              start, io_inner, end, pin_contact, wire_box, {*line}, {}, {}, {{pin_layer.get_name(), wire_box, sep}}, {}};
    if (cross_layer) {
      auto via = fitCrossingVia(net_name, task.net_idx, pin_layer, wire_box, target_layer, target_box, via_clear, occ);
      if (!via)
        return std::nullopt;
      const auto [score, cuts] = viaScore(*via);
      prop.bottleneck_via_score = score;
      prop.target_via_cuts = cuts;
      appendViaKeepouts(*via, via_clear, prop);
      prop.vias.push_back(std::move(*via));
    }
    return prop;
  }

  std::optional<IORingFingerProposal> probeStepUpFinger(const IOPortTask& task, const RingRouteChoice& choice, const InstancePinShape& pin,
                                                        int32_t pin_width, int32_t upper_width, int32_t tangent, int32_t min_sibling_gap,
                                                        const LocalPlanOccupancy& occ) const
  {
    const std::string& net_name = task.instance->get_io_cell_net_name();
    const bool normal_x = task.side == DieSide::kLeft || task.side == DieSide::kRight;
    const bool forward = task.side == DieSide::kLeft || task.side == DieSide::kBottom;
    const auto& pin_layer = *choice.pin_layer;
    const auto& upper_layer = *choice.route_layer;
    const auto& target_layer = *choice.target_layer;
    const auto& target = choice.ring_target->target;
    const bool cross_target = upper_layer.get_name() != target_layer.get_name();
    const int32_t grid = _ctx.grid;

    const PlanarCoord start = ioRouteStart(task.side, pin, pin_width, tangent, grid);
    if (start.get_x() == INT32_MIN || start.get_y() == INT32_MIN)
      return std::nullopt;
    const int32_t snapped_t = normal_x ? start.get_y() : start.get_x();
    const PlanarCoord io_inner = ioInnerBoundaryPoint(task.side, pin, snapped_t);
    const PlanarCoord end = crossLayerBridgeOuterBoundary(task.side, target.segment, start, upper_width, grid, cross_target);
    if (end.get_x() == INT32_MIN || end.get_y() == INT32_MIN)
      return std::nullopt;
    const int32_t a0 = normal_x ? start.get_x() : start.get_y();
    const int32_t io_axis = normal_x ? io_inner.get_x() : io_inner.get_y();
    const int32_t a2 = normal_x ? end.get_x() : end.get_y();
    if (forward ? (io_axis <= a0 || a2 <= io_axis) : (io_axis >= a0 || a2 >= io_axis))
      return std::nullopt;

    const auto [min_vw, min_vh] = FPI.getPGViaMinSize(pin_layer.get_name(), upper_layer.get_name());
    const int32_t overlap_t = std::min(pin_width, upper_width);
    int32_t min_via_n = INT32_MAX;
    for (auto [depth, tang] : {std::pair{min_vw, min_vh}, std::pair{min_vh, min_vw}}) {
      if (tang <= overlap_t)
        min_via_n = std::min(min_via_n, std::max(grid, depth));
    }
    if (min_via_n == INT32_MAX)
      return std::nullopt;

    const PlanarRect target_wire_box = wireRect(target.segment);
    const PlanarRect target_seg_box = segmentRect(target.segment);
    const auto cut_layers = FPI.getPGViaCutLayerNames(pin_layer.get_name(), upper_layer.get_name());

    auto try_landing = [&](const std::optional<PlanarCoord>& pin_end, const PlanarCoord& upper_start,
                           const PlanarRect& pin_landing_cap) -> std::optional<IORingFingerProposal> {
      const int32_t pin_sep = ioAccessSeparation(pin_layer, pin_width, start, pin_end ? *pin_end : io_inner, grid, _ctx.configured_bridge_spacing);
      if (!accessPointClear(task, pin_layer.get_name(), snapped_t, pin_width, pin_sep, min_sibling_gap, occ))
        return std::nullopt;
      std::optional<PGSegment> pin_line;
      if (pin_end) {
        pin_line = checkWire(net_name, task.net_idx, pin_layer, pin_width, start, *pin_end, pin_sep, nullptr, true, occ);
        if (!pin_line)
          return std::nullopt;
      }
      const int32_t upper_sep = ioAccessSeparation(upper_layer, upper_width, upper_start, end, grid, _ctx.configured_bridge_spacing);
      auto upper_line = checkWire(net_name, task.net_idx, upper_layer, upper_width, upper_start, end, upper_sep,
                                  cross_target ? nullptr : &target_seg_box, cross_target, occ);
      if (!upper_line)
        return std::nullopt;
      const PlanarRect pin_box = pin_line ? wireRect(*pin_line) : pin_landing_cap;
      const PlanarRect upper_wire_box = wireRect(*upper_line);
      const int32_t step_via_clear = std::max(
          {pin_sep, upper_sep, pin_layer.get_spacing(), upper_layer.get_spacing(), pin_layer.get_prefer_track_pitch(), upper_layer.get_prefer_track_pitch()});
      if ((pin_line && !_ctx.existing_vias.clear(pin_layer.get_name(), pin_box, -2, step_via_clear))
          || (cross_target && !_ctx.existing_vias.clear(upper_layer.get_name(), upper_wire_box, -2, step_via_clear)))
        return std::nullopt;
      const PlanarRect pin_contact = pin_line ? segmentRect(*pin_line) : pin_landing_cap;
      if (!coversPinCrossSection(pin_line ? pin_contact : upper_wire_box, pin, task.side) || !coversStripeCrossSection(upper_wire_box, target.segment))
        return std::nullopt;

      auto step_via = fitCrossingVia(net_name, task.net_idx, pin_layer, pin_box, upper_layer, upper_wire_box, step_via_clear, occ);
      if (!step_via)
        return std::nullopt;
      std::optional<PGSegment> target_via;
      int32_t target_via_clear = 0;
      if (cross_target) {
        LocalPlanOccupancy via_occ = occ;
        via_occ.stageVia(*step_via, step_via_clear, _ctx.technology_rules);
        target_via_clear = std::max({upper_sep, upper_layer.get_spacing(), target_layer.get_spacing(), upper_layer.get_prefer_track_pitch(),
                                     target_layer.get_prefer_track_pitch()});
        target_via = fitCrossingVia(net_name, task.net_idx, upper_layer, upper_wire_box, target_layer, target_wire_box, target_via_clear, via_occ);
        if (!target_via || positiveOverlap(viaFootprint(*step_via), viaFootprint(*target_via)))
          return std::nullopt;
      }

      const auto [step_score, step_cuts] = viaScore(*step_via);
      int64_t bottleneck = step_score;
      int32_t target_cuts = 0;
      if (target_via) {
        const auto [t_score, t_cuts] = viaScore(*target_via);
        bottleneck = std::min(bottleneck, t_score);
        target_cuts = t_cuts;
      }
      IORingFingerProposal prop{snapped_t, pin_width, upper_width, std::max(pin_sep, upper_sep), bottleneck, step_cuts, target_cuts, true,
                                pin_layer.get_name(), upper_layer.get_name(), target_layer.get_name(),
                                choice.step_mode == RingStepMode::kOnPin ? "step_up_on_pin" : "step_up_margin", target.database_index,
                                pin_line ? start : upper_start, io_inner, end, pin_contact, upper_wire_box, {}, {}, {}, {}, {}};
      if (pin_line) {
        prop.wires.push_back(*pin_line);
        prop.wire_keepouts.emplace_back(pin_layer.get_name(), wireRect(*pin_line), pin_sep);
      }
      prop.wires.push_back(*upper_line);
      prop.wire_keepouts.emplace_back(upper_layer.get_name(), upper_wire_box, upper_sep);
      appendViaKeepouts(*step_via, step_via_clear, prop);
      prop.vias.push_back(std::move(*step_via));
      if (target_via) {
        appendViaKeepouts(*target_via, target_via_clear, prop);
        prop.vias.push_back(std::move(*target_via));
      }
      return prop;
    };

    if (choice.step_mode == RingStepMode::kOnPin) {
      const int32_t low = FPUTIL.alignUp(normal_x ? pin.get_ll_x() : pin.get_ll_y(), grid);
      const int32_t high = FPUTIL.alignDown(normal_x ? pin.get_ur_x() : pin.get_ur_y(), grid);
      if (high - low < min_via_n)
        return std::nullopt;
      auto landing_rect = [&](int32_t lo, int32_t hi) {
        return normal_x ? PlanarRect(lo, snapped_t - overlap_t / 2, hi, snapped_t + overlap_t / 2)
                        : PlanarRect(snapped_t - overlap_t / 2, lo, snapped_t + overlap_t / 2, hi);
      };
      const int32_t upper_clear = std::max(
          {grid, upper_layer.get_io_spacing(), FPI.getRoutingLayerSpacing(upper_layer.get_name(), upper_width, high - low), _ctx.configured_bridge_spacing});
      for (auto [lo, hi] : onPinIntervals(_ctx.cut_geometry, cut_layers, landing_rect(low, high), normal_x, forward, min_via_n, grid, task.net_idx,
                                          &_ctx.geometry, upper_layer.get_name(), upper_clear)) {
        const int32_t back = forward ? lo : hi;
        const PlanarCoord upper_on_pin = normal_x ? PlanarCoord(back, snapped_t) : PlanarCoord(snapped_t, back);
        if (auto cand = try_landing(std::nullopt, upper_on_pin, landing_rect(lo, hi)))
          return cand;
      }
      return std::nullopt;
    }

    // RingStepMode::kMargin fallback inside the channel before the nearest foreign pin-layer ring bar.
    const auto& core = _db.get_core();
    const int32_t core_axis = normal_x ? (forward ? core.get_ll_x() : core.get_ur_x()) : (forward ? core.get_ll_y() : core.get_ur_y());
    int32_t stop_axis = normal_x ? (forward ? std::min(core_axis, target_wire_box.get_ll_x()) : std::max(core_axis, target_wire_box.get_ur_x()))
                                 : (forward ? std::min(core_axis, target_wire_box.get_ll_y()) : std::max(core_axis, target_wire_box.get_ur_y()));
    for (const auto& group : _ctx.pg_model.get_ring_groups()) {
      for (const auto& bar : group.bars) {
        if (bar.layer_name != pin_layer.get_name() || bar.net_idx == task.net_idx || (normal_x ? !bar.is_vertical() : !bar.is_horizontal()))
          continue;
        const int32_t bar_near = normal_x ? (forward ? bar.rect.get_ll_x() : bar.rect.get_ur_x()) : (forward ? bar.rect.get_ll_y() : bar.rect.get_ur_y());
        if (forward ? (bar_near > io_axis) : (bar_near < io_axis)) {
          const PlanarCoord probe_stop = normal_x ? PlanarCoord(bar_near, snapped_t) : PlanarCoord(snapped_t, bar_near);
          const int32_t ext_sep = ioAccessSeparation(pin_layer, pin_width, start, probe_stop, grid, _ctx.configured_bridge_spacing);
          stop_axis = forward ? std::min(stop_axis, bar_near - ext_sep) : std::max(stop_axis, bar_near + ext_sep);
        }
      }
    }
    int32_t margin_min = FPUTIL.alignUp(forward ? io_axis : stop_axis, grid);
    int32_t margin_max = FPUTIL.alignDown(forward ? stop_axis : io_axis, grid);
    if (margin_min < margin_max) {
      const PlanarRect margin_probe = normal_x ? PlanarRect(margin_min, snapped_t - upper_width / 2, margin_max, snapped_t + upper_width / 2)
                                               : PlanarRect(snapped_t - upper_width / 2, margin_min, snapped_t + upper_width / 2, margin_max);
      const int32_t obs_clear
          = std::max({grid, upper_layer.get_io_spacing(), FPI.getRoutingLayerSpacing(upper_layer.get_name(), upper_width, margin_max - margin_min),
                      _ctx.configured_bridge_spacing});
      _ctx.geometry.visitNearby(upper_layer.get_name(), margin_probe, obs_clear, [&](const PGGeometryIndex::Obstacle& obs) {
        const int32_t req = std::max(obs_clear, obs.required_spacing);
        if (obs.net == task.net_idx || !rectsConflictWithSpacing(margin_probe, obs.rect, req))
          return true;
        const int32_t obs_edge = normal_x ? (forward ? obs.rect.get_ur_x() : obs.rect.get_ll_x()) : (forward ? obs.rect.get_ur_y() : obs.rect.get_ll_y());
        if (forward && obs_edge < margin_max)
          margin_min = std::max(margin_min, FPUTIL.alignUp(obs_edge + req, grid));
        else if (!forward && obs_edge > margin_min)
          margin_max = std::min(margin_max, FPUTIL.alignDown(obs_edge - req, grid));
        return true;
      });
    }
    const int32_t avail_margin = margin_max - margin_min;
    if (avail_margin < min_via_n)
      return std::nullopt;

    const int32_t desired = FPUTIL.alignUp(std::max({overlap_t, min_via_n, pin_layer.get_min_width(), upper_layer.get_min_width()}), 2 * grid);
    const int32_t full_depth = std::min(desired, avail_margin), min_depth = FPUTIL.alignUp(min_via_n, grid);
    int32_t cut_spacing = 0;
    for (const auto& layer : cut_layers) {
      const auto rule = FPI.getCutLayerSpacingRule(layer);
      cut_spacing = std::max({cut_spacing, rule.diff_net, rule.prl_spacing});
    }
    const int32_t pin_sep_margin = ioAccessSeparation(pin_layer, pin_width, start,
                                                      normal_x ? PlanarCoord(stop_axis, snapped_t) : PlanarCoord(snapped_t, stop_axis), grid,
                                                      _ctx.configured_bridge_spacing);
    const int32_t upper_clear = std::max(
        {grid, upper_layer.get_io_spacing(), FPI.getRoutingLayerSpacing(upper_layer.get_name(), upper_width, avail_margin), _ctx.configured_bridge_spacing});

    std::vector<int32_t> depths;
    for (int32_t raw : {full_depth, full_depth - upper_clear, full_depth - upper_clear - pin_sep_margin, full_depth * 3 / 4, full_depth / 2, min_depth * 2,
                        min_depth}) {
      const int32_t d = std::clamp(FPUTIL.alignDown(raw, grid), min_depth, full_depth);
      if (d >= min_depth && std::find(depths.begin(), depths.end(), d) == depths.end())
        depths.push_back(d);
    }
    std::sort(depths.begin(), depths.end(), std::greater<int32_t>());

    const PlanarCoord pad_edge = ioInnerBoundaryPoint(task.side, task.instance->get_bounding_rect(), snapped_t);
    for (const int32_t overlap_n : depths) {
      const int32_t low_min = margin_min, low_max = margin_max - overlap_n;
      if (low_min > low_max)
        continue;
      std::vector<int32_t> lows;
      auto push_low = [&](int32_t raw) {
        const int32_t snapped = std::clamp(FPUTIL.alignDown(raw, grid), low_min, low_max);
        if (snapped % grid == 0 && std::find(lows.begin(), lows.end(), snapped) == lows.end())
          lows.push_back(snapped);
      };
      // Prefer stepping up right before the foreign ring bar so the pin layer
      // spans the channel uniformly and the upper jumper stays minimal.
      push_low(forward ? low_max : low_min);
      push_low(forward ? low_max - pin_sep_margin : low_min + pin_sep_margin);
      push_low(forward ? low_max - (low_max - low_min) / 4 : low_min + (low_max - low_min) / 4);
      push_low(std::midpoint(low_min, low_max));
      push_low(forward ? low_min + upper_clear : low_max - upper_clear);
      for (int32_t edge : {io_axis, normal_x ? pad_edge.get_x() : pad_edge.get_y()})
        push_low(forward ? FPUTIL.alignUp(edge + std::max(cut_spacing, upper_clear), grid) : edge - std::max(cut_spacing, upper_clear) - overlap_n);
      push_low(forward ? low_min : low_max);

      for (int32_t step_low : lows) {
        const int32_t step_high = step_low + overlap_n;
        const PlanarCoord pin_end
            = normal_x ? PlanarCoord(forward ? step_high : step_low, snapped_t) : PlanarCoord(snapped_t, forward ? step_high : step_low);
        const PlanarCoord upper_start
            = normal_x ? PlanarCoord(forward ? step_low : step_high, snapped_t) : PlanarCoord(snapped_t, forward ? step_low : step_high);
        if (auto cand = try_landing(pin_end, upper_start, PlanarRect()))
          return cand;
      }
    }
    return std::nullopt;
  }

  IORingConnectContext& _ctx;
  Database& _db;
};

inline bool canConnectPGLayers(const Database& db, const Config& cfg, const RoutingLayer& first, const RoutingLayer& second, bool technology_rules)
{
  if (first.get_name() == second.get_name())
    return true;
  const std::string& bottom = first.get_order() < second.get_order() ? first.get_name() : second.get_name();
  const std::string& top = first.get_order() < second.get_order() ? second.get_name() : first.get_name();
  if (const auto [min_w, min_h] = FPI.getPGViaMinSize(bottom, top); min_w > 0 && min_h > 0)
    return true;
  if (technology_rules)
    return false;
  const auto& layer_idx = db.get_routing_layer_name_to_idx_map();
  const auto& layers = db.get_routing_layer_list();
  const int32_t lo = std::min(first.get_order(), second.get_order());
  const int32_t hi = std::max(first.get_order(), second.get_order());
  return std::any_of(cfg.pg_layer_pair_list.begin(), cfg.pg_layer_pair_list.end(), [&](const PGLayerPair& pair) {
    const auto ia = layer_idx.find(pair.get_first_layer_name());
    const auto ib = layer_idx.find(pair.get_second_layer_name());
    return ia != layer_idx.end() && ib != layer_idx.end() && std::min(layers[ia->second].get_order(), layers[ib->second].get_order()) <= lo
           && hi <= std::max(layers[ia->second].get_order(), layers[ib->second].get_order());
  });
}

constexpr int64_t kSplitCopperGainNum = 115;
constexpr int64_t kSplitCopperGainDen = 100;
constexpr int32_t kMaxWindowSplitDivisor = 16;
constexpr size_t kMaxSplitWidthCandidates = 12;

class IORingPlanner
{
 public:
  using AddViaCallback = std::function<bool(const std::string&, const PGSegment&)>;

  IORingPlanner(IORingConnectContext& ctx, AddViaCallback add_via)
      : _ctx(ctx),
        _add_via(std::move(add_via)),
        _db(FPDM.getDatabase()),
        _cfg(FPDM.getConfig()),
        _opts(_cfg.pg_io_core_connect),
        _prober(ctx, _db)
  {
  }

  void run(bool optional_only = false)
  {
    std::vector<size_t> port_order;
    port_order.reserve(_ctx.tasks.size());
    for (size_t i = 0; i < _ctx.tasks.size(); ++i) {
      if (!_ctx.tasks[i].outside_core && _ctx.tasks[i].optional_filler == optional_only)
        port_order.push_back(i);
    }
    std::sort(port_order.begin(), port_order.end(), [&](size_t a, size_t b) {
      const auto& ta = _ctx.tasks[a];
      const auto& tb = _ctx.tasks[b];
      const bool ax = ta.side == DieSide::kLeft || ta.side == DieSide::kRight;
      const bool bx = tb.side == DieSide::kLeft || tb.side == DieSide::kRight;
      const int32_t ca = ax ? ta.instance->get_bounding_rect().get_ll_y() : ta.instance->get_bounding_rect().get_ll_x();
      const int32_t cb = bx ? tb.instance->get_bounding_rect().get_ll_y() : tb.instance->get_bounding_rect().get_ll_x();
      return std::tuple{static_cast<int32_t>(ta.side), ca, ta.instance->get_name(), ta.port}
             < std::tuple{static_cast<int32_t>(tb.side), cb, tb.instance->get_name(), tb.port};
    });
    for (size_t idx : port_order)
      routePort(_ctx.tasks[idx]);
  }

 private:
  int32_t viaTransitionCount(const RoutingLayer& first, const RoutingLayer& second) const
  {
    if (first.get_name() == second.get_name())
      return 0;
    if (!canConnectPGLayers(_db, _cfg, first, second, _ctx.technology_rules))
      return -1;
    const std::string& bottom = first.get_order() < second.get_order() ? first.get_name() : second.get_name();
    const std::string& top = first.get_order() < second.get_order() ? second.get_name() : first.get_name();
    const auto cuts = FPI.getPGViaCutLayerNames(bottom, top);
    return !cuts.empty() ? static_cast<int32_t>(cuts.size()) : std::abs(first.get_order() - second.get_order());
  }

  std::vector<FacingRingTarget> collectFacingRings(const IOPortTask& task) const
  {
    std::vector<FacingRingTarget> result;
    const auto net_it = _ctx.ring_targets.find(task.net_idx);
    if (net_it == _ctx.ring_targets.end())
      return result;
    const bool normal_x = task.side == DieSide::kLeft || task.side == DieSide::kRight;
    for (const auto& group : _ctx.pg_model.get_ring_groups()) {
      for (const auto& bar : group.bars) {
        if (bar.net_idx != task.net_idx || !ringSideMatchesDieSide(bar.side, task.side) || (normal_x ? !bar.is_vertical() : !bar.is_horizontal()))
          continue;
        const auto layer_it = net_it->second.find(bar.layer_name);
        if (layer_it == net_it->second.end())
          continue;
        const IOStripeTarget* matched = nullptr;
        for (const auto& t : layer_it->second) {
          if ((t.segment.get_ring_group_idx() < 0 || t.segment.get_ring_group_idx() == group.group_idx) && wireRect(t.segment) == bar.rect) {
            matched = &t;
            break;
          }
        }
        if (matched == nullptr)
          continue;
        int32_t best_gap = INT32_MAX;
        for (const auto& [pin_layer_name, pins] : task.rails) {
          for (const auto& pin : pins) {
            const int32_t p_lo = normal_x ? pin.get_ll_y() : pin.get_ll_x();
            const int32_t p_hi = normal_x ? pin.get_ur_y() : pin.get_ur_x();
            const int32_t b_lo = normal_x ? bar.rect.get_ll_y() : bar.rect.get_ll_x();
            const int32_t b_hi = normal_x ? bar.rect.get_ur_y() : bar.rect.get_ur_x();
            if (std::max(p_lo, b_lo) >= std::min(p_hi, b_hi))
              continue;
            const int32_t gap = normalGapToBox(task.side, pin, bar.rect);
            if (gap >= 0)
              best_gap = std::min(best_gap, gap);
          }
        }
        if (best_gap < INT32_MAX)
          result.push_back({&group, &bar, *matched, bar.is_horizontal() ? group.horiz_spacing : group.vert_spacing, best_gap});
      }
    }
    return result;
  }

  std::vector<RingRouteChoice> buildChoices(const IOPortTask& task, const std::vector<FacingRingTarget>& facing_rings) const
  {
    const bool normal_x = task.side == DieSide::kLeft || task.side == DieSide::kRight;
    const Direction desired_dir = normal_x ? Direction::kHorizontal : Direction::kVertical;
    std::vector<RingRouteChoice> choices;
    for (const auto& rt : facing_rings) {
      const RoutingLayer* target_layer = _prober.findLayer(rt.bar->layer_name);
      if (target_layer == nullptr)
        continue;
      const RoutingLayer* h_rl = _prober.findLayer(rt.group->horiz_layer);
      const RoutingLayer* v_rl = _prober.findLayer(rt.group->vert_layer);
      const int32_t min_ring_order = std::min(h_rl != nullptr ? h_rl->get_order() : target_layer->get_order(),
                                              v_rl != nullptr ? v_rl->get_order() : target_layer->get_order());
      for (const auto& [pin_layer_name, pins] : task.rails) {
        if (pins.empty())
          continue;
        const RoutingLayer* pin_layer = _prober.findLayer(pin_layer_name);
        if (pin_layer == nullptr)
          continue;
        const int32_t tier = pin_layer->get_order() >= min_ring_order ? 0 : 10;
        const int32_t direct_jump = viaTransitionCount(*pin_layer, *target_layer);
        if (direct_jump >= 0) {
          const bool same_layer = pin_layer->get_name() == target_layer->get_name();
          const bool pref = pin_layer->get_prefer_direction() == desired_dir;
          const int32_t base_rank = same_layer ? 0 : (pref && direct_jump == 1) ? 1 : pref ? 2 : 5;
          choices.push_back({tier + base_rank, rt.normal_gap, direct_jump, pref ? 0 : 1, -pin_layer->get_order(), -pin_layer->get_order(),
                             rt.group->group_idx, rt.bar->ring_idx, rt.target.database_index, RingStepMode::kNone, &rt, pin_layer, pin_layer, target_layer});
        }
        for (const auto& upper_layer : _db.get_routing_layer_list()) {
          if (upper_layer.get_order() <= pin_layer->get_order())
            continue;
          const int32_t up_jump = viaTransitionCount(*pin_layer, upper_layer);
          const int32_t land_jump = viaTransitionCount(upper_layer, *target_layer);
          if (up_jump <= 0 || land_jump < 0)
            continue;
          const bool pref = upper_layer.get_prefer_direction() == desired_dir;
          const bool same_upper_target = upper_layer.get_name() == target_layer->get_name();
          if (!pref && !same_upper_target)
            continue;
          // Prefer margin step-up (exiting IO pad on pin_layer across the channel,
          // with a short upper-layer jumper strictly over the foreign ring bar), falling back to on-pin step-up.
          choices.push_back({tier + 3, rt.normal_gap, up_jump + land_jump, pref ? 0 : 1, -pin_layer->get_order(), -upper_layer.get_order(),
                             rt.group->group_idx, rt.bar->ring_idx, rt.target.database_index, RingStepMode::kMargin, &rt, pin_layer, &upper_layer,
                             target_layer});
          choices.push_back({tier + 4, rt.normal_gap, up_jump + land_jump, pref ? 0 : 1, -pin_layer->get_order(), -upper_layer.get_order(),
                             rt.group->group_idx, rt.bar->ring_idx, rt.target.database_index, RingStepMode::kOnPin, &rt, pin_layer, &upper_layer,
                             target_layer});
        }
      }
    }
    std::sort(choices.begin(), choices.end(), [](const RingRouteChoice& a, const RingRouteChoice& b) { return a.sortKey() < b.sortKey(); });
    return choices;
  }

  PGIntervals computeLegalWindows(const IOPortTask& task, const RingRouteChoice& choice, const InstancePinShape& pin, int32_t width, int32_t s_drc) const
  {
    const bool normal_x = task.side == DieSide::kLeft || task.side == DieSide::kRight;
    const bool forward = task.side == DieSide::kLeft || task.side == DieSide::kBottom;
    const PlanarRect target_box = choice.ring_target->bar->rect;
    const int32_t low = std::max(normal_x ? pin.get_ll_y() : pin.get_ll_x(), normal_x ? target_box.get_ll_y() : target_box.get_ll_x());
    const int32_t high = std::min(normal_x ? pin.get_ur_y() : pin.get_ur_x(), normal_x ? target_box.get_ur_y() : target_box.get_ur_x());
    if (low >= high)
      return {};
    const auto& pin_layer = *choice.pin_layer;
    const auto& route_layer = *choice.route_layer;
    const auto& target_layer = *choice.target_layer;
    const bool cross_target = route_layer.get_name() != target_layer.get_name();
    const int32_t pin_n_lo = normal_x ? pin.get_ll_x() : pin.get_ll_y();
    const int32_t pin_n_hi = normal_x ? pin.get_ur_x() : pin.get_ur_y();
    const int32_t bar_n_lo = normal_x ? target_box.get_ll_x() : target_box.get_ll_y();
    const int32_t bar_n_hi = normal_x ? target_box.get_ur_x() : target_box.get_ur_y();
    auto make_band = [&](int32_t n_lo, int32_t n_hi) {
      return normal_x ? PlanarRect(n_lo, low, n_hi, high) : PlanarRect(low, n_lo, high, n_hi);
    };

    PGIntervals blocked;
    auto add_blocked = [&](const PlanarRect& obs, int32_t margin) {
      const int32_t b_lo = std::max(low, (normal_x ? obs.get_ll_y() : obs.get_ll_x()) - margin);
      const int32_t b_hi = std::min(high, (normal_x ? obs.get_ur_y() : obs.get_ur_x()) + margin);
      if (b_lo < b_hi)
        blocked.emplace_back(b_lo, b_hi);
    };

    const int32_t full_n_lo = forward ? pin_n_hi : bar_n_lo;
    const int32_t full_n_hi = forward ? bar_n_hi : pin_n_lo;
    const int32_t route_sep = std::max(
        {_ctx.grid, route_layer.get_io_spacing(), FPI.getRoutingLayerSpacing(route_layer.get_name(), width, std::max(1, full_n_hi - full_n_lo)),
         _ctx.configured_bridge_spacing});

    int32_t check_n_lo = full_n_lo, check_n_hi = full_n_hi;
    if (choice.step_mode == RingStepMode::kMargin) {
      for (const auto& group : _ctx.pg_model.get_ring_groups()) {
        for (const auto& bar : group.bars) {
          if (bar.layer_name != pin_layer.get_name() || bar.net_idx == task.net_idx || (normal_x ? !bar.is_vertical() : !bar.is_horizontal()))
            continue;
          const int32_t bn_lo = normal_x ? bar.rect.get_ll_x() : bar.rect.get_ll_y();
          const int32_t bn_hi = normal_x ? bar.rect.get_ur_x() : bar.rect.get_ur_y();
          if (forward && bn_lo >= pin_n_hi && bn_lo < bar_n_lo)
            check_n_lo = std::max(check_n_lo, bn_lo);
          else if (!forward && bn_hi <= pin_n_lo && bn_hi > bar_n_hi)
            check_n_hi = std::min(check_n_hi, bn_hi);
        }
      }
    }
    if (check_n_lo < check_n_hi) {
      const PlanarRect band = make_band(check_n_lo, check_n_hi);
      _ctx.geometry.visitNearby(route_layer.get_name(), band, route_sep, [&](const PGGeometryIndex::Obstacle& obs) {
        const int32_t req = std::max(route_sep, obs.required_spacing);
        if (obs.net != task.net_idx && rectsConflictWithSpacing(band, obs.rect, req))
          add_blocked(obs.rect, req);
        return true;
      });
      _ctx.io_paths.visitNearby(route_layer.get_name(), band, route_sep, [&](const PGGeometryIndex::Obstacle& obs) {
        if (rectsConflictWithSpacing(band, obs.rect, route_sep))
          add_blocked(obs.rect, route_sep);
        return true;
      });
    }

    if (cross_target) {
      const int32_t via_keepout
          = std::max({s_drc, route_sep, route_layer.get_spacing(), target_layer.get_spacing(), route_layer.get_prefer_track_pitch(),
                      target_layer.get_prefer_track_pitch()});
      if (full_n_lo < full_n_hi) {
        const PlanarRect route_via_band = make_band(full_n_lo, full_n_hi);
        _ctx.existing_vias.visitNearby(route_layer.get_name(), route_via_band, via_keepout, [&](const PGGeometryIndex::Obstacle& obs) {
          if (rectsConflictWithSpacing(route_via_band, obs.rect, via_keepout))
            add_blocked(obs.rect, via_keepout);
          return true;
        });
      }
      const PlanarRect target_band = make_band(bar_n_lo, bar_n_hi);
      _ctx.existing_vias.visitNearby(target_layer.get_name(), target_band, via_keepout, [&](const PGGeometryIndex::Obstacle& obs) {
        if (rectsConflictWithSpacing(target_band, obs.rect, via_keepout))
          add_blocked(obs.rect, via_keepout);
        return true;
      });
    }

    if (blocked.empty())
      return {{low, high}};
    mergePGIntervals(blocked);
    PGIntervals windows;
    int32_t cursor = low;
    for (auto [b_lo, b_hi] : blocked) {
      if (cursor < b_lo)
        windows.emplace_back(cursor, b_lo);
      cursor = std::max(cursor, b_hi);
    }
    if (cursor < high)
      windows.emplace_back(cursor, high);
    return windows;
  }

  IORingCandidatePlan evaluateWidthPlan(const IOPortTask& task, const RingRouteChoice& choice, const InstancePinShape& pin, const PGIntervals& windows,
                                        int32_t width, int32_t target_spacing, int32_t quota_limit, const LocalPlanOccupancy& base_occ) const
  {
    IORingCandidatePlan plan;
    plan.choice = &choice;
    plan.finger_width = width;
    LocalPlanOccupancy occ = base_occ;
    const std::optional<PlanarRect> shared_contact
        = (choice.route_layer->get_name() == choice.target_layer->get_name()) ? std::optional<PlanarRect>(segmentRect(choice.ring_target->target.segment)) : std::nullopt;
    const int32_t grid = _ctx.grid;
    const int32_t fine_step
        = std::max(grid, FPUTIL.alignUp(std::max({grid, choice.pin_layer->get_spacing(), choice.route_layer->get_spacing()}) / 2, grid));

    for (const auto& [w_lo, w_hi] : windows) {
      const int32_t remaining = quota_limit == INT32_MAX ? INT32_MAX : std::max(0, quota_limit - static_cast<int32_t>(plan.fingers.size()));
      if (remaining <= 0)
        break;
      const int32_t first = FPUTIL.alignUp(w_lo + width / 2, grid), last = FPUTIL.alignDown(w_hi - width / 2, grid);
      if (first > last)
        continue;
      const int32_t max_n = std::min(remaining, std::max(1, (w_hi - w_lo + target_spacing) / std::max(1, width + target_spacing)));
      std::vector<IORingFingerProposal> best_win;
      for (int32_t n = max_n; n >= 1; --n) {
        LocalPlanOccupancy trial_occ = occ;
        std::vector<IORingFingerProposal> trial;
        trial.reserve(static_cast<size_t>(n));
        const int32_t slot_slack = n == 1 ? (last - first) / 2 : std::max(0, ((last - first) / (n - 1) - (width + target_spacing)) / 2);
        for (int32_t i = 0; i < n; ++i) {
          const int32_t ideal = n == 1 ? snapNearestGrid(std::midpoint(int64_t(first), int64_t(last)), grid)
                                       : snapNearestGrid(int64_t(first) + (int64_t(i) * (int64_t(last) - int64_t(first))) / (n - 1), grid);
          auto accepted = _prober.probeFinger(task, choice, pin, width, ideal, target_spacing, trial_occ);
          for (int32_t delta = fine_step; !accepted && delta <= slot_slack; delta += fine_step) {
            for (int32_t cand_t : {ideal - delta, ideal + delta}) {
              if (cand_t >= first && cand_t <= last && (accepted = _prober.probeFinger(task, choice, pin, width, cand_t, target_spacing, trial_occ)))
                break;
            }
          }
          if (accepted) {
            addProposalToOccupancy(trial_occ, *accepted, shared_contact);
            trial.push_back(std::move(*accepted));
          }
        }
        if (trial.size() > best_win.size())
          best_win = std::move(trial);
        if (static_cast<int32_t>(best_win.size()) == n)
          break;
      }
      if (best_win.empty()) {
        LocalPlanOccupancy trial_occ = occ;
        const int32_t accept_step = FPUTIL.alignUp(width + target_spacing, grid);
        for (int64_t t = first; t <= last && static_cast<int32_t>(best_win.size()) < remaining;) {
          if (auto accepted = _prober.probeFinger(task, choice, pin, width, static_cast<int32_t>(t), target_spacing, trial_occ)) {
            const int32_t placed_t = accepted->tangent;
            addProposalToOccupancy(trial_occ, *accepted, shared_contact);
            best_win.push_back(std::move(*accepted));
            t = int64_t(placed_t) + accept_step;
          } else {
            t += fine_step;
          }
        }
      }
      for (auto& f : best_win) {
        addProposalToOccupancy(occ, f, shared_contact);
        plan.fingers.push_back(std::move(f));
      }
    }
    plan.finalizeMetrics();
    return plan;
  }

  IORingCandidatePlan planForChoice(const IOPortTask& task, const RingRouteChoice& choice, int32_t quota_limit, int32_t min_needed) const
  {
    IORingCandidatePlan combined;
    combined.choice = &choice;
    const bool normal_x = task.side == DieSide::kLeft || task.side == DieSide::kRight;
    const auto& pin_layer = *choice.pin_layer;
    const auto& route_layer = *choice.route_layer;
    const auto& target_layer = *choice.target_layer;
    const bool step_up = choice.step_mode != RingStepMode::kNone;
    const bool cross_target = route_layer.get_name() != target_layer.get_name();
    const PlanarRect target_box = choice.ring_target->bar->rect;
    const int32_t grid = _ctx.grid;

    int32_t min_w = std::max(pin_layer.get_min_width(), route_layer.get_min_width());
    if (step_up) {
      if (const auto [vw, vh] = FPI.getPGViaMinSize(pin_layer.get_name(), route_layer.get_name()); vw > 0 && vh > 0)
        min_w = std::max(min_w, std::min(vw, vh));
    }
    if (cross_target) {
      if (const auto [vw, vh] = FPI.getPGViaMinSize(route_layer.get_name(), target_layer.get_name()); vw > 0 && vh > 0)
        min_w = std::max(min_w, std::min(vw, vh));
    }
    min_w = FPUTIL.alignUp(min_w, 2 * grid);
    const std::optional<PlanarRect> shared_contact
        = !cross_target ? std::optional<PlanarRect>(segmentRect(choice.ring_target->target.segment)) : std::nullopt;
    const auto& pins = task.rails.at(pin_layer.get_name());
    struct PinEvalSpec
    {
      const InstancePinShape* pin = nullptr;
      int32_t span = 0;
      int32_t width_cap = 0;
      int32_t s_drc = 0;
      int32_t s_pref = 0;
      PGIntervals windows;
    };
    std::vector<PinEvalSpec> specs;
    specs.reserve(pins.size());
    for (const auto& pin : pins) {
      const int32_t low = std::max(normal_x ? pin.get_ll_y() : pin.get_ll_x(), normal_x ? target_box.get_ll_y() : target_box.get_ll_x());
      const int32_t high = std::min(normal_x ? pin.get_ur_y() : pin.get_ur_x(), normal_x ? target_box.get_ur_y() : target_box.get_ur_x());
      const int32_t span = high - low;
      if (span < min_w)
        continue;
      int32_t width_cap = std::min(choice.ring_target->bar->width, span);
      if (pin_layer.get_max_width() > 0)
        width_cap = std::min(width_cap, pin_layer.get_max_width());
      if (route_layer.get_max_width() > 0)
        width_cap = std::min(width_cap, route_layer.get_max_width());
      width_cap = FPUTIL.alignDown(width_cap, 2 * grid);
      if (width_cap < min_w)
        continue;
      const int32_t channel_gap = normalGapToBox(task.side, pin, target_box);
      const int32_t est_len = std::max(width_cap, channel_gap + choice.ring_target->bar->width + (normal_x ? pin.get_width() : pin.get_height()));
      const PlanarCoord p0(0, 0), p1(est_len, 0);
      int32_t s_drc = std::max(ioAccessSeparation(pin_layer, width_cap, p0, p1, grid, _ctx.configured_bridge_spacing, (!step_up && !cross_target) ? channel_gap : 0),
                               ioAccessSeparation(route_layer, width_cap, p0, p1, grid, _ctx.configured_bridge_spacing));
      if (step_up || cross_target) {
        s_drc = std::max({s_drc, pin_layer.get_spacing(), route_layer.get_spacing(), target_layer.get_spacing(), route_layer.get_prefer_track_pitch(),
                          target_layer.get_prefer_track_pitch()});
        if (step_up) {
          for (const auto& cl : FPI.getPGViaCutLayerNames(pin_layer.get_name(), route_layer.get_name()))
            s_drc = std::max(s_drc, FPI.getCutLayerSpacing(cl, true));
        }
        if (cross_target) {
          for (const auto& cl : FPI.getPGViaCutLayerNames(route_layer.get_name(), target_layer.get_name()))
            s_drc = std::max(s_drc, FPI.getCutLayerSpacing(cl, true));
        }
      }
      s_drc = FPUTIL.alignUp(std::max(grid, s_drc), grid);
      const int32_t ring_sp = choice.ring_target->ring_spacing > 0 ? choice.ring_target->ring_spacing : (width_cap / 4);
      const int32_t s_pref = FPUTIL.alignUp(std::max(s_drc, std::min(ring_sp, width_cap / 4)), grid);
      PGIntervals windows = computeLegalWindows(task, choice, pin, width_cap, s_drc);
      if (!windows.empty())
        specs.push_back({&pin, span, width_cap, s_drc, s_pref, std::move(windows)});
    }
    if (specs.empty())
      return combined;

    // Pre-compute combined full-width baseline across all disjoint pin rectangles so multi-rect ports do not split needlessly.
    int32_t combined_full_count = 0;
    if (specs.size() > 1) {
      LocalPlanOccupancy base_occ;
      for (const auto& sp : specs) {
        const int32_t q = quota_limit == INT32_MAX ? INT32_MAX : std::max(0, quota_limit - combined_full_count);
        if (q <= 0)
          break;
        auto fp = evaluateWidthPlan(task, choice, *sp.pin, sp.windows, sp.width_cap, sp.s_drc, q, base_occ);
        for (const auto& f : fp.fingers)
          addProposalToOccupancy(base_occ, f, shared_contact);
        combined_full_count += static_cast<int32_t>(fp.fingers.size());
      }
    }

    LocalPlanOccupancy shared_occ;
    for (const auto& sp : specs) {
      const int32_t pin_quota = quota_limit == INT32_MAX ? INT32_MAX : std::max(0, quota_limit - static_cast<int32_t>(combined.fingers.size()));
      if (pin_quota <= 0)
        break;
      const auto& pin = *sp.pin;
      const int32_t span = sp.span, width_cap = sp.width_cap, s_drc = sp.s_drc, s_pref = sp.s_pref;
      const auto& windows = sp.windows;

      IORingCandidatePlan full_plan = evaluateWidthPlan(task, choice, pin, windows, width_cap, s_drc, pin_quota, shared_occ);
      IORingCandidatePlan pin_best = full_plan;
      const int32_t rem_needed = specs.size() > 1 ? std::max(1, min_needed - std::max(combined_full_count, static_cast<int32_t>(combined.fingers.size()))
                                                                    + static_cast<int32_t>(full_plan.fingers.size()))
                                                  : std::max(1, min_needed - static_cast<int32_t>(combined.fingers.size()));

      const bool need_relaxed_split
          = (specs.size() > 1 ? combined_full_count : static_cast<int32_t>(full_plan.fingers.size())) < min_needed
            && static_cast<int32_t>(full_plan.fingers.size()) < rem_needed;
      const int32_t split_spacing = need_relaxed_split ? s_drc : s_pref;
      std::vector<int32_t> split_widths;
      auto add_split_w = [&](int32_t w) {
        w = FPUTIL.alignDown(w, 2 * grid);
        if (w >= min_w && w < width_cap && std::find(split_widths.begin(), split_widths.end(), w) == split_widths.end())
          split_widths.push_back(w);
      };
      const int32_t n_full = std::max(1, static_cast<int32_t>(full_plan.fingers.size()));
      add_split_w((span - int64_t(n_full) * split_spacing) / (n_full + 1));
      for (const auto& [w_lo, w_hi] : windows) {
        const int32_t len = w_hi - w_lo;
        if (len < min_w)
          continue;
        add_split_w(len);
        for (int32_t k = 2; k <= kMaxWindowSplitDivisor; ++k) {
          const int64_t num = int64_t(len) - int64_t(k - 1) * split_spacing;
          if (num < int64_t(k) * min_w)
            break;
          add_split_w(static_cast<int32_t>(num / k));
        }
      }
      auto upper_bound = [&](int32_t w) -> std::pair<int64_t, int64_t> {
        int64_t cnt = 0;
        for (const auto& [w_lo, w_hi] : windows) {
          if (w_hi - w_lo >= w)
            cnt += (int64_t(w_hi - w_lo) + split_spacing) / std::max<int64_t>(1, int64_t(w) + split_spacing);
        }
        if (pin_quota < INT32_MAX)
          cnt = std::min<int64_t>(cnt, pin_quota);
        return {cnt, cnt * w};
      };
      if (split_widths.size() > kMaxSplitWidthCandidates) {
        std::sort(split_widths.begin(), split_widths.end(), [&](int32_t a, int32_t b) {
          const auto [ca, wa] = upper_bound(a);
          const auto [cb, wb] = upper_bound(b);
          return need_relaxed_split ? (std::tuple{std::min<int64_t>(ca, rem_needed), wa, a} > std::tuple{std::min<int64_t>(cb, rem_needed), wb, b})
                                    : (std::tuple{wa, a} > std::tuple{wb, b});
        });
        split_widths.resize(kMaxSplitWidthCandidates);
      }

      for (const int32_t sw : split_widths) {
        const auto [ub_cnt, ub_copper] = upper_bound(sw);
        if (!need_relaxed_split
            && (ub_cnt <= static_cast<int64_t>(full_plan.fingers.size())
                || kSplitCopperGainDen * ub_copper < kSplitCopperGainNum * full_plan.total_access_width || ub_copper < pin_best.total_access_width))
          continue;
        IORingCandidatePlan cand = evaluateWidthPlan(task, choice, pin, windows, sw, split_spacing, pin_quota, shared_occ);
        if (cand.empty())
          continue;
        const bool qualifies
            = need_relaxed_split
              || (cand.fingers.size() > full_plan.fingers.size()
                  && kSplitCopperGainDen * cand.total_access_width >= kSplitCopperGainNum * full_plan.total_access_width);
        if (qualifies && isBetterRingPlan(cand, pin_best, rem_needed))
          pin_best = std::move(cand);
      }

      for (auto& f : pin_best.fingers) {
        addProposalToOccupancy(shared_occ, f, shared_contact);
        combined.fingers.push_back(std::move(f));
      }
    }
    combined.finalizeMetrics();
    return combined;
  }

  bool commitRingPlan(IOPortTask& task, const IORingCandidatePlan& plan)
  {
    if (plan.empty())
      return false;
    const std::string& net_name = task.instance->get_io_cell_net_name();
    std::vector<PGSegment> all_vias;
    for (const auto& f : plan.fingers)
      all_vias.insert(all_vias.end(), f.vias.begin(), f.vias.end());
    if (!commitIOViaBatch(_db, _ctx.pg_model, net_name, task.net_idx, all_vias, _ctx.technology_rules, _ctx.geometry, _ctx.cut_geometry, _ctx.io_paths,
                          _ctx.existing_vias, [&](const PGSegment& via_spec) { return _add_via(net_name, via_spec); }))
      return false;

    auto& segments = _db.get_pg_segment_list();
    int32_t total_step_cuts = 0, total_target_cuts = 0;
    for (const auto& finger : plan.fingers) {
      for (const auto& wire_spec : finger.wires) {
        segments.push_back(wire_spec);
        addPGSegmentGeometry(_ctx.geometry, _db, segments.back(), _ctx.technology_rules);
        _ctx.io_paths.add(wire_spec.get_layer_name(), wireRect(wire_spec), -1);
      }
      auto& stats = task.layers[finger.pin_layer];
      ++stats.candidates;
      task.access_points[finger.pin_layer].push_back({finger.tangent, finger.pin_width, finger.separation});
      ++task.contacts;
      ++task.routes_per_stripe[finger.target_database_index];
      stats.stripes.insert(finger.target_database_index);
      ++stats.bridge;
      ++_ctx.route_stats.bridge_connections;
      if (finger.has_via)
        ++_ctx.route_stats.cross_layer_connections;
      total_step_cuts += finger.step_via_cuts;
      total_target_cuts += finger.target_via_cuts;

      _ctx.contact_details.push_back(FPUTIL.getString(
          task.instance->get_name(), "/", task.instance->get_io_cell_pin_name(), " PORT ", task.port, " net=", net_name, " mode=", finger.mode_name,
          " pin_layer=", finger.pin_layer, " route_layer=", finger.route_layer, " target_layer=", finger.target_layer,
          " lateral_layer=NA stripe_id=", finger.target_database_index, " width=", finger.route_width, " segments=", finger.wires.size(),
          " spacing=", finger.separation, " start=(", finger.start.get_x(), ",", finger.start.get_y(), ") end=(", finger.end.get_x(), ",", finger.end.get_y(),
          ") io_inner=(", finger.io_inner.get_x(), ",", finger.io_inner.get_y(), ") stripe_inner=(", finger.end.get_x(), ",", finger.end.get_y(), ")",
          " pin_box=", finger.pin_contact_box.get_ll_x(), ",", finger.pin_contact_box.get_ll_y(), ",", finger.pin_contact_box.get_ur_x(), ",",
          finger.pin_contact_box.get_ur_y(), " stripe_box=", finger.stripe_contact_box.get_ll_x(), ",", finger.stripe_contact_box.get_ll_y(), ",",
          finger.stripe_contact_box.get_ur_x(), ",", finger.stripe_contact_box.get_ur_y()));
    }

    _ctx.ring_summaries.push_back({task.instance->get_name() + "/" + task.instance->get_io_cell_pin_name() + " PORT " + std::to_string(task.port),
                                   plan.choice->ring_target->group->name, plan.choice->target_layer->get_name(), plan.choice->pin_layer->get_name(),
                                   plan.choice->route_layer->get_name(), plan.fingers.front().mode_name, static_cast<int32_t>(plan.fingers.size()),
                                   plan.finger_width, static_cast<int32_t>(plan.total_access_width), plan.min_sibling_gap, total_step_cuts, total_target_cuts,
                                   ""});
    return true;
  }

  bool allRequiredLayersCovered(const IOPortTask& task) const
  {
    if (!_opts.require_each_pin_layer)
      return true;
    for (const auto& [ln, rails] : task.rails) {
      if (rails.empty())
        continue;
      const auto it = task.layers.find(ln);
      if (it == task.layers.end() || it->second.count() == 0)
        return false;
    }
    return true;
  }

  int32_t choiceQuota(const IOPortTask& task, const RingRouteChoice& choice, bool layer_missing) const
  {
    int32_t other_missing = 0;
    if (_opts.require_each_pin_layer) {
      for (const auto& [ln, rails] : task.rails) {
        if (!rails.empty() && ln != choice.pin_layer->get_name()) {
          const auto it = task.layers.find(ln);
          if (it == task.layers.end() || it->second.count() == 0)
            ++other_missing;
        }
      }
    }
    int32_t limit = INT32_MAX;
    if (_opts.max_contacts_per_port > 0) {
      const int32_t rem = std::max(0, _opts.max_contacts_per_port - task.contacts);
      const int32_t budget = layer_missing ? std::max(1, rem - other_missing) : std::max(0, rem - other_missing);
      limit = std::min(limit, std::min(rem, budget));
    }
    if (_opts.max_routes_per_stripe > 0) {
      const auto it = task.routes_per_stripe.find(choice.target_db_idx);
      const int32_t used = it == task.routes_per_stripe.end() ? 0 : it->second;
      const int32_t rem = std::max(0, _opts.max_routes_per_stripe - used);
      const int32_t budget = layer_missing ? std::max(1, rem - other_missing) : std::max(0, rem - other_missing);
      limit = std::min(limit, std::min(rem, budget));
    }
    return limit;
  }

  void routePort(IOPortTask& task)
  {
    const auto facing_rings = collectFacingRings(task);
    if (facing_rings.empty())
      return;
    const auto choices = buildChoices(task, facing_rings);
    bool committed_any = false;
    size_t idx = 0;
    while (idx < choices.size()) {
      const int32_t port_rem = _opts.max_contacts_per_port > 0 ? std::max(0, _opts.max_contacts_per_port - task.contacts) : INT32_MAX;
      if (port_rem == 0 || (committed_any && task.contacts >= _opts.min_contacts_per_port && allRequiredLayersCovered(task)))
        break;

      const int32_t rank = choices[idx].strategy_rank;
      if (!_opts.require_each_pin_layer && !committed_any) {
        size_t end_idx = idx;
        while (end_idx < choices.size() && choices[end_idx].strategy_rank == rank)
          ++end_idx;
        IORingCandidatePlan best_in_rank;
        const int32_t min_needed = std::max(1, _opts.min_contacts_per_port - task.contacts);
        for (size_t k = idx; k < end_idx; ++k) {
          const int32_t quota = choiceQuota(task, choices[k], false);
          if (quota <= 0)
            continue;
          IORingCandidatePlan cand = planForChoice(task, choices[k], quota, min_needed);
          if (isBetterRingPlan(cand, best_in_rank, min_needed))
            best_in_rank = std::move(cand);
        }
        if (!best_in_rank.empty() && commitRingPlan(task, best_in_rank))
          committed_any = true;
        idx = end_idx;
        continue;
      }

      const auto& choice = choices[idx++];
      const auto layer_it = task.layers.find(choice.pin_layer->get_name());
      const bool layer_missing = _opts.require_each_pin_layer && (layer_it == task.layers.end() || layer_it->second.count() == 0);
      const bool contacts_missing = task.contacts < _opts.min_contacts_per_port;
      if (committed_any && !layer_missing && !contacts_missing)
        continue;
      const int32_t quota = choiceQuota(task, choice, layer_missing);
      if (quota <= 0)
        continue;
      const int32_t min_needed = std::max(1, _opts.min_contacts_per_port - task.contacts);
      IORingCandidatePlan plan = planForChoice(task, choice, quota, min_needed);
      if (!plan.empty() && commitRingPlan(task, plan))
        committed_any = true;
    }

    if (!committed_any) {
      _ctx.ring_summaries.push_back({task.instance->get_name() + "/" + task.instance->get_io_cell_pin_name() + " PORT " + std::to_string(task.port),
                                     facing_rings.front().group->name, "", "", "", "", 0, 0, 0, 0, 0, 0, "NO_LEGAL_RING_FINGER"});
    }
  }

  IORingConnectContext& _ctx;
  AddViaCallback _add_via;
  Database& _db;
  const Config& _cfg;
  const PGIOCoreConnectConfig& _opts;
  IORingFingerProber _prober;
};

}  // namespace

void PDNGenerator::buildIOCoreConnect(PGModel& pg_model)
{
  Monitor monitor;
  auto& database = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  if (!config.pg_io_core_connect.enabled || database.get_pg_segment_list().empty()) {
    return;
  }

  FPLOG.info(Loc::current(), "Starting dedicated IO core PG connection...");
  FPI.adjustPGLineSegmentListByViaEnclosure();
  const int32_t grid = std::max(1, database.get_manufacture_grid());
  const int32_t configured_bridge_spacing
      = config.pg_io_core_connect.bridge_min_spacing_micron > 0.0
            ? static_cast<int32_t>(std::ceil(config.pg_io_core_connect.bridge_min_spacing_micron * static_cast<double>(database.get_micron_dbu())))
            : 0;
  const int32_t bin_size = std::max(1, 64 * database.get_micron_dbu());
  PGGeometryIndex geometry(bin_size);
  PGCutGeometryIndex cut_geometry(database);
  PGGeometryIndex io_paths(bin_size);
  PGGeometryIndex existing_vias(bin_size);
  const auto bindings = pgPinBindings(database);
  const bool technology_rules = hasTechnologyViaRules();

  auto is_io_core_net = [&](const std::string& net_name) {
    return std::find(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end(), net_name) != config.pg_io_core_connect.nets.end();
  };
  for (auto& segment : database.get_pg_segment_list()) {
    addPGSegmentGeometry(geometry, database, segment, technology_rules);
    if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& shape : viaLayerShapes(segment, technology_rules))
        existing_vias.add(shape.get_layer_name(), shape, -1);
    }
  }

  const std::vector<bool> supplied = getSupplyReachability(pg_model, true);
  const bool has_core_rings = !pg_model.get_ring_groups().empty();
  const bool enable_ring_mode = has_core_rings && config.pg_io_core_connect.allow_bridge;
  std::map<int32_t, IOStripeMap> stripe_targets;
  std::map<int32_t, IOStripeMap> ring_targets;
  for (size_t index = 0; index < database.get_pg_segment_list().size(); ++index) {
    const auto& segment = database.get_pg_segment_list()[index];
    if (!supplied[index] || !is_io_core_net(segment.get_net_name())) {
      continue;
    }
    const auto net_it = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
    if (net_it == database.get_pg_net_name_to_idx_map().end()) {
      continue;
    }
    if (segment.get_type() == PGSegmentType::kStripe) {
      stripe_targets[net_it->second][segment.get_layer_name()].push_back({segment, index});
    } else if (enable_ring_mode && segment.get_type() == PGSegmentType::kRing) {
      ring_targets[net_it->second][segment.get_layer_name()].push_back({segment, index});
    }
  }

  const std::set<std::string> replaced_special_nets = replacedPGSpecialNetNames(database, config, &pg_model);
  std::vector<IOPortTask> tasks;
  std::vector<IOCoreFailure> failures;
  collectIOCorePortTasks(database, config, bindings, stripe_targets, geometry, cut_geometry, technology_rules, tasks, failures,
                         enable_ring_mode ? &ring_targets : nullptr, &replaced_special_nets);

  indexRetainedRoutingGeometry(geometry, database, replaced_special_nets);

  auto can_connect_layers = [&](const RoutingLayer& first, const RoutingLayer& second) {
    return canConnectPGLayers(database, config, first, second, technology_rules);
  };
  std::vector<std::string> contact_details;
  std::vector<IORingPortSummary> ring_summaries;
  IOCoreRouteStats route_stats;

  IORingConnectContext ring_ctx{pg_model, tasks, ring_targets, geometry, cut_geometry, io_paths, existing_vias, technology_rules, grid,
                                configured_bridge_spacing, route_stats, contact_details, ring_summaries};
  std::optional<IORingPlanner> ring_planner;
  if (enable_ring_mode) {
    ring_planner.emplace(ring_ctx, [&](const std::string& net_name, const PGSegment& via_spec) {
      return addViaSegment(pg_model, net_name, via_spec.get_bottom_layer_name(), via_spec.get_top_layer_name(), "", via_spec.get_start_x(),
                           via_spec.get_start_y(), via_spec.get_via_width(), via_spec.get_via_height(), false, nullptr, technology_rules, &cut_geometry);
    });
    // Route mandatory IO power pads to facing rings before any optional filler.
    ring_planner->run(/*optional_only=*/false);
  }

  enum class StepUp
  {
    kNone,
    kOnPin,
    kMargin
  };
  enum class RouteMode
  {
    kDirectExtension,
    kCrossLayerBridge,
    kStraightBridge,
    kStepUpExtension,
    kStepUpBridge,
    kPerimeterJog
  };
  const auto route_name = [](RouteMode mode) {
    switch (mode) {
      case RouteMode::kDirectExtension:
        return "direct_extension";
      case RouteMode::kCrossLayerBridge:
        return "cross_layer_bridge";
      case RouteMode::kStraightBridge:
        return "straight_bridge";
      case RouteMode::kStepUpExtension:
        return "step_up_extension";
      case RouteMode::kPerimeterJog:
        return "perimeter_jog";
      case RouteMode::kStepUpBridge:
        return "step_up_bridge";
    }
    return "straight_bridge";
  };

  auto stack_max_width = [&](const RoutingLayer& first, const RoutingLayer& second) { return pgStackMaxWidth(database, first, second); };

  auto access_separation = [&](const RoutingLayer& layer, int32_t width, const PlanarCoord& start, const PlanarCoord& end) {
    return ioAccessSeparation(layer, width, start, end, grid, configured_bridge_spacing);
  };
  auto port_satisfied = [&](const IOPortTask& task) {
    const auto& options = config.pg_io_core_connect;
    if (task.contacts < options.min_contacts_per_port)
      return false;
    if (options.require_each_pin_layer) {
      for (const auto& [name, shapes] : task.rails) {
        auto it = task.layers.find(name);
        if (it == task.layers.end() || it->second.count() == 0)
          return false;
      }
    }
    return true;
  };

  auto route_task_to_mesh = [&](IOPortTask& task) {
    if (task.targets == nullptr || (task.outside_core && (has_core_rings || !config.pg_io_core_connect.allow_bridge)))
      return;
    auto& instance = *task.instance;
    const auto& net_name = instance.get_io_cell_net_name();
    const int32_t net_idx = task.net_idx;
    const int32_t port = task.port;
    const DieSide side = task.side;
    const bool normal_x = side == DieSide::kLeft || side == DieSide::kRight;

    const auto& options = config.pg_io_core_connect;
    const int32_t layer_count = static_cast<int32_t>(task.rails.size());
    std::set<size_t> deferred_stripes;
    const std::set<size_t>* replay_stripes = nullptr;
    auto can_add = [&](const std::string& pin_layer_name, size_t stripe_id) {
      if (replay_stripes && !replay_stripes->contains(stripe_id))
        return false;
      if (options.max_routes_per_stripe > 0 && task.routes_per_stripe[stripe_id] >= options.max_routes_per_stripe)
        return false;
      if (options.max_contacts_per_port > 0 && task.contacts >= options.max_contacts_per_port)
        return false;
      // Until each layer has one stripe, every contact is on a distinct
      // layer. Port collection has already checked the contact limit.
      if (options.require_each_pin_layer && task.layers[pin_layer_name].count() > 0) {
        bool has_uncovered = false;
        if (!enable_ring_mode) {
          has_uncovered = task.contacts < layer_count;
        } else {
          for (const auto& [ln, r] : task.rails) {
            if (!r.empty() && task.layers[ln].count() == 0) {
              has_uncovered = true;
              break;
            }
          }
        }
        if (has_uncovered) {
          if (options.min_contacts_per_port > layer_count)
            deferred_stripes.insert(stripe_id);
          return false;
        }
      }
      return options.connect_all_legal_stripes || task.contacts < options.min_contacts_per_port
             || (options.require_each_pin_layer && task.layers[pin_layer_name].count() == 0);
    };

    const auto& die = database.get_die();
    auto check_wire = [&](const RoutingLayer& layer, int32_t width, const PlanarCoord& p1, const PlanarCoord& p2, int32_t separation,
                          const PlanarRect* shared_target, bool standalone_min_shape, auto& reject) -> std::optional<PGSegment> {
      if (width < layer.get_min_width() || (layer.get_max_width() > 0 && width > layer.get_max_width())) {
        reject("ILLEGAL_WIDTH");
        return std::nullopt;
      }
      if (width % (2 * grid) != 0) {
        reject("OFF_GRID_WIDTH");
        return std::nullopt;
      }
      if (p1 == p2) {
        reject("ALREADY_TOUCHING");
        return std::nullopt;
      }
      if (p1.get_x() % grid || p1.get_y() % grid || p2.get_x() % grid || p2.get_y() % grid) {
        reject("OFF_GRID_PATH");
        return std::nullopt;
      }
      auto line = makeIOLine(net_name, layer.get_name(), width, p1, p2);
      const PlanarRect box = wireRect(line);
      if (box.get_ll_x() < die.get_ll_x() || box.get_ll_y() < die.get_ll_y() || box.get_ur_x() > die.get_ur_x() || box.get_ur_y() > die.get_ur_y()) {
        reject("OUTSIDE_DIE");
        return std::nullopt;
      }
      const int32_t length = std::abs(p2.get_x() - p1.get_x()) + std::abs(p2.get_y() - p1.get_y());
      if (standalone_min_shape && length < layer.get_min_width()) {
        reject("MIN_AREA");
        return std::nullopt;
      }
      const int64_t area = int64_t(width) * (standalone_min_shape ? length : (length + width));
      if (area < layer.get_min_area()) {
        reject("MIN_AREA");
        return std::nullopt;
      }
      if (!geometry.clear(layer.get_name(), box, net_idx, separation)) {
        reject("FOREIGN_METAL_OR_OBS");
        return std::nullopt;
      }
      if (!io_paths.clear(layer.get_name(), box, -2, separation, shared_target)) {
        reject("BRIDGE_BLOCKED_SPACING");
        return std::nullopt;
      }
      return line;
    };

    auto fit_crossing_via = [&](const RoutingLayer& first_layer, const PlanarRect& first_rect, const RoutingLayer& second_layer,
                                const PlanarRect& second_rect, int32_t same_net_via_clearance, auto& reject) -> std::optional<PGSegment> {
      const bool first_lower = first_layer.get_order() < second_layer.get_order();
      const std::string& bottom_layer = first_lower ? first_layer.get_name() : second_layer.get_name();
      const std::string& top_layer = first_lower ? second_layer.get_name() : first_layer.get_name();
      const PlanarRect& bottom_rect = first_lower ? first_rect : second_rect;
      const PlanarRect& top_rect = first_lower ? second_rect : first_rect;
      const PlanarRect overlap = getOverlapRect(first_rect, second_rect);
      if (overlap.get_width() <= 0 || overlap.get_height() <= 0) {
        reject("CROSS_LAYER_VIA_INFEASIBLE");
        return std::nullopt;
      }

      int32_t via_x = FPUTIL.alignDown((overlap.get_ll_x() + overlap.get_ur_x()) / 2, grid);
      int32_t via_y = FPUTIL.alignDown((overlap.get_ll_y() + overlap.get_ur_y()) / 2, grid);
      int32_t via_w = overlap.get_width();
      int32_t via_h = overlap.get_height();
      const auto [min_w, min_h] = FPI.getPGViaMinSize(bottom_layer, top_layer);
      if (min_w > 0 && min_h > 0) {
        const auto landing = fitLayerCrossingVia(bottom_layer, bottom_rect, top_layer, top_rect, overlap, min_w, min_h, grid);
        if (!landing.has_value()) {
          reject("CROSS_LAYER_VIA_INFEASIBLE");
          return std::nullopt;
        }
        via_x = landing->x;
        via_y = landing->y;
        via_w = landing->width;
        via_h = landing->height;
      } else {
        via_w = FPUTIL.alignDown(via_w, 2 * grid);
        via_h = FPUTIL.alignDown(via_h, 2 * grid);
        if (via_w <= 0 || via_h <= 0) {
          reject("CROSS_LAYER_VIA_INFEASIBLE");
          return std::nullopt;
        }
      }
      PGSegment probe_via;
      probe_via.set_net_name(net_name);
      probe_via.set_type(PGSegmentType::kVia);
      probe_via.set_bottom_layer_name(bottom_layer);
      probe_via.set_top_layer_name(top_layer);
      probe_via.set_start_coord(via_x, via_y);
      probe_via.set_end_coord(via_x, via_y);
      probe_via.set_generated(true);
      if (!fitVia(probe_via, via_w, via_h)) {
        reject("CROSS_LAYER_VIA_INFEASIBLE");
        return std::nullopt;
      }
      auto contained = [](const PlanarRect& inner, const PlanarRect& outer) {
        return inner.get_ll_x() >= outer.get_ll_x() && inner.get_ll_y() >= outer.get_ll_y() && inner.get_ur_x() <= outer.get_ur_x()
               && inner.get_ur_y() <= outer.get_ur_y();
      };
      bool blocked = false;
      auto legal = [&]() {
        const auto metal = viaLayerShapes(probe_via, technology_rules);
        if (metal.empty())
          return false;
        for (const auto& shape : metal) {
          auto* via_layer = findRoutingLayer(shape.get_layer_name());
          if (via_layer == nullptr || (via_layer->get_max_width() > 0 && std::min(shape.get_width(), shape.get_height()) > via_layer->get_max_width())
              || (shape.get_layer_name() == bottom_layer && !contained(shape, bottom_rect))
              || (shape.get_layer_name() == top_layer && !contained(shape, top_rect)))
            return false;
          const int32_t via_spacing = std::max(0, FPI.getRoutingLayerSpacing(via_layer->get_name(), std::min(shape.get_width(), shape.get_height()),
                                                                             std::max(shape.get_width(), shape.get_height())));
          const int32_t via_keepout = std::max(via_spacing, same_net_via_clearance);
          if (!contained(shape, die) || !geometry.clear(shape.get_layer_name(), shape, net_idx, via_spacing)
              || !io_paths.clear(shape.get_layer_name(), shape, -2, via_keepout) || !existing_vias.clear(shape.get_layer_name(), shape, -2, via_keepout)) {
            blocked = true;
            return false;
          }
        }
        if (viaCutsClear(probe_via, cut_geometry, net_idx, technology_rules))
          return true;
        blocked = true;
        return false;
      };
      if (legal()
          || (min_w > 0 && min_h > 0 && retryCrossingVia(probe_via, bottom_rect, top_rect, overlap, min_w, min_h, grid, cut_geometry, net_idx, legal)))
        return probe_via;
      reject(blocked ? "CROSS_LAYER_VIA_BLOCKED" : "CROSS_LAYER_VIA_INFEASIBLE");
      return std::nullopt;
    };

    auto commit_vias = [&](const std::vector<PGSegment>& specs) {
      return commitIOViaBatch(database, pg_model, net_name, net_idx, specs, technology_rules, geometry, cut_geometry, io_paths, existing_vias,
                              [&](const PGSegment& spec) {
                                return addViaSegment(pg_model, net_name, spec.get_bottom_layer_name(), spec.get_top_layer_name(), "", spec.get_start_x(),
                                                     spec.get_start_y(), spec.get_via_width(), spec.get_via_height(), false, nullptr, technology_rules,
                                                     &cut_geometry);
                              });
    };
    auto commit_via = [&](const PGSegment& spec) { return commit_vias({spec}); };

    auto commit_wire = [&](PGSegment& line) {
      const PlanarRect box = wireRect(line);
      database.get_pg_segment_list().push_back(line);
      addPGSegmentGeometry(geometry, database, database.get_pg_segment_list().back(), technology_rules);
      io_paths.add(line.get_layer_name(), box, -1);
    };

    auto record_contact = [&](const std::string& pin_layer_name, const RoutingLayer& pin_layer, const std::string& route_layer_name,
                              const IOStripeTarget& target, int32_t pin_width, int32_t route_width, int32_t segments_count, int32_t separation,
                              const PlanarCoord& start, const PlanarCoord& io_inner, const PlanarCoord& end, const PlanarRect& pin_contact_box,
                              const PlanarRect& stripe_contact_box, RouteMode mode, bool has_via) {
      auto& stats = task.layers[pin_layer_name];
      const int32_t tangent = normal_x ? start.get_y() : start.get_x();
      task.access_points[pin_layer_name].push_back({tangent, pin_width, separation});
      ++task.contacts;
      ++task.routes_per_stripe[target.database_index];
      stats.stripes.insert(target.database_index);
      if (mode == RouteMode::kDirectExtension) {
        ++stats.direct;
        ++route_stats.direct_connections;
      } else {
        ++stats.bridge;
        ++route_stats.bridge_connections;
        if (has_via)
          ++route_stats.cross_layer_connections;
      }

      const bool direct_like = mode == RouteMode::kDirectExtension || mode == RouteMode::kStepUpExtension;
      contact_details.push_back(FPUTIL.getString(
          instance.get_name(), "/", instance.get_io_cell_pin_name(), " PORT ", port, " net=", net_name, " mode=", route_name(mode),
          " pin_layer=", pin_layer_name, " route_layer=", route_layer_name, " target_layer=", target.segment.get_layer_name(),
          " lateral_layer=NA stripe_id=", target.database_index, " width=", route_width, " segments=", segments_count, " spacing=", separation, " start=(",
          start.get_x(), ",", start.get_y(), ") end=(", end.get_x(), ",", end.get_y(), ")", " io_inner=(", io_inner.get_x(), ",", io_inner.get_y(), ")",
          " stripe_inner=", direct_like ? std::string("NA") : FPUTIL.getString("(", end.get_x(), ",", end.get_y(), ")"),
          " pin_box=", pin_contact_box.get_ll_x(), ",", pin_contact_box.get_ll_y(), ",", pin_contact_box.get_ur_x(), ",", pin_contact_box.get_ur_y(),
          " stripe_box=", stripe_contact_box.get_ll_x(), ",", stripe_contact_box.get_ll_y(), ",", stripe_contact_box.get_ur_x(), ",",
          stripe_contact_box.get_ur_y()));
    };

    if (task.outside_core) {
      // Work in side-relative coordinates. The first wire follows the pad
      // perimeter and the second crosses the nearest facing supply stripe.
      const int32_t sign = side == DieSide::kLeft || side == DieSide::kBottom ? 1 : -1;
      auto point = [&](int32_t n, int32_t t) { return normal_x ? PlanarCoord(n, t) : PlanarCoord(t, n); };
      auto front = [&](const PlanarRect& r) {
        return normal_x ? (sign > 0 ? r.get_ur_x() : r.get_ll_x()) : (sign > 0 ? r.get_ur_y() : r.get_ll_y());
      };
      auto low = [&](const PlanarRect& r) { return normal_x ? r.get_ll_y() : r.get_ll_x(); };
      auto high = [&](const PlanarRect& r) { return normal_x ? r.get_ur_y() : r.get_ur_x(); };
      std::vector<const IOStripeTarget*> targets;
      for (const auto& [layer, stripes] : *task.targets) {
        for (const auto& target : stripes) {
          if (normal_x ? target.segment.is_vertical() : target.segment.is_horizontal()) {
            targets.push_back(&target);
          }
        }
      }
      std::stable_sort(targets.begin(), targets.end(), [&](const auto* a, const auto* b) {
        return sign * front(wireRect(a->segment)) < sign * front(wireRect(b->segment));
      });
      for (const auto* target : targets) {
        const auto box = wireRect(target->segment);
        const auto* dest = findRoutingLayer(target->segment.get_layer_name());
        for (const auto& [name, rails] : task.rails) {
          const auto* layer = findRoutingLayer(name);
          if (!layer || !dest || !can_connect_layers(*layer, *dest) || !can_add(name, target->database_index)) {
            continue;
          }
          auto& stats = task.layers[name];
          auto reject = [&](const std::string& reason) { ++stats.rejected[reason]; };
          const bool crossing = layer != dest;
          for (const auto& pin : rails) {
            const int32_t width = FPUTIL.alignDown(std::min({target->segment.get_width(), stack_max_width(*layer, *dest),
                                                            pin.get_width(), pin.get_height()}), 2 * grid);
            if (width <= 0 || width < layer->get_min_width() || high(box) - low(box) < width || sign * (front(box) - front(pin)) <= 0) {
              continue;
            }
            const int32_t half = width / 2;
            const bool below = high(pin) <= low(box);
            const int32_t start_t = below ? FPUTIL.alignDown(high(pin) - half, grid) : FPUTIL.alignUp(low(pin) + half, grid);
            const int32_t lane = sign > 0 ? FPUTIL.alignUp(front(pin) - half, grid) : FPUTIL.alignDown(front(pin) + half, grid);
            const int32_t first = FPUTIL.alignUp(low(box) + half, grid);
            const int32_t last = FPUTIL.alignDown(high(box) - half, grid);
            const int32_t step = FPUTIL.alignUp(width + std::max(grid, layer->get_spacing()), grid);
            for (int32_t t = below ? first : last; first <= t && t <= last; t += below ? step : -step) {
              if (!can_add(name, target->database_index) || port_satisfied(task)) {
                break;
              }
              ++stats.candidates;
              const auto start = point(lane, start_t);
              const auto bend = point(lane, below ? t + half : t - half);
              const auto inner = point(lane - sign * half, t);
              const auto end = point(front(box), t);
              const int32_t spacing = std::max({layer->get_spacing(), access_separation(*layer, width, start, bend),
                                                access_separation(*layer, width, inner, end)});
              auto jog = check_wire(*layer, width, start, bend, spacing, nullptr, true, reject);
              if (!jog || !coversPinCrossSection(wireRect(*jog), pin, side)) {
                break;
              }
              auto leg = check_wire(*layer, width, inner, end, spacing, crossing ? nullptr : &box, true, reject);
              if (!leg || !rectsPositiveOverlap(wireRect(*jog), wireRect(*leg)) || !rectsPositiveOverlap(wireRect(*leg), box)) {
                continue;
              }
              if (crossing) {
                const auto via = fit_crossing_via(*layer, wireRect(*leg), *dest, box, std::max(spacing, dest->get_spacing()), reject);
                if (!via || !commit_via(*via)) {
                  continue;
                }
              }
              commit_wire(*jog);
              commit_wire(*leg);
              record_contact(name, *layer, name, *target, width, width, 2, spacing, start, bend, end, wireRect(*jog), wireRect(*leg),
                             RouteMode::kPerimeterJog, crossing);
              if (port_satisfied(task)) {
                return;
              }
              break;
            }
          }
        }
      }
      return;
    }

    auto try_straight_path = [&](const InstancePinShape& pin, const IOStripeTarget& target, int32_t width, const PlanarCoord& start,
                                 const PlanarCoord& io_inner, const PlanarCoord& end, RouteMode mode) {
      const std::string& pin_layer_name = pin.get_layer_name();
      const std::string& target_layer_name = target.segment.get_layer_name();
      auto& stats = task.layers[pin_layer_name];
      if (!can_add(pin_layer_name, target.database_index))
        return false;
      ++stats.candidates;
      auto reject = [&](const std::string& reason) {
        ++stats.rejected[reason];
        return false;
      };

      auto* route_layer = findRoutingLayer(pin_layer_name);
      auto* target_layer = findRoutingLayer(target_layer_name);
      if (route_layer == nullptr || target_layer == nullptr)
        return reject("PIN_LAYER_UNAVAILABLE");
      const bool cross_layer = mode == RouteMode::kCrossLayerBridge;
      if (!cross_layer && pin_layer_name != target_layer_name)
        return reject("SAME_LAYER_REQUIRED");
      if (!cross_layer && width != target.segment.get_width())
        return reject("ILLEGAL_WIDTH");

      const int32_t first_axis = normal_x ? start.get_x() : start.get_y();
      const int32_t mid_axis = normal_x ? io_inner.get_x() : io_inner.get_y();
      const int32_t last_axis = normal_x ? end.get_x() : end.get_y();
      const bool forward = last_axis > first_axis;
      if (forward ? (mid_axis <= first_axis || last_axis < mid_axis) : (mid_axis >= first_axis || last_axis > mid_axis)) {
        ++route_stats.io_inner_boundary_failures;
        return reject("IO_INNER_BOUNDARY_NOT_REACHED");
      }
      if (mode == RouteMode::kStraightBridge) {
        const int32_t tangent = normal_x ? start.get_y() : start.get_x();
        if (end != ioInnerBoundaryPoint(side, segmentRect(target.segment), tangent)) {
          ++route_stats.stripe_inner_boundary_failures;
          return reject("STRIPE_INNER_BOUNDARY_NOT_REACHED");
        }
      }
      if (io_inner.get_x() % grid || io_inner.get_y() % grid) {
        return reject("OFF_GRID_PATH");
      }

      const int32_t tangent = normal_x ? start.get_y() : start.get_x();
      const int32_t separation = access_separation(*route_layer, width, start, end);
      for (const auto& access : task.access_points[pin_layer_name]) {
        if (std::abs(tangent - access.tangent) < (width + access.width) / 2 + std::max(separation, access.separation)) {
          return reject("ACCESS_SPACING_OR_HOLE_AREA");
        }
      }

      const PlanarRect target_seg_box = segmentRect(target.segment);
      auto line = check_wire(*route_layer, width, start, end, separation, cross_layer ? nullptr : &target_seg_box, false, reject);
      if (!line)
        return false;
      const PlanarRect wire_box = wireRect(*line);
      const int32_t same_net_via_clearance = std::max(
          {separation, route_layer->get_spacing(), target_layer->get_spacing(), route_layer->get_prefer_track_pitch(), target_layer->get_prefer_track_pitch()});
      if (cross_layer && !existing_vias.clear(pin_layer_name, wire_box, -2, same_net_via_clearance)) {
        return reject("SAME_NET_VIA_SPACING");
      }

      const PlanarRect pin_contact_box = segmentRect(*line);
      if (!coversPinCrossSection(pin_contact_box, pin, side)) {
        ++route_stats.pin_cross_section_failures;
        return reject("PIN_CROSS_SECTION_NOT_COVERED");
      }
      const PlanarRect stripe_contact_box = cross_layer ? wire_box : ioContactBox(*line);
      if (!coversStripeCrossSection(stripe_contact_box, target.segment)) {
        ++route_stats.stripe_cross_section_failures;
        return reject("STRIPE_CROSS_SECTION_NOT_COVERED");
      }

      std::optional<PGSegment> target_via;
      if (cross_layer) {
        target_via = fit_crossing_via(*route_layer, wire_box, *target_layer, wireRect(target.segment), same_net_via_clearance, reject);
        if (!target_via || !commit_via(*target_via)) {
          if (target_via)
            return reject("CROSS_LAYER_VIA_INFEASIBLE");
          return false;
        }
      }

      commit_wire(*line);
      record_contact(pin_layer_name, *route_layer, pin_layer_name, target, width, width, 1, separation, start, io_inner, end, pin_contact_box,
                     stripe_contact_box, mode, cross_layer);
      return true;
    };

    auto try_step_up_path = [&](const InstancePinShape& pin, const RoutingLayer& upper_layer, const IOStripeTarget& target, int32_t pin_width,
                                int32_t upper_width, const PlanarCoord& start, const PlanarCoord& io_inner, const PlanarCoord& end, bool collinear_upper,
                                StepUp step_up) {
      const std::string& pin_layer_name = pin.get_layer_name();
      const std::string& upper_layer_name = upper_layer.get_name();
      const std::string& target_layer_name = target.segment.get_layer_name();
      auto& stats = task.layers[pin_layer_name];
      if (!can_add(pin_layer_name, target.database_index))
        return false;
      auto* pin_layer = findRoutingLayer(pin_layer_name);
      auto* target_layer = findRoutingLayer(target_layer_name);
      auto reject = [&](const std::string& reason) {
        ++stats.rejected[reason];
        if (reason == "PIN_CROSS_SECTION_NOT_COVERED")
          ++route_stats.pin_cross_section_failures;
        if (reason == "STRIPE_CROSS_SECTION_NOT_COVERED")
          ++route_stats.stripe_cross_section_failures;
        return false;
      };
      auto reject_before_landing = [&](const std::string& reason) {
        // Pass 3B revisits the same pin/stripe geometry as Pass 3A.
        if (step_up == StepUp::kMargin)
          return false;
        ++stats.candidates;
        if (reason == "IO_INNER_BOUNDARY_NOT_REACHED")
          ++route_stats.io_inner_boundary_failures;
        return reject(reason);
      };
      if (pin_layer == nullptr || target_layer == nullptr)
        return reject_before_landing("PIN_LAYER_UNAVAILABLE");

      const bool cross_target = upper_layer_name != target_layer_name;
      const bool forward = side == DieSide::kLeft || side == DieSide::kBottom;
      const int32_t first_axis = normal_x ? start.get_x() : start.get_y();
      const int32_t io_axis = normal_x ? io_inner.get_x() : io_inner.get_y();
      const int32_t end_axis = normal_x ? end.get_x() : end.get_y();
      if (forward ? (io_axis <= first_axis || end_axis <= io_axis) : (io_axis >= first_axis || end_axis >= io_axis)) {
        return reject_before_landing("IO_INNER_BOUNDARY_NOT_REACHED");
      }

      const auto [min_vw, min_vh] = FPI.getPGViaMinSize(pin_layer_name, upper_layer_name);
      const int32_t overlap_t = std::min(pin_width, upper_width);
      // Keep each orientation's dimensions paired. The smallest viable
      // normal depth works for both the on-pin and margin availability tests.
      int32_t min_via_n = INT32_MAX;
      for (auto [depth, tangent] : {std::pair{min_vw, min_vh}, std::pair{min_vh, min_vw}})
        if (tangent <= overlap_t)
          min_via_n = std::min(min_via_n, std::max(grid, depth));
      if (min_via_n == INT32_MAX)
        return reject_before_landing("CROSS_LAYER_VIA_INFEASIBLE");

      const int32_t tangent = normal_x ? start.get_y() : start.get_x();
      const PlanarRect target_wire_box = wireRect(target.segment);
      const PlanarRect target_seg_box = segmentRect(target.segment);
      const RouteMode mode = collinear_upper ? RouteMode::kStepUpExtension : RouteMode::kStepUpBridge;
      std::string last_reason = "STEP_UP_BLOCKED";
      auto capture_reject = [&](const std::string& reason) { last_reason = reason; };
      auto access_clear = [&](int32_t sep) {
        return std::all_of(task.access_points[pin_layer_name].begin(), task.access_points[pin_layer_name].end(), [&](const auto& access) {
          return std::abs(tangent - access.tangent) >= (pin_width + access.width) / 2 + std::max(sep, access.separation);
        });
      };

      const int32_t pin_sep_est = access_separation(*pin_layer, pin_width, start, io_inner);
      if (!access_clear(pin_sep_est)) {
        return reject_before_landing("ACCESS_SPACING_OR_HOLE_AREA");
      }
      ++stats.candidates;

      auto try_candidate = [&](const std::optional<PlanarCoord>& pin_end, const PlanarCoord& upper_start, const PlanarRect& pin_landing_cap) {
        std::optional<PGSegment> pin_line;
        int32_t pin_sep = pin_sep_est;
        if (pin_end) {
          pin_sep = access_separation(*pin_layer, pin_width, start, *pin_end);
          if (!access_clear(pin_sep)) {
            last_reason = "ACCESS_SPACING_OR_HOLE_AREA";
            return false;
          }
          pin_line = check_wire(*pin_layer, pin_width, start, *pin_end, pin_sep, nullptr, true, capture_reject);
          if (!pin_line)
            return false;
        }

        const int32_t upper_sep = access_separation(upper_layer, upper_width, upper_start, end);
        auto upper_line
            = check_wire(upper_layer, upper_width, upper_start, end, upper_sep, cross_target ? nullptr : &target_seg_box, cross_target, capture_reject);
        if (!upper_line)
          return false;

        const PlanarRect pin_box = pin_line ? wireRect(*pin_line) : pin_landing_cap;
        const PlanarRect upper_wire_box = wireRect(*upper_line);
        const int32_t step_via_clearance = std::max(
            {pin_sep, upper_sep, pin_layer->get_spacing(), upper_layer.get_spacing(), pin_layer->get_prefer_track_pitch(), upper_layer.get_prefer_track_pitch()});
        if ((pin_line && !existing_vias.clear(pin_layer_name, pin_box, -2, step_via_clearance))
            || (cross_target && !existing_vias.clear(upper_layer_name, upper_wire_box, -2, step_via_clearance))) {
          last_reason = "SAME_NET_VIA_SPACING";
          return false;
        }

        const PlanarRect pin_contact_box = pin_line ? segmentRect(*pin_line) : pin_landing_cap;
        if (!coversPinCrossSection(pin_line ? pin_contact_box : upper_wire_box, pin, side)) {
          last_reason = "PIN_CROSS_SECTION_NOT_COVERED";
          return false;
        }
        const PlanarRect stripe_contact_box = cross_target ? upper_wire_box : ioContactBox(*upper_line);
        if (!coversStripeCrossSection(stripe_contact_box, target.segment)) {
          last_reason = "STRIPE_CROSS_SECTION_NOT_COVERED";
          return false;
        }

        auto step_via = fit_crossing_via(*pin_layer, pin_box, upper_layer, upper_wire_box, step_via_clearance, capture_reject);
        if (!step_via)
          return false;

        std::optional<PGSegment> target_via;
        if (cross_target) {
          const int32_t target_via_clearance = std::max(
              {upper_sep, upper_layer.get_spacing(), target_layer->get_spacing(), upper_layer.get_prefer_track_pitch(), target_layer->get_prefer_track_pitch()});
          target_via = fit_crossing_via(upper_layer, upper_wire_box, *target_layer, target_wire_box, target_via_clearance, capture_reject);
          if (!target_via)
            return false;
          if (positiveOverlap(viaFootprint(*step_via), viaFootprint(*target_via))) {
            last_reason = "CROSS_LAYER_VIA_BLOCKED";
            return false;
          }
        }

        std::vector<PGSegment> batch{*step_via};
        if (target_via)
          batch.push_back(*target_via);
        if (!commit_vias(batch)) {
          last_reason = "CROSS_LAYER_VIA_INFEASIBLE";
          return false;
        }
        if (pin_line)
          commit_wire(*pin_line);
        commit_wire(*upper_line);
        record_contact(pin_layer_name, *pin_layer, upper_layer_name, target, pin_width, upper_width, pin_line ? 2 : 1, pin_sep,
                       pin_line ? start : upper_start, io_inner, end, pin_contact_box, stripe_contact_box, mode, true);
        return true;
      };

      const auto cut_layers = FPI.getPGViaCutLayerNames(pin_layer_name, upper_layer_name);
      if (step_up == StepUp::kOnPin) {
        const int32_t low = FPUTIL.alignUp(normal_x ? pin.get_ll_x() : pin.get_ll_y(), grid);
        const int32_t high = FPUTIL.alignDown(normal_x ? pin.get_ur_x() : pin.get_ur_y(), grid);
        if (high - low < min_via_n)
          return reject("CROSS_LAYER_VIA_INFEASIBLE");
        auto landing = [&](int32_t lo, int32_t hi) {
          return normal_x ? PlanarRect(lo, tangent - overlap_t / 2, hi, tangent + overlap_t / 2)
                          : PlanarRect(tangent - overlap_t / 2, lo, tangent + overlap_t / 2, hi);
        };
        const auto intervals = onPinIntervals(cut_geometry, cut_layers, landing(low, high), normal_x, forward, min_via_n, grid, net_idx);
        if (intervals.empty())
          return reject("CROSS_LAYER_VIA_BLOCKED");
        for (auto [lo, hi] : intervals) {
          const int32_t back = forward ? lo : hi;
          const PlanarCoord upper_on_pin = normal_x ? PlanarCoord(back, tangent) : PlanarCoord(tangent, back);
          if (try_candidate(std::nullopt, upper_on_pin, landing(lo, hi)))
            return true;
        }
        return reject(last_reason);
      }

      // Priority 2: Fall back to stepping up inside the IO-to-core margin only if
      // the IO pin itself is too shallow or obstructed on upper layers.
      const auto& core = database.get_core();
      const int32_t core_axis = normal_x ? (forward ? core.get_ll_x() : core.get_ur_x()) : (forward ? core.get_ll_y() : core.get_ur_y());
      int32_t stop_axis = normal_x ? (forward ? std::min(core_axis, target_wire_box.get_ll_x()) : std::max(core_axis, target_wire_box.get_ur_x()))
                                   : (forward ? std::min(core_axis, target_wire_box.get_ll_y()) : std::max(core_axis, target_wire_box.get_ur_y()));
      if (has_core_rings) {
        for (const auto& group : pg_model.get_ring_groups()) {
          for (const auto& bar : group.bars) {
            if (bar.layer_name != pin_layer_name || bar.net_idx == net_idx) {
              continue;
            }
            const bool bar_parallel = normal_x ? bar.is_vertical() : bar.is_horizontal();
            if (!bar_parallel) {
              continue;
            }
            const int32_t bar_near = normal_x ? (forward ? bar.rect.get_ll_x() : bar.rect.get_ur_x())
                                              : (forward ? bar.rect.get_ll_y() : bar.rect.get_ur_y());
            if (forward ? (bar_near > io_axis) : (bar_near < io_axis)) {
              const int32_t safe_stop = forward ? (bar_near - pin_sep_est) : (bar_near + pin_sep_est);
              stop_axis = forward ? std::min(stop_axis, safe_stop) : std::max(stop_axis, safe_stop);
            }
          }
        }
      }
      const int32_t margin_min = FPUTIL.alignUp(forward ? io_axis : stop_axis, grid);
      const int32_t margin_max = FPUTIL.alignDown(forward ? stop_axis : io_axis, grid);
      const int32_t avail_margin = margin_max - margin_min;
      if (avail_margin < min_via_n)
        return reject("CROSS_LAYER_VIA_INFEASIBLE");
      const int32_t desired = FPUTIL.alignUp(std::max({overlap_t, min_via_n, pin_layer->get_min_width(), upper_layer.get_min_width()}), 2 * grid);
      const int32_t full_depth = std::min(desired, avail_margin);
      const int32_t min_depth = FPUTIL.alignUp(min_via_n, grid);
      int32_t cut_spacing = 0;
      for (const auto& layer : cut_layers) {
        const auto rule = FPI.getCutLayerSpacingRule(layer);
        cut_spacing = std::max({cut_spacing, rule.diff_net, rule.prl_spacing});
      }
      auto try_margin = [&](int32_t overlap_n) {
        const int32_t low_min = margin_min;
        const int32_t low_max = margin_max - overlap_n;
        std::vector<int32_t> candidate_lows;
        auto push_low = [&](int32_t raw) {
          const int32_t snapped = std::clamp(FPUTIL.alignDown(raw, grid), low_min, low_max);
          if (snapped % grid == 0 && std::find(candidate_lows.begin(), candidate_lows.end(), snapped) == candidate_lows.end()) {
            candidate_lows.push_back(snapped);
          }
        };
        push_low(std::midpoint(low_min, low_max));
        push_low(low_min + (low_max - low_min) / 4);
        push_low(low_max - (low_max - low_min) / 4);
        const auto pad_edge = ioInnerBoundaryPoint(side, instance.get_bounding_rect(), tangent);
        for (int32_t edge : {io_axis, normal_x ? pad_edge.get_x() : pad_edge.get_y()})
          push_low(forward ? FPUTIL.alignUp(edge + cut_spacing, grid) : edge - cut_spacing - overlap_n);
        // A flush macro can require the pin wire to stop short of the core.
        push_low(forward ? low_max - pin_sep_est : FPUTIL.alignUp(low_min + pin_sep_est, grid));
        push_low(low_min);
        push_low(low_max);

        for (int32_t step_low : candidate_lows) {
          const int32_t step_high = step_low + overlap_n;
          const PlanarCoord pin_end = normal_x ? PlanarCoord(forward ? step_high : step_low, tangent) : PlanarCoord(tangent, forward ? step_high : step_low);
          const PlanarCoord upper_start
              = normal_x ? PlanarCoord(forward ? step_low : step_high, tangent) : PlanarCoord(tangent, forward ? step_low : step_high);
          if (try_candidate(pin_end, upper_start, PlanarRect())) {
            return true;
          }
        }
        return false;
      };
      if (try_margin(full_depth) || (min_depth < full_depth && try_margin(min_depth)))
        return true;
      return reject(last_reason);
    };

    auto normal_gap_to_stripe = [&](const InstancePinShape& pin, const PGSegment& stripe) -> int64_t {
      const PlanarRect stripe_box = wireRect(stripe);
      const auto [pin_low, pin_high] = normal_x ? std::pair{pin.get_ll_y(), pin.get_ur_y()} : std::pair{pin.get_ll_x(), pin.get_ur_x()};
      const auto [stripe_low, stripe_high]
          = normal_x ? std::pair{stripe_box.get_ll_y(), stripe_box.get_ur_y()} : std::pair{stripe_box.get_ll_x(), stripe_box.get_ur_x()};
      if (std::max(pin_low, stripe_low) >= std::min(pin_high, stripe_high)) {
        return INT64_MAX;
      }
      if (side == DieSide::kLeft)
        return stripe_box.get_ll_x() >= pin.get_ur_x() ? stripe_box.get_ll_x() - pin.get_ur_x() : INT64_MAX;
      if (side == DieSide::kRight)
        return pin.get_ll_x() >= stripe_box.get_ur_x() ? pin.get_ll_x() - stripe_box.get_ur_x() : INT64_MAX;
      if (side == DieSide::kBottom)
        return stripe_box.get_ll_y() >= pin.get_ur_y() ? stripe_box.get_ll_y() - pin.get_ur_y() : INT64_MAX;
      return pin.get_ll_y() >= stripe_box.get_ur_y() ? pin.get_ll_y() - stripe_box.get_ur_y() : INT64_MAX;
    };

    auto run_collinear_targets = [&](const RoutingLayer& pin_layer, const RoutingLayer& route_layer, StepUp step) {
      const bool step_up = step != StepUp::kNone;
      const std::string& pin_layer_name = pin_layer.get_name();
      auto found = task.targets->find(route_layer.get_name());
      if (found == task.targets->end())
        return;
      const int32_t pin_cap = step_up ? stack_max_width(pin_layer, route_layer) : INT32_MAX;
      const auto& rails = task.rails.at(pin_layer_name);
      for (const auto& target : found->second) {
        const bool perpendicular = normal_x ? target.segment.is_horizontal() : target.segment.is_vertical();
        if (!perpendicular || !can_add(pin_layer_name, target.database_index))
          continue;
        const int32_t route_w = target.segment.get_width();
        if (step_up && (route_w < route_layer.get_min_width() || (route_layer.get_max_width() > 0 && route_w > route_layer.get_max_width())))
          continue;
        const int32_t desired_pin_w = step_up ? FPUTIL.alignDown(std::min(route_w, pin_cap), 2 * grid) : route_w;
        for (const auto& pin : rails) {
          const int32_t pin_w = pinRouteWidth(pin, side, &pin_layer, desired_pin_w);
          if (pin_w == 0) {
            if (step != StepUp::kMargin)
              ++task.layers[pin_layer_name].rejected["PIN_NARROWER_THAN_STRIPE"];
            continue;
          }
          const int32_t low = normal_x ? pin.get_ll_y() : pin.get_ll_x();
          const int32_t high = normal_x ? pin.get_ur_y() : pin.get_ur_x();
          const int32_t half = std::max(pin_w, route_w) / 2;
          const int32_t first = FPUTIL.alignUp(low + half, grid);
          const int32_t last = FPUTIL.alignDown(high - half, grid);
          const int32_t coordinate = normal_x ? target.segment.get_start_y() : target.segment.get_start_x();
          if (coordinate < first || coordinate > last)
            continue;
          const auto start = ioRouteStart(side, pin, pin_w, coordinate, grid);
          if (start.get_x() == INT32_MIN || start.get_y() == INT32_MIN)
            continue;
          const auto io_inner = ioInnerBoundaryPoint(side, pin, normal_x ? start.get_y() : start.get_x());
          const auto end = directExtensionTarget(side, target.segment, start);
          if (end.get_x() == INT32_MIN || end.get_y() == INT32_MIN)
            continue;
          if (step_up) {
            try_step_up_path(pin, route_layer, target, pin_w, route_w, start, io_inner, end, true, step);
          } else {
            try_straight_path(pin, target, pin_w, start, io_inner, end, RouteMode::kDirectExtension);
          }
        }
      }
    };

    auto run_parallel_targets = [&](const RoutingLayer& pin_layer, const RoutingLayer& route_layer, const RoutingLayer& target_layer, StepUp step) {
      const bool step_up = step != StepUp::kNone;
      const std::string& pin_layer_name = pin_layer.get_name();
      const bool cross_target = route_layer.get_name() != target_layer.get_name();
      std::vector<IOStripeTarget> targets;
      for (const auto& t : task.targets->at(target_layer.get_name())) {
        if (normal_x ? t.segment.is_vertical() : t.segment.is_horizontal())
          targets.push_back(t);
      }
      const int32_t route_target_cap = cross_target ? stack_max_width(route_layer, target_layer) : INT32_MAX;
      const int32_t pin_route_cap = step_up ? stack_max_width(pin_layer, route_layer) : INT32_MAX;

      for (const auto& pin : task.rails.at(pin_layer_name)) {
        std::stable_sort(targets.begin(), targets.end(), [&](const IOStripeTarget& a, const IOStripeTarget& b) {
          return normal_gap_to_stripe(pin, a.segment) < normal_gap_to_stripe(pin, b.segment);
        });
        int64_t depth_cap = INT64_MAX;
        if (!cross_target) {
          for (const auto& candidate : targets)
            depth_cap = std::min(depth_cap, normal_gap_to_stripe(pin, candidate.segment));
        }
        for (const auto& target : targets) {
          const int64_t gap = normal_gap_to_stripe(pin, target.segment);
          if (gap == INT64_MAX || gap > depth_cap)
            break;
          if (!can_add(pin_layer_name, target.database_index))
            continue;

          const int32_t route_w
              = cross_target ? FPUTIL.alignDown(std::min(target.segment.get_width(), route_target_cap), 2 * grid) : target.segment.get_width();
          if (step_up && (route_w < route_layer.get_min_width() || (route_layer.get_max_width() > 0 && route_w > route_layer.get_max_width())))
            continue;
          const int32_t desired_pin_w = step_up ? FPUTIL.alignDown(std::min(route_w, pin_route_cap), 2 * grid) : route_w;
          const int32_t pin_w = pinRouteWidth(pin, side, &pin_layer, desired_pin_w);
          if (pin_w == 0) {
            if (step != StepUp::kMargin)
              ++task.layers[pin_layer_name].rejected["PIN_NARROWER_THAN_STRIPE"];
            continue;
          }
          const PlanarRect target_box = wireRect(target.segment);
          const int32_t pin_low = normal_x ? pin.get_ll_y() : pin.get_ll_x();
          const int32_t pin_high = normal_x ? pin.get_ur_y() : pin.get_ur_x();
          const bool clamp_to_target = step_up || cross_target;
          const int32_t low = clamp_to_target ? std::max(pin_low, normal_x ? target_box.get_ll_y() : target_box.get_ll_x()) : pin_low;
          const int32_t high = clamp_to_target ? std::min(pin_high, normal_x ? target_box.get_ur_y() : target_box.get_ur_x()) : pin_high;
          const int32_t half = std::max(pin_w, route_w) / 2;
          const int32_t first = FPUTIL.alignUp(low + half, grid);
          const int32_t last = FPUTIL.alignDown(high - half, grid);
          if (first > last)
            continue;

          const int32_t separation = std::max({grid, pin_layer.get_io_spacing(), route_layer.get_io_spacing(), configured_bridge_spacing});
          const int32_t accept_step = FPUTIL.alignUp(std::max(pin_w, route_w) + separation, grid);
          const int32_t fine_step = std::max(grid, FPUTIL.alignUp(std::max({grid, pin_layer.get_spacing(), route_layer.get_spacing()}) / 2, grid));
          const int32_t reject_step = clamp_to_target ? fine_step : accept_step;
          bool any_on_target = false;
          for (int64_t tangent = first; tangent <= last;) {
            if (!can_add(pin_layer_name, target.database_index))
              break;
            const auto start = ioRouteStart(side, pin, pin_w, static_cast<int32_t>(tangent), grid);
            if (start.get_x() == INT32_MIN || start.get_y() == INT32_MIN) {
              tangent += reject_step;
              continue;
            }
            const auto io_inner = ioInnerBoundaryPoint(side, pin, normal_x ? start.get_y() : start.get_x());
            const auto end
                = cross_target ? crossLayerBridgeOuterBoundary(side, target.segment, start, route_w, grid) : bridgeInnerBoundary(side, target.segment, start);
            if (end.get_x() == INT32_MIN || end.get_y() == INT32_MIN) {
              if (step != StepUp::kMargin)
                ++task.layers[pin_layer_name].rejected["NO_STRAIGHT_PATH"];
              tangent += reject_step;
              continue;
            }
            const bool ok = step_up ? try_step_up_path(pin, route_layer, target, pin_w, route_w, start, io_inner, end, false, step)
                                    : try_straight_path(pin, target, pin_w, start, io_inner, end,
                                                        cross_target ? RouteMode::kCrossLayerBridge : RouteMode::kStraightBridge);
            any_on_target |= ok;
            tangent += ok ? accept_step : reject_step;
          }
          if (cross_target && any_on_target)
            depth_cap = gap;
        }
      }
    };

    // Preserve the original route and stripe IDs across all passes. Layer
    // references stay valid while the port's wires and vias are appended.
    struct RouteChoice
    {
      const RoutingLayer& pin;
      const RoutingLayer& route;
      const RoutingLayer* parallel_target;  // Null for a collinear extension.
      StepUp step;
    };
    std::vector<std::pair<RouteChoice, std::set<size_t>>> deferred;
    auto run_targets = [&](const RouteChoice& choice) {
      if (choice.parallel_target)
        run_parallel_targets(choice.pin, choice.route, *choice.parallel_target, choice.step);
      else
        run_collinear_targets(choice.pin, choice.route, choice.step);
    };
    auto run_choice = [&](const RouteChoice& choice) {
      run_targets(choice);
      if (!deferred_stripes.empty())
        deferred.emplace_back(choice, std::exchange(deferred_stripes, {}));

      // Fill the remaining quota in preference order as soon as every
      // required layer has a contact, even when bridging is disabled.
      if (deferred.empty() || task.contacts < layer_count || task.contacts >= options.min_contacts_per_port)
        return;
      for (const auto& [pending, stripes] : deferred) {
        replay_stripes = &stripes;
        run_targets(pending);
        if (port_satisfied(task))
          break;
      }
      replay_stripes = nullptr;
      deferred.clear();
    };

    // Pass 1: Same-layer collinear direct extensions (zero vias).
    if (config.pg_io_core_connect.allow_direct_extension) {
      for (const auto& [layer_name, rails] : task.rails) {
        if (auto* layer = findRoutingLayer(layer_name))
          run_choice({*layer, *layer, nullptr, StepUp::kNone});
      }
    }

    // Pass 2: Unified straight bridge onto parallel core stripes.
    // Preferred-direction cross-layer bridges (zero same-layer collision with
    // opposite-net stripes) run ahead of same-layer straight bridges.
    if (config.pg_io_core_connect.allow_bridge && !port_satisfied(task)) {
      struct BridgePair
      {
        int32_t same_layer = 0;
        int32_t non_preferred = 0;
        int32_t order_jump = 0;
        int32_t neg_pin_order = 0;
        std::string pin_layer;
        std::string target_layer;
        bool operator<(const BridgePair& other) const
        {
          return std::tie(same_layer, non_preferred, order_jump, neg_pin_order, pin_layer, target_layer)
                 < std::tie(other.same_layer, other.non_preferred, other.order_jump, other.neg_pin_order, other.pin_layer, other.target_layer);
        }
      };
      std::vector<BridgePair> pairs;
      const Direction desired_dir = normal_x ? Direction::kHorizontal : Direction::kVertical;
      for (const auto& [pin_layer_name, rails] : task.rails) {
        auto* pin_layer = findRoutingLayer(pin_layer_name);
        if (pin_layer == nullptr)
          continue;
        for (const auto& [target_layer_name, targets] : *task.targets) {
          if (targets.empty())
            continue;
          auto* target_layer = findRoutingLayer(target_layer_name);
          if (target_layer == nullptr || !can_connect_layers(*pin_layer, *target_layer))
            continue;
          const bool has_parallel = std::any_of(targets.begin(), targets.end(),
                                                [&](const IOStripeTarget& t) { return normal_x ? t.segment.is_vertical() : t.segment.is_horizontal(); });
          if (!has_parallel)
            continue;
          const int32_t same = pin_layer_name == target_layer_name ? 1 : 0;
          const int32_t non_pref = pin_layer->get_prefer_direction() == desired_dir ? 0 : 1;
          if (same == 0 && non_pref != 0)
            continue;
          pairs.push_back(
              {same, non_pref, std::abs(pin_layer->get_order() - target_layer->get_order()), -pin_layer->get_order(), pin_layer_name, target_layer_name});
        }
      }
      std::sort(pairs.begin(), pairs.end());

      for (const auto& pair : pairs) {
        if (port_satisfied(task) && (!config.pg_io_core_connect.require_each_pin_layer || task.layers[pair.pin_layer].count() > 0))
          continue;
        auto* pin_layer = findRoutingLayer(pair.pin_layer);
        auto* target_layer = findRoutingLayer(pair.target_layer);
        if (pin_layer != nullptr && target_layer != nullptr)
          run_choice({*pin_layer, *pin_layer, target_layer, StepUp::kNone});
      }
    }

    // Pass 3 keeps a single tangent from the pin through the upper wire.
    if (config.pg_io_core_connect.allow_bridge && !port_satisfied(task)) {
      struct StepUpChoice
      {
        int32_t mode_rank = 0;
        int32_t pin_non_pref = 0;
        int32_t step_jump = 0;
        int32_t target_jump = 0;
        int32_t neg_pin_order = 0;
        bool collinear = false;
        std::string pin_layer;
        std::string upper_layer;
        std::string target_layer;
        auto rank(StepUp step) const
        {
          // Only the margin fallback runs a wire on the pin layer.
          const auto priority = step == StepUp::kOnPin ? std::tuple{step_jump, target_jump, neg_pin_order, pin_non_pref}
                                                       : std::tuple{pin_non_pref, step_jump, target_jump, neg_pin_order};
          return std::tuple_cat(std::tie(mode_rank), priority, std::tie(pin_layer, upper_layer, target_layer));
        }
      };
      std::vector<StepUpChoice> choices;
      const Direction desired_dir = normal_x ? Direction::kHorizontal : Direction::kVertical;
      for (const auto& [pin_layer_name, rails] : task.rails) {
        auto* pin_layer = findRoutingLayer(pin_layer_name);
        if (pin_layer == nullptr)
          continue;
        const int32_t pin_non_pref = pin_layer->get_prefer_direction() == desired_dir ? 0 : 1;
        for (const auto& upper_layer : database.get_routing_layer_list()) {
          if (upper_layer.get_order() <= pin_layer->get_order() || !can_connect_layers(*pin_layer, upper_layer))
            continue;
          const bool upper_pref = upper_layer.get_prefer_direction() == desired_dir;
          for (const auto& [target_layer_name, targets] : *task.targets) {
            if (targets.empty())
              continue;
            auto* target_layer = findRoutingLayer(target_layer_name);
            if (target_layer == nullptr || target_layer->get_order() < upper_layer.get_order() || !can_connect_layers(upper_layer, *target_layer))
              continue;
            const bool same_upper_target = upper_layer.get_name() == target_layer_name;
            const bool has_perpendicular = same_upper_target && std::any_of(targets.begin(), targets.end(), [&](const IOStripeTarget& t) {
                                             return normal_x ? t.segment.is_horizontal() : t.segment.is_vertical();
                                           });
            const bool has_parallel = std::any_of(targets.begin(), targets.end(),
                                                  [&](const IOStripeTarget& t) { return normal_x ? t.segment.is_vertical() : t.segment.is_horizontal(); });
            if (has_perpendicular) {
              choices.push_back({upper_pref ? 0 : 2, pin_non_pref, upper_layer.get_order() - pin_layer->get_order(), 0, -pin_layer->get_order(), true,
                                 pin_layer_name, upper_layer.get_name(), target_layer_name});
            }
            if (has_parallel && (same_upper_target || upper_pref)) {
              choices.push_back({same_upper_target ? 3 : 1, pin_non_pref, upper_layer.get_order() - pin_layer->get_order(),
                                 target_layer->get_order() - upper_layer.get_order(), -pin_layer->get_order(), false, pin_layer_name,
                                 upper_layer.get_name(), target_layer_name});
            }
          }
        }
      }
      // Pass 3A exhausts on-pin choices before Pass 3B can enter the margin.
      for (StepUp step : {StepUp::kOnPin, StepUp::kMargin}) {
        std::sort(choices.begin(), choices.end(), [step](const auto& a, const auto& b) { return a.rank(step) < b.rank(step); });
        for (const auto& choice : choices) {
          if (port_satisfied(task))
            break;
          if (options.require_each_pin_layer && task.contacts >= options.min_contacts_per_port && task.layers[choice.pin_layer].count() > 0)
            continue;
          run_choice({*findRoutingLayer(choice.pin_layer), *findRoutingLayer(choice.upper_layer),
                      choice.collinear ? nullptr : findRoutingLayer(choice.target_layer), step});
        }
      }
    }
  };

  // Phase 2: Route mandatory pads that still need core-mesh contacts before
  // any optional unbonded filler reserves channel or via space.
  for (auto& task : tasks) {
    if (task.optional_filler) {
      continue;
    }
    if (enable_ring_mode && port_satisfied(task)) {
      continue;
    }
    route_task_to_mesh(task);
  }

  // Phase 3: Opportunistically connect optional unbonded fillers to facing rings.
  if (ring_planner) {
    ring_planner->run(/*optional_only=*/true);
  }

  // Phase 4: Opportunistically connect optional unbonded fillers to core mesh
  // when no ring targets exist for that filler's net (ringless or single-net ring).
  for (auto& task : tasks) {
    if (!task.optional_filler) {
      continue;
    }
    if (enable_ring_mode && ring_targets.contains(task.net_idx)) {
      continue;
    }
    route_task_to_mesh(task);
  }

  reportIOCoreConnect(config, tasks, failures, route_stats, contact_details, ring_summaries);
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void reportIOCoreConnect(const Config& config, std::vector<IOPortTask>& tasks, std::vector<IOCoreFailure>& failures, const IOCoreRouteStats& stats,
                         const std::vector<std::string>& contact_details, const std::vector<IORingPortSummary>& ring_summaries)
{
  std::vector<std::string> layer_details;
  int32_t connected_ports = 0;
  int32_t ports_with_any_contact = 0;
  for (auto& task : tasks) {
    const std::string terminal = task.instance->get_name() + "/" + task.instance->get_io_cell_pin_name() + " PORT " + std::to_string(task.port);
    bool complete = true;
    for (const auto& [layer, rails] : task.rails) {
      const auto& stats = task.layers[layer];
      if (config.pg_io_core_connect.require_each_pin_layer && stats.count() == 0) {
        if (!task.optional_filler) {
          failures.push_back({terminal, "NO_LEGAL_PATH_" + layer});
        }
        complete = false;
      }
      std::string detail = FPUTIL.getString(terminal, " policy=straight outside_core_range=", task.outside_core, " layer=", layer, " rails=", rails.size(),
                                            " routes=", stats.count(), " stripes=", stats.stripes.size(), " direct=", stats.direct, " bridge=", stats.bridge,
                                            " candidates=", stats.candidates);
      for (const auto& [reason, count] : stats.rejected)
        detail += FPUTIL.getString(" ", reason, "=", count);
      layer_details.push_back(std::move(detail));
    }
    if (task.contacts < config.pg_io_core_connect.min_contacts_per_port) {
      if (!task.optional_filler) {
        failures.push_back({terminal, "INSUFFICIENT_CONTACTS"});
      }
      complete = false;
    }
    if (task.contacts > 0)
      ++ports_with_any_contact;
    if (complete)
      ++connected_ports;
  }
  std::set<std::string> unresolved, outside_core_instances;
  for (const auto& failure : failures)
    unresolved.insert(failure.terminal);
  for (const auto& task : tasks)
    if (task.outside_core)
      outside_core_instances.insert(task.instance->get_name());

  FPLOG.info(Loc::current(), "IO core PG: ", connected_ports, " connected ports, ", unresolved.size(), " unresolved ports, ", ports_with_any_contact,
             " ports with any contact (direct=", stats.direct_connections, ", bridge=", stats.bridge_connections,
             ", cross_layer=", stats.cross_layer_connections, ", out_of_core_cells=", outside_core_instances.size(), ").");
  if (!config.pg_temp_directory_path.empty()) {
    std::ofstream report(config.pg_temp_directory_path + "/io_core_connect.rpt");
    report << "Connected ports: " << connected_ports << "\nUnresolved ports: " << unresolved.size() << "\nPorts with any contact: " << ports_with_any_contact
           << "\nDirect connections: " << stats.direct_connections << "\nBridge connections: " << stats.bridge_connections
           << "\nCross-layer bridge connections: " << stats.cross_layer_connections << "\nOut-of-core IO cells: " << outside_core_instances.size()
           << "\nPin cross-section failures: " << stats.pin_cross_section_failures << "\nStripe cross-section failures: " << stats.stripe_cross_section_failures
           << "\nIO inner-boundary failures: " << stats.io_inner_boundary_failures
           << "\nStripe inner-boundary failures: " << stats.stripe_inner_boundary_failures << "\n";
    for (const auto& failure : failures)
      report << failure.terminal << " " << failure.reason << "\n";
    report << "[layers]\n";
    for (const auto& detail : layer_details)
      report << detail << "\n";
    report << "[contacts: DBU]\n";
    for (const auto& contact : contact_details)
      report << contact << "\n";
    if (!ring_summaries.empty()) {
      report << "[ring_ports: DBU]\n";
      for (const auto& s : ring_summaries) {
        report << s.terminal << " ring=" << s.ring_name << " target_layer=" << s.target_layer << " pin_layer=" << s.pin_layer
               << " route_layer=" << s.route_layer << " strategy=" << s.strategy << " fingers=" << s.finger_count << " width=" << s.finger_width
               << " total_width=" << s.total_access_width << " min_spacing=" << s.min_finger_spacing << " step_via_cuts=" << s.step_via_cuts
               << " target_via_cuts=" << s.target_via_cuts << " fallback=" << (s.fallback_reason.empty() ? "none" : s.fallback_reason) << "\n";
      }
    }
  }
  if (!failures.empty()) {
    if (config.pg_io_core_connect.fail_on_unresolved)
      FPLOG.error(Loc::current(), "IO core PG incomplete: ", unresolved.size(), " ports. See io_core_connect.rpt.");
    else
      FPLOG.warn(Loc::current(), "IO core PG incomplete: ", unresolved.size(), " ports; continuing. See io_core_connect.rpt.");
  }
}

}  // namespace ifp
