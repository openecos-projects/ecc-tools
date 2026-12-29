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
#include "RuleValidator.hpp"

#include "../../../../../database/interaction/RT_DRC/RuleRegionFilter.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <limits>
#include <numeric>
#include <optional>
#include <utility>

#include "DRCHeader.hpp"
#include "GDSPlotter.hpp"
#include "Monitor.hpp"
#include "PlanarRect.hpp"
#include "RVCluster.hpp"
#include "RectUnion.hpp"
#include "Utility.hpp"

namespace idrc {

namespace {

using IndexedRect = std::pair<GTLRectInt, int32_t>;
using RectRTree = bgi::rtree<GTLRectInt, bgi::quadratic<16>>;

bool isRequested(RVCluster& cluster, ViolationType type)
{
  const auto& types = *cluster.get_drc_check_type_set();
  return types.empty() || types.contains(type);
}

void copyCachedViolations(const CachedViolations& src, CachedViolations* dst, std::vector<Violation>& out, const RVLayerSelection* dirty,
                          bool exact_types, const auto& keep)
{
  const auto copy_bucket = [&](const std::vector<Violation>& bucket, auto destination) {
    if (exact_types) {
      auto& target = dst ? destination() : out;
      target.insert(target.end(), bucket.begin(), bucket.end());
      return;
    }
    auto* target = dst ? (dirty ? nullptr : &destination()) : &out;
    for (const Violation& violation : bucket) {
      if (keep(violation.get_violation_type())) {
        if (!target) {
          target = &destination();
        }
        target->push_back(violation);
      }
    }
  };
  for (const auto& [layer, bucket] : src.routing) {
    const uint64_t bit = layerBit(layer);
    if (!dirty || (bit && !(dirty->routing & bit))) {
      copy_bucket(bucket, [&]() -> auto& { return dst->routing.try_emplace(dst->routing.end(), layer)->second; });
    }
  }
  for (const auto& [layer, bucket] : src.cut) {
    const uint64_t bit = layerBit(layer.first);
    if (!dirty || (bit && !((layer.second ? dirty->cut_with_routing : dirty->cut) & bit))) {
      copy_bucket(bucket, [&]() -> auto& { return dst->cut.try_emplace(dst->cut.end(), layer)->second; });
    }
  }
  if (!dirty || !dirty->cut) {
    copy_bucket(src.diff_layer_cut, [&]() -> auto& { return dst->diff_layer_cut; });
    copy_bucket(src.max_via_stack, [&]() -> auto& { return dst->max_via_stack; });
  }
}

bool sameShape(const DRCShape* lhs, const DRCShape* rhs)
{
  return lhs->get_rect() == rhs->get_rect() && lhs->get_layer_idx() == rhs->get_layer_idx() && lhs->get_net_idx() == rhs->get_net_idx()
         && lhs->get_is_routing() == rhs->get_is_routing() && lhs->get_is_obs() == rhs->get_is_obs() && lhs->get_is_special_net() == rhs->get_is_special_net()
         && lhs->get_source_type() == rhs->get_source_type() && lhs->get_ndr_spacing() == rhs->get_ndr_spacing()
         && lhs->has_hard_spacing() == rhs->has_hard_spacing();
}

template <typename Fn>
void forEachLayer(uint64_t mask, Fn visit)
{
  while (mask) {
    visit(std::countr_zero(mask));
    mask &= mask - 1;
  }
}

// Temporary geometry used only while materializing one routing net.
struct NetPrepareContext
{
  bool has_delta_geometry = false;
  std::optional<RectRTree> delta_rect_rtree;
  std::vector<GTLRectInt> delta_rect_list;
  std::vector<GTLRectInt> delta_overlap_list;
};

Orientation getBoundaryOrient(Rotation rotation, bool is_hole, const PlanarCoord& begin_coord, const PlanarCoord& end_coord)
{
  Orientation travel_orient = DRCUTIL.getOrientation(begin_coord, end_coord);
  bool metal_on_left = (rotation == Rotation::kCounterclockwise);
  if (is_hole) {
    metal_on_left = !metal_on_left;
  }
  switch (travel_orient) {
    case Orientation::kEast:
      return metal_on_left ? Orientation::kSouth : Orientation::kNorth;
    case Orientation::kNorth:
      return metal_on_left ? Orientation::kEast : Orientation::kWest;
    case Orientation::kWest:
      return metal_on_left ? Orientation::kNorth : Orientation::kSouth;
    case Orientation::kSouth:
      return metal_on_left ? Orientation::kWest : Orientation::kEast;
    default:
      return Orientation::kNone;
  }
}

void collectBoundaryEdges(GTLHolePolyInt& check_hole_poly, bool is_hole, int32_t polygon_id, std::vector<BoundaryData>& boundary_pool)
{
  int32_t boundary_begin = static_cast<int32_t>(boundary_pool.size());
  int32_t coord_size = static_cast<int32_t>(check_hole_poly.size());
  if (coord_size < 2) {
    return;
  }

  std::vector<PlanarCoord> coord_list;
  coord_list.reserve(coord_size);
  for (auto iter = check_hole_poly.begin(); iter != check_hole_poly.end(); iter++) {
    coord_list.push_back(DRCUTIL.convertToPlanarCoord(*iter));
  }
  if (coord_list.size() < 2) {
    return;
  }

  Rotation rotation = DRCUTIL.getRotation(check_hole_poly);
  for (int32_t i = 0; i < coord_size; i++) {
    PlanarCoord& pre_coord = coord_list[(i - 1 + coord_size) % coord_size];
    PlanarCoord& curr_coord = coord_list[i];
    if (pre_coord == curr_coord) {
      continue;
    }

    BoundaryData boundary_data;
    boundary_data.edge = DRCUTIL.convertToGTLRectInt(DRCUTIL.getRect(pre_coord, curr_coord));
    boundary_data.begin_coord = pre_coord;
    boundary_data.end_coord = curr_coord;
    boundary_data.orient = getBoundaryOrient(rotation, is_hole, pre_coord, curr_coord);
    boundary_data.polygon_id = polygon_id;
    boundary_data.edge_length = DRCUTIL.getManhattanDistance(pre_coord, curr_coord);
    boundary_data.isHole = is_hole;
    if (coord_size >= 3) {
      PlanarCoord& post_coord = coord_list[(i + 1) % coord_size];
      boundary_data.isConvex = is_hole ? DRCUTIL.isConcaveCorner(rotation, pre_coord, curr_coord, post_coord)
                                       : DRCUTIL.isConvexCorner(rotation, pre_coord, curr_coord, post_coord);
    }

    boundary_pool.push_back(boundary_data);
  }

  int32_t boundary_count = static_cast<int32_t>(boundary_pool.size()) - boundary_begin;
  if (boundary_count < 2) {
    return;
  }
  for (int32_t i = 0; i < boundary_count; i++) {
    BoundaryData& boundary_data = boundary_pool[boundary_begin + i];
    boundary_data.prev_boundary_id = boundary_begin + (i - 1 + boundary_count) % boundary_count;
    boundary_data.next_boundary_id = boundary_begin + (i + 1) % boundary_count;
  }
}

// Counterclockwise outline without holes, first edge horizontal.
void collectOutlineEdges(std::span<const UnionPoint> points, int32_t polygon_id, std::vector<BoundaryData>& boundary_pool)
{
  const int32_t boundary_begin = static_cast<int32_t>(boundary_pool.size());
  const int32_t count = static_cast<int32_t>(points.size());
  for (int32_t i = 0; i < count; ++i) {
    const UnionPoint& prev = points[i == 0 ? count - 1 : i - 1];
    const UnionPoint& curr = points[i];
    const UnionPoint& next = points[i + 1 == count ? 0 : i + 1];
    BoundaryData& boundary = boundary_pool.emplace_back();
    boundary.edge = GTLRectInt(std::min(prev.x, curr.x), std::min(prev.y, curr.y), std::max(prev.x, curr.x), std::max(prev.y, curr.y));
    boundary.begin_coord = PlanarCoord(prev.x, prev.y);
    boundary.end_coord = PlanarCoord(curr.x, curr.y);
    if (prev.y == curr.y) {
      boundary.orient = prev.x < curr.x ? Orientation::kSouth : Orientation::kNorth;
      boundary.isConvex = (prev.x < curr.x) == (curr.y < next.y);
    } else {
      boundary.orient = prev.y < curr.y ? Orientation::kEast : Orientation::kWest;
      boundary.isConvex = (prev.y < curr.y) == (next.x < curr.x);
    }
    boundary.polygon_id = polygon_id;
    boundary.edge_length = std::abs(curr.x - prev.x) + std::abs(curr.y - prev.y);
    boundary.prev_boundary_id = boundary_begin + (i == 0 ? count - 1 : i - 1);
    boundary.next_boundary_id = boundary_begin + (i + 1 == count ? 0 : i + 1);
  }
}

void addShapeToLayerData(std::map<int32_t, RVLayerData>& layer_data, DRCShape* drc_shape, bool is_env_shape)
{
  GTLRectInt gtl_rect = DRCUTIL.convertToGTLRectInt(drc_shape->get_rect());
  RVLayerData& rv_layer_data = layer_data[drc_shape->get_layer_idx()];
  if (!drc_shape->get_is_routing()) {
    rv_layer_data.cut_pool.push_back({gtl_rect, drc_shape->get_net_idx(), is_env_shape, drc_shape->get_source_type()});
    return;
  }

  if (drc_shape->get_ndr_spacing() > 0) {
    rv_layer_data.ndr_shapes.push_back(drc_shape);
  }
  rv_layer_data.has_obs_shapes |= drc_shape->get_is_obs();
  RVRoutingNet& routing_net = rv_layer_data.nets[drc_shape->get_net_idx()];
  routing_net.has_obs |= drc_shape->get_is_obs();
  routing_net.has_non_obs |= !drc_shape->get_is_obs();
  if (is_env_shape) {
    routing_net.env_rect_list.push_back(gtl_rect);
  } else {
    routing_net.result_rect_list.push_back(gtl_rect);
    routing_net.result_is_special = drc_shape->get_is_special_net();
  }
}

bool hasOpenArea(const GTLRectInt& rect)
{
  return gtl::xl(rect) < gtl::xh(rect) && gtl::yl(rect) < gtl::yh(rect);
}

bool isClosedOverlap(const GTLRectInt& lhs, const GTLRectInt& rhs)
{
  return gtl::xl(lhs) <= gtl::xh(rhs) && gtl::xl(rhs) <= gtl::xh(lhs) && gtl::yl(lhs) <= gtl::yh(rhs) && gtl::yl(rhs) <= gtl::yh(lhs);
}

template <typename Range, typename ToRect>
bool arePairwiseDisjoint(const Range& rects, ToRect to_rect)
{
  for (size_t idx = 1; idx < rects.size(); ++idx) {
    for (size_t prev = 0; prev < idx; ++prev) {
      if (isClosedOverlap(to_rect(rects[idx]), to_rect(rects[prev]))) {
        return false;
      }
    }
  }
  return true;
}

auto polygonSweepKey(const GTLHolePolyInt& polygon)
{
  std::pair<int32_t, int32_t> key{INT32_MIN, INT32_MIN};
  for (const auto& point : polygon) {
    key = std::max(key, std::pair{gtl::y(point), gtl::x(point)});
  }
  return key;
}

void prepareRoutingNet(int32_t net_idx, RVRoutingNet& routing_net, RVLayerData& rv_layer_data, std::vector<IndexedRect>& env_rect_rtree_inputs,
                       bool need_polygon_only, bool need_metal_short, RectUnion& rect_union, std::vector<UnionRect>& union_rects)
{
  std::vector<GTLRectInt> env_rect_list = std::move(routing_net.env_rect_list);
  std::vector<GTLRectInt> result_rect_list = std::move(routing_net.result_rect_list);
  const bool has_env = !env_rect_list.empty();
  const bool has_result = !result_rect_list.empty();
  routing_net.has_env = has_env;
  routing_net.has_result = has_result;

  routing_net.polygon_begin = static_cast<int32_t>(rv_layer_data.polygon_pool.size());
  routing_net.max_rect_begin = static_cast<int32_t>(rv_layer_data.max_rect_pool.size());
  routing_net.boundary_begin = static_cast<int32_t>(rv_layer_data.boundary_pool.size());

  const auto finish = [&] {
    routing_net.polygon_count = static_cast<int32_t>(rv_layer_data.polygon_pool.size()) - routing_net.polygon_begin;
    routing_net.max_rect_count = static_cast<int32_t>(rv_layer_data.max_rect_pool.size()) - routing_net.max_rect_begin;
    routing_net.boundary_count = static_cast<int32_t>(rv_layer_data.boundary_pool.size()) - routing_net.boundary_begin;
    if (need_metal_short && has_env && has_result) {
      routing_net.result_rect_list = std::move(result_rect_list);
    }
  };
  // Most nets have a few rectangles and a simple outline. The rest go through Boost.Polygon below.
  union_rects.clear();
  for (const auto* rects : {&env_rect_list, &result_rect_list}) {
    for (const auto& rect : *rects) {
      if (hasOpenArea(rect)) {
        union_rects.push_back({gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect), rects == &env_rect_list});
      }
    }
  }
  const bool need_env_max_rects = has_env && has_result && !need_polygon_only;
  if (rect_union.build(union_rects, !need_polygon_only, need_env_max_rects)) {
    // Environment rectangles follow the polygons unless result shapes touch them.
    const bool index_env_max_rects
        = need_env_max_rects && (rect_union.has_mixed_group() || env_rect_list.size() > 256 / result_rect_list.size());
    if (index_env_max_rects) {
      for (const UnionRect& rect : rect_union.get_env_max_rects()) {
        env_rect_rtree_inputs.emplace_back(GTLRectInt(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y), net_idx);
      }
    }
    std::vector<GTLPointInt> vertices;
    for (const RectUnion::Polygon& source : rect_union.get_polygons()) {
      const int32_t polygon_id = static_cast<int32_t>(rv_layer_data.polygon_pool.size());
      PolygonData& polygon = rv_layer_data.polygon_pool.emplace_back();
      polygon.net_id = net_idx;
      polygon.isEnv = source.is_env;
      polygon.min_span = source.min_span;
      polygon.max_rect_begin = static_cast<int32_t>(rv_layer_data.max_rect_pool.size());
      polygon.boundary_begin = static_cast<int32_t>(rv_layer_data.boundary_pool.size());
      const auto points = rect_union.get_points(source);
      vertices.clear();
      for (const UnionPoint& point : points) {
        vertices.emplace_back(point.x, point.y);
      }
      polygon.hole_poly.set(vertices.begin(), vertices.end());
      if (need_polygon_only) {
        continue;
      }
      for (const UnionRect& rect : rect_union.get_max_rects(source)) {
        const GTLRectInt gtl_rect(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y);
        rv_layer_data.max_rect_pool.push_back({gtl_rect, polygon_id, rect.is_env});
        polygon.updateMaxRectWidth(gtl_rect);
        if (source.is_env && !index_env_max_rects) {
          env_rect_rtree_inputs.emplace_back(gtl_rect, net_idx);
        }
      }
      collectOutlineEdges(points, polygon_id, rv_layer_data.boundary_pool);
      polygon.max_rect_count = static_cast<int32_t>(rv_layer_data.max_rect_pool.size()) - polygon.max_rect_begin;
      polygon.boundary_count = static_cast<int32_t>(rv_layer_data.boundary_pool.size()) - polygon.boundary_begin;
    }
    env_rect_list.insert(env_rect_list.end(), result_rect_list.begin(), result_rect_list.end());
    routing_net.deferPolyset(std::move(env_rect_list));
    finish();
    return;
  }

  NetPrepareContext prepare_context;
  GTLPolySetInt env_polyset;
  if (has_env && has_result) {
    env_polyset.insert(env_rect_list.begin(), env_rect_list.end());
  }
  const bool separate = has_env && has_result && !need_polygon_only && env_rect_list.size() <= 256 / result_rect_list.size()
                        && std::ranges::none_of(env_rect_list, [&](const auto& env_rect) {
                             return hasOpenArea(env_rect) && std::ranges::any_of(result_rect_list, [&](const auto& result_rect) {
                                      return hasOpenArea(result_rect) && isClosedOverlap(env_rect, result_rect);
                                    });
                           });
  if (has_env && has_result && !need_polygon_only && !separate) {
    if (env_rect_list.size() == 1 && hasOpenArea(env_rect_list.front())) {
      env_rect_rtree_inputs.emplace_back(env_rect_list.front(), net_idx);
    } else {
      std::vector<GTLRectInt> env_max_rect_list;
      gtl::get_max_rectangles(env_max_rect_list, env_polyset);
      for (const GTLRectInt& env_max_rect : env_max_rect_list) {
        env_rect_rtree_inputs.emplace_back(env_max_rect, net_idx);
      }
    }
  }

  const auto append_polygon = [&](GTLHolePolyInt& hole_poly, bool from_env) {
    int32_t polygon_id = static_cast<int32_t>(rv_layer_data.polygon_pool.size());
    rv_layer_data.polygon_pool.push_back(
        {net_idx, static_cast<int32_t>(rv_layer_data.max_rect_pool.size()), 0, static_cast<int32_t>(rv_layer_data.boundary_pool.size()), 0});
    PolygonData& polygon_data = rv_layer_data.polygon_pool.back();
    polygon_data.hole_poly = std::move(hole_poly);
    GTLHolePolyInt& polygon_hole_poly = polygon_data.hole_poly;
    if (need_polygon_only) {
      // MinimumArea needs whole-polygon provenance, not rectangle or boundary indexes.
      polygon_data.isEnv = has_env;
      if (has_env && has_result) {
        GTLPolySetInt delta_polyset = polygon_hole_poly - env_polyset;
        polygon_data.isEnv = gtl::empty(delta_polyset);
      }
      return;
    }
    std::vector<GTLRectInt> rect_list;
    if (polygon_hole_poly.size() == 4 && polygon_hole_poly.begin_holes() == polygon_hole_poly.end_holes()) {
      rect_list.emplace_back();
      gtl::extents(rect_list.back(), polygon_hole_poly);
    } else {
      gtl::get_max_rectangles(rect_list, polygon_hole_poly);
    }
    // A polygon is env only when it is nonempty and every max rectangle decomposed from it is env.
    bool is_polygon_env = from_env && !rect_list.empty();
    for (const GTLRectInt& gtl_rect : rect_list) {
      // A max rectangle is env unless it has an open-area overlap with result-only geometry (result - env).
      bool is_env = from_env;
      if (is_env && prepare_context.has_delta_geometry) {
        const auto* delta_rects = &prepare_context.delta_rect_list;
        if (prepare_context.delta_rect_rtree) {
          prepare_context.delta_overlap_list.clear();
          prepare_context.delta_rect_rtree->query(bgi::intersects(gtl_rect), std::back_inserter(prepare_context.delta_overlap_list));
          delta_rects = &prepare_context.delta_overlap_list;
        }
        PlanarRect max_rect = DRCUTIL.convertToPlanarRect(gtl_rect);
        for (const GTLRectInt& delta_rect : *delta_rects) {
          if (DRCUTIL.isOpenOverlap(DRCUTIL.convertToPlanarRect(delta_rect), max_rect)) {
            is_env = false;
            break;
          }
        }
      }
      rv_layer_data.max_rect_pool.push_back({gtl_rect, polygon_id, is_env});
      polygon_data.updateMaxRectWidth(gtl_rect);
      if (from_env && (!has_result || separate)) {
        env_rect_rtree_inputs.emplace_back(gtl_rect, net_idx);
      }
      is_polygon_env = is_polygon_env && is_env;
    }
    polygon_data.max_rect_count = static_cast<int32_t>(rv_layer_data.max_rect_pool.size()) - polygon_data.max_rect_begin;
    polygon_data.isEnv = is_polygon_env;

    collectBoundaryEdges(polygon_hole_poly, false, polygon_id, rv_layer_data.boundary_pool);
    for (auto iter = polygon_hole_poly.begin_holes(); iter != polygon_hole_poly.end_holes(); iter++) {
      GTLPolyInt gtl_poly = *iter;
      GTLHolePolyInt check_hole_poly;
      check_hole_poly.set(gtl_poly.begin(), gtl_poly.end());
      collectBoundaryEdges(check_hole_poly, true, polygon_id, rv_layer_data.boundary_pool);
    }
    polygon_data.boundary_count = static_cast<int32_t>(rv_layer_data.boundary_pool.size()) - polygon_data.boundary_begin;
  };

  std::vector<GTLHolePolyInt> polygons;
  if (separate) {
    GTLPolySetInt result_polyset;
    result_polyset.insert(result_rect_list.begin(), result_rect_list.end());
    std::vector<GTLHolePolyInt> result_polygons;
    env_polyset.get(polygons);
    result_polyset.get(result_polygons);
    auto env = polygons.begin();
    auto result = result_polygons.begin();
    while (env != polygons.end() || result != result_polygons.end()) {
      if (result == result_polygons.end() || (env != polygons.end() && polygonSweepKey(*env) < polygonSweepKey(*result))) {
        append_polygon(*env++, true);
      } else {
        append_polygon(*result++, false);
      }
    }
    env_rect_list.insert(env_rect_list.end(), result_rect_list.begin(), result_rect_list.end());
    routing_net.deferPolyset(std::move(env_rect_list));
  } else {
    const auto& combined_polyset = routing_net.buildPolyset(env_rect_list, result_rect_list);
    if (has_env && has_result && !need_polygon_only) {
      GTLPolySetInt delta_polyset = combined_polyset - env_polyset;
      prepare_context.has_delta_geometry = !gtl::empty(delta_polyset);
      if (prepare_context.has_delta_geometry) {
        gtl::get_max_rectangles(prepare_context.delta_rect_list, delta_polyset);
        if (prepare_context.delta_rect_list.size() > 16) {
          prepare_context.delta_rect_rtree.emplace(prepare_context.delta_rect_list);
        }
      }
    }
    combined_polyset.get(polygons);
    for (auto& polygon : polygons) {
      append_polygon(polygon, has_env);
    }
  }
  finish();
}

void buildLayerSpatialIndexes(RVLayerData& rv_layer_data, std::vector<IndexedRect> env_rect_rtree_inputs)
{
  // Pool IDs are final here, so index inputs can be allocated exactly once.
  std::vector<IndexedRect> rect_inputs;
  rect_inputs.reserve(rv_layer_data.max_rect_pool.size());
  for (size_t i = 0; i < rv_layer_data.max_rect_pool.size(); i++) {
    rect_inputs.emplace_back(rv_layer_data.max_rect_pool[i].rect, static_cast<int32_t>(i));
  }

  std::vector<IndexedRect> boundary_inputs;
  boundary_inputs.reserve(rv_layer_data.boundary_pool.size());
  for (size_t i = 0; i < rv_layer_data.boundary_pool.size(); i++) {
    boundary_inputs.emplace_back(rv_layer_data.boundary_pool[i].edge, static_cast<int32_t>(i));
  }

  rv_layer_data.rect_rtrees = decltype(rv_layer_data.rect_rtrees)(std::move(rect_inputs));
  rv_layer_data.env_rect_rtree = decltype(rv_layer_data.env_rect_rtree)(std::move(env_rect_rtree_inputs));
  rv_layer_data.boundary_rtrees = decltype(rv_layer_data.boundary_rtrees)(std::move(boundary_inputs));
  rv_layer_data.cut_rtrees = decltype(rv_layer_data.cut_rtrees)(rv_layer_data.cut_pool);
}

struct MetalShortInputs
{
  std::map<int32_t, std::vector<GTLRectInt>> mixed_metal;
  std::vector<GTLRectInt> obs_rects;
};

// Replaces overlapping rectangles by the maximum rectangles of their union.
void mergeToMaxRects(std::vector<GTLRectInt>& rects, RectUnion& rect_union, std::vector<UnionRect>& union_rects)
{
  union_rects.clear();
  for (const GTLRectInt& rect : rects) {
    if (hasOpenArea(rect)) {
      union_rects.push_back({gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect), true});
    }
  }
  if (rect_union.build(union_rects, false, true)) {
    rects.clear();
    for (const UnionRect& rect : rect_union.get_env_max_rects()) {
      rects.emplace_back(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y);
    }
    return;
  }
  GTLPolySetInt polyset;
  polyset.insert(rects.begin(), rects.end());
  rects.clear();
  gtl::get_max_rectangles(rects, polyset);
}

void buildMetalShortSpatialIndexes(RVLayerData& rv_layer_data, MetalShortInputs& inputs, RectUnion& rect_union,
                                   std::vector<UnionRect>& union_rects)
{
  std::vector<IndexedRect> metal_rtree_inputs;
  for (const auto& [net_idx, net] : rv_layer_data.nets) {
    if (!net.has_obs) {
      for (const auto& max_rect : rv_layer_data.getMaxRects(net)) {
        metal_rtree_inputs.emplace_back(max_rect.rect, net_idx);
      }
    } else if (net.has_non_obs) {
      auto& metal_rects = inputs.mixed_metal.at(net_idx);
      mergeToMaxRects(metal_rects, rect_union, union_rects);
      for (const auto& max_rect : metal_rects) {
        metal_rtree_inputs.emplace_back(max_rect, net_idx);
      }
    }
  }
  rv_layer_data.metal_short_metal_rtree = RVLayerData::MetalShortMetalRTree(metal_rtree_inputs);

  auto& obs_rects = inputs.obs_rects;
  std::erase_if(obs_rects, [](const auto& rect) { return !hasOpenArea(rect); });
  if (obs_rects.size() > 16 || !arePairwiseDisjoint(obs_rects, std::identity{})) {
    mergeToMaxRects(obs_rects, rect_union, union_rects);
  }
  rv_layer_data.metal_short_obs_rtree = RectRTree(obs_rects);
}

}  // namespace


// public

void RuleValidator::initInst()
{
  if (_rv_instance == nullptr) {
    _rv_instance = new RuleValidator();
  }
}

RuleValidator& RuleValidator::getInst()
{
  if (_rv_instance == nullptr) {
    DRCLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_rv_instance;
}

void RuleValidator::destroyInst()
{
  if (_rv_instance != nullptr) {
    delete _rv_instance;
    _rv_instance = nullptr;
  }
}

// function
std::vector<Violation> RuleValidator::verify(std::vector<DRCShape> drc_env_shape_list, std::vector<DRCShape> drc_result_shape_list,
                                             std::set<ViolationType> drc_check_type_set, std::vector<DRCShape> drc_check_region_list,
                                             const ids::VerificationOptions* options, std::shared_ptr<std::vector<DRCShape>> shared_env_shapes)
{
  auto monitor = Monitor::create();
  DRCLOG.info(Loc::current(), "Starting...");
  auto* cache = options ? options->cluster_cache : nullptr;
  if (drc_env_shape_list.empty() && (!shared_env_shapes || shared_env_shapes->empty()) && drc_result_shape_list.empty()) {
    if (cache) {
      cache->reset();
    }
    DRCLOG.info(Loc::current(), "Completed", monitor ? monitor->getStatsInfo() : "");
    return {};
  }
  RVModel model_storage(std::move(drc_env_shape_list), std::move(drc_result_shape_list), std::move(drc_check_type_set), std::move(drc_check_region_list),
                        std::move(shared_env_shapes));
  // Allocate the cached model before clusters take pointers into it.
  auto retained = cache ? std::make_shared<RVModel>(std::move(model_storage)) : nullptr;
  RVModel& rv_model = retained ? *retained : model_storage;
  if (options) {
    rv_model.recordVerificationContext(DRCDM.getDatabaseRevision(), *options, cache != nullptr);
  }
  setRVComParam(rv_model);
  buildRVClusterList(rv_model, cache ? cache->get() : nullptr, options);
  verifyRVModel(rv_model, cache ? cache->get() : nullptr, options);
  buildViolationList(rv_model);
  // debugPlotRVModel(rv_model, "best");
  auto violations = std::move(rv_model.get_violation_list());
  if (cache) {
    *cache = std::move(retained);
  }
  DRCLOG.info(Loc::current(), "Completed", monitor ? monitor->getStatsInfo() : "");
  return violations;
}

// private

RuleValidator* RuleValidator::_rv_instance = nullptr;

void RuleValidator::setRVComParam(RVModel& rv_model)
{
  int32_t only_pitch = DRCDM.getOnlyPitch();
  int32_t cluster_size = ids::kRuleClusterPitchCount * only_pitch;
  int32_t expand_size = ids::kRuleClusterHaloPitchCount * only_pitch;
  for (const auto* shapes : {&rv_model.get_drc_env_shape_list(), &rv_model.get_drc_result_shape_list()}) {
    for (const auto& shape : *shapes) {
      expand_size = std::max(expand_size, shape.get_ndr_spacing());
    }
  }
  /**
   * cluster_size, expand_size
   */
  // clang-format off
  RVComParam rv_com_param(cluster_size, expand_size);
  // clang-format on
  DRCLOG.info(Loc::current(), "cluster_size: ", rv_com_param.get_cluster_size());
  DRCLOG.info(Loc::current(), "expand_size: ", rv_com_param.get_expand_size());
  rv_model.set_rv_com_param(rv_com_param);
}

void RuleValidator::buildRVClusterList(RVModel& rv_model, RVModel* previous, const ids::VerificationOptions* options)
{
  auto& rv_cluster_list = rv_model.get_rv_cluster_list();
  const int32_t cluster_size = rv_model.get_rv_com_param().get_cluster_size();
  const int32_t expand_size = rv_model.get_rv_com_param().get_expand_size();
  auto& env = rv_model.get_drc_env_shape_list();
  auto& result = rv_model.get_drc_result_shape_list();
  const auto& regions = rv_model.get_drc_check_region_list();
  for (DRCShape& drc_result_shape : result) {
    if (drc_result_shape.get_net_idx() < 0) {
      DRCLOG.error(Loc::current(), "The drc_result_shape_list exist idx < 0!");
    }
  }
  const bool parallel = env.size() + result.size() >= 16384 && !omp_in_parallel() && (!options || options->max_threads != 1);
  const int threads = options && options->max_threads > 0 ? options->max_threads : omp_get_max_threads();
  const PlanarRect empty(INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN);
  const auto bounds_of = [&](const auto& shapes) {
    PlanarRect bounds = empty;
    if (!parallel || shapes.size() < 8192) {
      for (const auto& shape : shapes) {
        ids::extendRegionBounds(bounds, shape.get_rect());
      }
      return bounds;
    }
    int32_t lx = INT32_MAX, ly = INT32_MAX, ux = INT32_MIN, uy = INT32_MIN;
#pragma omp parallel for schedule(static) num_threads(threads) reduction(min : lx, ly) reduction(max : ux, uy)
    for (size_t i = 0; i < shapes.size(); ++i) {
      lx = std::min(lx, shapes[i].get_ll_x());
      ly = std::min(ly, shapes[i].get_ll_y());
      ux = std::max(ux, shapes[i].get_ur_x());
      uy = std::max(uy, shapes[i].get_ur_y());
    }
    return PlanarRect(lx, ly, ux, uy);
  };
  PlanarRect bounding_box = empty;
  PlanarRect result_bounds = empty;
  const RVModel* env_source = options && options->env_cluster_cache ? options->env_cluster_cache->get() : nullptr;
  const auto shares_environment = [&](const RVModel* source) {
    return source && rv_model.get_shared_env_shapes() && rv_model.get_shared_env_shapes() == source->get_shared_env_shapes()
           && source->get_database_revision() == rv_model.get_database_revision();
  };
  if (regions.empty()) {
    const PlanarRect* cached_bounds = nullptr;
    for (const RVModel* source : {static_cast<const RVModel*>(previous), env_source}) {
      if (shares_environment(source) && !source->hasCheckRegions()) {
        cached_bounds = &source->get_env_bounds();
        break;
      }
    }
    if (options && options->env_bounds) {
      const auto& [lx, ly, ux, uy] = *options->env_bounds;
      rv_model.get_env_bounds() = PlanarRect(lx, ly, ux, uy);
    } else {
      rv_model.get_env_bounds() = cached_bounds ? *cached_bounds : bounds_of(env);
    }
    bounding_box = rv_model.get_env_bounds();
    if (result.empty()) {
      rv_model.get_cluster_bounds() = bounding_box;
      rv_model.clearActiveClusterRange();
      rv_cluster_list.clear();
      return;
    }
    result_bounds = bounds_of(result);
    ids::extendRegionBounds(bounding_box, result_bounds);
  } else {
    for (const auto& region : regions) {
      ids::extendRegionBounds(bounding_box, Utility::getEnlargedRect(region.get_rect(), expand_size));
    }
  }
  rv_model.get_cluster_bounds() = bounding_box;
  const int64_t offset_x = bounding_box.get_ll_x();
  const int64_t offset_y = bounding_box.get_ll_y();
  const int32_t grid_x_size = static_cast<int32_t>((bounding_box.get_ur_x() - offset_x) / cluster_size + 1);
  const int32_t grid_y_size = static_cast<int32_t>((bounding_box.get_ur_y() - offset_y) / cluster_size + 1);
  int32_t active_lx = 0;
  int32_t active_ly = 0;
  int32_t active_ux = grid_x_size - 1;
  int32_t active_uy = grid_y_size - 1;
  if (regions.empty()) {
    const int64_t dx_lo = static_cast<int64_t>(result_bounds.get_ll_x()) - offset_x;
    const int64_t dx_hi = static_cast<int64_t>(result_bounds.get_ur_x()) - offset_x;
    const int64_t dy_lo = static_cast<int64_t>(result_bounds.get_ll_y()) - offset_y;
    const int64_t dy_hi = static_cast<int64_t>(result_bounds.get_ur_y()) - offset_y;
    active_lx = std::clamp<int32_t>(dx_lo > 0 ? static_cast<int32_t>((dx_lo - 1) / cluster_size) : 0, 0, grid_x_size - 1);
    active_ly = std::clamp<int32_t>(dy_lo > 0 ? static_cast<int32_t>((dy_lo - 1) / cluster_size) : 0, 0, grid_y_size - 1);
    active_ux = std::clamp<int32_t>(static_cast<int32_t>(dx_hi / cluster_size), 0, grid_x_size - 1);
    active_uy = std::clamp<int32_t>(static_cast<int32_t>(dy_hi / cluster_size), 0, grid_y_size - 1);
  }
  rv_model.setActiveClusterRange(active_lx, active_ly, active_ux, active_uy);
  const size_t active_x_size = static_cast<size_t>(rv_model.getActiveClusterXSize());
  const size_t active_y_size = static_cast<size_t>(rv_model.getActiveClusterYSize());
  const auto local_index = [&](int32_t gx, int32_t gy) {
    return static_cast<size_t>(gx - active_lx) + static_cast<size_t>(gy - active_ly) * active_x_size;
  };
  const auto compatible_bins = [&](const RVModel* source) {
    if (!shares_environment(source) || source->get_cluster_bounds() != bounding_box || source->get_rv_com_param().get_cluster_size() != cluster_size
        || source->get_rv_com_param().get_expand_size() != expand_size || !rv_model.hasSameRegionFilter(*source)
        || !source->containsClusterRange(active_lx, active_ly, active_ux, active_uy)) {
      return false;
    }
    for (int32_t gy = active_ly; gy <= active_uy; ++gy) {
      for (int32_t gx = active_lx; gx <= active_ux; ++gx) {
        const RVCluster* cluster = source->findCluster(gx, gy);
        if (!cluster || !cluster->get_shared_env_shapes()) {
          return false;
        }
      }
    }
    return true;
  };
  const RVModel* env_bins = compatible_bins(previous) ? previous : (compatible_bins(env_source) ? env_source : nullptr);
  const auto grid_edge = [cluster_size](int64_t offset, int64_t index) {
    const int64_t coord = offset + index * cluster_size;
    return static_cast<int32_t>(std::clamp<int64_t>(coord, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()));
  };
  rv_cluster_list.resize(active_x_size * active_y_size);
  for (int32_t gy = active_ly; gy <= active_uy; ++gy) {
    for (int32_t gx = active_lx; gx <= active_ux; ++gx) {
      RVCluster& rv_cluster = rv_cluster_list[local_index(gx, gy)];
      rv_cluster.set_cluster_idx(static_cast<int32_t>(static_cast<int64_t>(gx) + static_cast<int64_t>(gy) * grid_x_size));
      rv_cluster.get_cluster_rect_list().emplace_back(grid_edge(offset_x, gx), grid_edge(offset_y, gy), grid_edge(offset_x, gx + 1),
                                                      grid_edge(offset_y, gy + 1));
      rv_cluster.set_rv_com_param(&rv_model.get_rv_com_param());
      if (env_bins) {
        rv_cluster.set_shared_env_shapes(env_bins->findCluster(gx, gy)->get_shared_env_shapes());
      }
    }
  }
  const auto visit_bins = [&](const DRCShape& shape, auto visit) {
    const PlanarRect enlarged = Utility::getEnlargedRect(shape.get_rect(), expand_size);
    if (!Utility::isClosedOverlap(enlarged, bounding_box)) {
      return;
    }
    const auto rect = Utility::getRegularRect(enlarged, bounding_box);
    const int32_t lx = std::max(active_lx, static_cast<int32_t>((rect.get_ll_x() - offset_x) / cluster_size));
    const int32_t ly = std::max(active_ly, static_cast<int32_t>((rect.get_ll_y() - offset_y) / cluster_size));
    const int32_t ux = std::min(active_ux, static_cast<int32_t>((rect.get_ur_x() - offset_x) / cluster_size));
    const int32_t uy = std::min(active_uy, static_cast<int32_t>((rect.get_ur_y() - offset_y) / cluster_size));
    if (lx > ux || ly > uy) {
      return;
    }
    for (int32_t x = lx; x <= ux; ++x) {
      for (int32_t y = ly; y <= uy; ++y) {
        visit(local_index(x, y));
      }
    }
  };
  const auto bin = [&](auto& shapes, auto shape_list) {
    if (!parallel || shapes.size() < 8192 || threads == 1) {
      for (auto& shape : shapes) {
        visit_bins(shape, [&](size_t idx) { shape_list(rv_cluster_list[idx]).push_back(&shape); });
      }
      return;
    }
    // Give each worker disjoint per-cluster slices and preserve input order across slices.
    const size_t clusters = rv_cluster_list.size();
    const size_t ranges = std::min<size_t>(threads, (shapes.size() + 4095) / 4096);
    std::vector<size_t> offsets(ranges * clusters);
#pragma omp parallel num_threads(ranges)
    {
#pragma omp for schedule(static)
      for (size_t range = 0; range < ranges; ++range) {
        auto* counts = offsets.data() + range * clusters;
        for (size_t i = shapes.size() * range / ranges; i < shapes.size() * (range + 1) / ranges; ++i) {
          visit_bins(shapes[i], [&](size_t idx) { ++counts[idx]; });
        }
      }
#pragma omp for schedule(static)
      for (size_t idx = 0; idx < clusters; ++idx) {
        size_t count = 0;
        for (size_t range = 0; range < ranges; ++range) {
          auto& offset = offsets[range * clusters + idx];
          const size_t next = count + offset;
          offset = count;
          count = next;
        }
        shape_list(rv_cluster_list[idx]).resize(count);
      }
#pragma omp for schedule(static)
      for (size_t range = 0; range < ranges; ++range) {
        auto* cursors = offsets.data() + range * clusters;
        for (size_t i = shapes.size() * range / ranges; i < shapes.size() * (range + 1) / ranges; ++i) {
          visit_bins(shapes[i], [&](size_t idx) { shape_list(rv_cluster_list[idx])[cursors[idx]++] = &shapes[i]; });
        }
      }
    }
  };
  if (!env_bins) {
    bin(env, [](RVCluster& cluster) -> auto& { return cluster.get_mutable_env_shape_list(); });
  }
  bin(result, [](RVCluster& cluster) -> auto& { return cluster.get_drc_result_shape_list(); });
  for (RVCluster& rv_cluster : rv_cluster_list) {
    rv_cluster.set_drc_check_type_set(&rv_model.get_drc_check_type_set());
    rv_cluster.set_drc_check_region_list(&rv_model.get_drc_check_region_list());
  }
}

void RuleValidator::verifyRVModel(RVModel& rv_model, RVModel* previous, const ids::VerificationOptions* options)
{
  auto monitor = Monitor::create();
  DRCLOG.info(Loc::current(), "Starting...");
  auto& clusters = rv_model.get_rv_cluster_list();
  const auto covers_check_types = [](const std::set<ViolationType>& old_types, const std::set<ViolationType>& curr_types) {
    return old_types.empty() || (!curr_types.empty() && std::ranges::includes(old_types, curr_types));
  };
  const RVModel* env_source = options && options->env_cluster_cache ? options->env_cluster_cache->get() : nullptr;
  const auto can_reuse_from = [&](const RVModel* source) {
    return source && covers_check_types(source->get_drc_check_type_set(), rv_model.get_drc_check_type_set())
           && source->hasSameVerificationContext(rv_model);
  };
  const RVModel* reuse_source = can_reuse_from(previous) ? previous : (can_reuse_from(env_source) ? env_source : nullptr);
  const bool exact_types = reuse_source && reuse_source->get_drc_check_type_set() == rv_model.get_drc_check_type_set();
  const auto* previous_clusters = reuse_source ? &reuse_source->get_rv_cluster_list() : nullptr;
  const bool same_grid = reuse_source && reuse_source->get_cluster_bounds() == rv_model.get_cluster_bounds()
                         && reuse_source->get_rv_com_param().get_cluster_size() == rv_model.get_rv_com_param().get_cluster_size();
  std::optional<ids::RuleRegionFilter<PlanarRect>> filter;
  const auto& regions = rv_model.get_drc_check_region_list();
  if (!regions.empty()) {
    const int32_t expand_size = rv_model.get_rv_com_param().get_expand_size();
    filter.emplace(regions.size());
    for (const DRCShape& region : regions) {
      const int32_t layer = region.get_layer_idx();
      filter->add(DRCUTIL.getEnlargedRect(region.get_rect(), expand_size), layer, DRCDM.getAdjacentCutLayerIdxList(layer));
    }
    filter->buildIndex();
  }
  const auto verify_cluster = [&](size_t idx) {
    RVCluster& cluster = clusters[idx];
    const bool env_already_filtered = bool(cluster.get_shared_env_shapes());
    buildRVCluster(cluster, filter ? &*filter : nullptr, env_already_filtered);
    if (!env_already_filtered && rv_model.get_env_cache_key() != 0) {
      cluster.shareEnvironment();
    }
    const RVCluster* old_cluster = nullptr;
    if (same_grid) {
      const auto [gx, gy] = rv_model.getClusterGridCoord(idx);
      old_cluster = reuse_source->findCluster(gx, gy);
    } else if (previous_clusters && idx < previous_clusters->size()) {
      old_cluster = &(*previous_clusters)[idx];
    }
    if (old_cluster) {
      const RVCluster& old = *old_cluster;
      // Compare all ordered shapes because removed geometry and unreported nets can affect cached violations.
      if (cluster.get_cluster_rect_list() == old.get_cluster_rect_list()
          && ((cluster.get_shared_env_shapes() && cluster.get_shared_env_shapes() == old.get_shared_env_shapes())
              || std::ranges::equal(cluster.get_drc_env_shape_list(), old.get_drc_env_shape_list(), sameShape))) {
        if (std::ranges::equal(cluster.get_drc_result_shape_list(), old.get_drc_result_shape_list(), sameShape)) {
          if (exact_types) {
            cluster.set_violation_list(old.get_violation_list());
            if (options && options->cluster_cache) {
              cluster.shareCachedViolations(old);
            }
          } else {
            auto& out = cluster.get_violation_list();
            for (const Violation& violation : old.get_violation_list()) {
              if (isRequested(cluster, violation.get_violation_type())) {
                out.push_back(violation);
              }
            }
            if (options && options->cluster_cache && old.getCachedViolations()) {
              copyCachedViolations(*old.getCachedViolations(), &cluster.createCachedViolations(), out, nullptr, false,
                                   [&](ViolationType type) { return isRequested(cluster, type); });
            }
          }
          return;
        }
        if (old.getCachedViolations() && needVerifying(cluster)) {
          if (const auto dirty = selectDirtyLayers(cluster, old)) {
            RVLayerSelection verify_sel = *dirty;
            if (const auto cold = selectColdLayers(cluster)) {
              verify_sel.routing &= cold->routing;
              verify_sel.cut &= cold->cut;
              verify_sel.cut_with_routing &= cold->cut_with_routing;
              verify_sel.prepare_routing &= cold->prepare_routing;
              verify_sel.prepare_cut &= cold->prepare_cut;
              if (dirty->cut && cold->cut && needVerifying(cluster, ViolationType::kDifferentLayerCutSpacing)) {
                verify_sel.cut |= cold->cut;
                verify_sel.prepare_cut |= cold->prepare_cut;
              }
            }
            buildViolationList(cluster, options, &old, &verify_sel, &*dirty, exact_types);
            return;
          }
        }
      }
    }
    if (needVerifying(cluster)) {
      const auto selection = selectColdLayers(cluster);
      buildViolationList(cluster, options, nullptr, selection ? &*selection : nullptr);
    }
  };
  if ((options && options->max_threads == 1) || clusters.size() <= 1) {
    for (size_t idx = 0; idx < clusters.size(); ++idx) {
      verify_cluster(idx);
    }
  } else if (options && options->max_threads > 1) {
    const int num_threads = std::min<int>(options->max_threads, static_cast<int>(clusters.size()));
#pragma omp parallel for schedule(dynamic) num_threads(num_threads)
    for (size_t idx = 0; idx < clusters.size(); ++idx) {
      verify_cluster(idx);
    }
  } else {
#pragma omp parallel for schedule(dynamic)
    for (size_t idx = 0; idx < clusters.size(); ++idx) {
      verify_cluster(idx);
    }
  }
  DRCLOG.info(Loc::current(), "Completed", monitor ? monitor->getStatsInfo() : "");
}

void RuleValidator::buildRVCluster(RVCluster& rv_cluster, const ids::RuleRegionFilter<PlanarRect>* filter, bool env_already_filtered)
{
  if (!filter) {
    return;
  }

  // Each cluster receives a shape once in model order, which filtering must preserve.
  const auto outside_regions = [&](const DRCShape* shape) {
    return !filter->matches(shape->get_rect(), shape->get_is_routing(), shape->get_layer_idx(),
                           [](const PlanarRect& a, const PlanarRect& b) { return DRCUTIL.isClosedOverlap(a, b); });
  };
  if (!env_already_filtered) {
    std::erase_if(rv_cluster.get_mutable_env_shape_list(), outside_regions);
  }
  std::erase_if(rv_cluster.get_drc_result_shape_list(), outside_regions);
}

bool RuleValidator::needVerifying(RVCluster& rv_cluster)
{
  if (rv_cluster.get_drc_result_shape_list().empty()) {
    return false;
  }
  for (DRCShape* drc_result_shape : rv_cluster.get_drc_result_shape_list()) {
    for (PlanarRect& cluster_rect : rv_cluster.get_cluster_rect_list()) {
      if (DRCUTIL.isClosedOverlap(cluster_rect, drc_result_shape->get_rect())) {
        return true;
      }
    }
  }
  return false;
}

namespace {

bool collectLayers(const std::vector<DRCShape*>& shapes, uint64_t& routing, uint64_t& cut)
{
  for (const auto* shape : shapes) {
    const uint64_t bit = layerBit(shape->get_layer_idx());
    if (!bit) {
      return false;
    }
    (shape->get_is_routing() ? routing : cut) |= bit;
  }
  return true;
}

}  // namespace

std::optional<RVLayerSelection> RuleValidator::selectColdLayers(RVCluster& cluster)
{
  for (const auto type : {ViolationType::kAdjacentCutSpacing, ViolationType::kCornerFillSpacing, ViolationType::kCornerSpacing,
                          ViolationType::kCutEOLSpacing, ViolationType::kEnclosureEdge, ViolationType::kEnclosureParallel,
                          ViolationType::kMaxViaStack, ViolationType::kMinHole, ViolationType::kMinStep, ViolationType::kNotchSpacing}) {
    if (needVerifying(cluster, type)) {
      return {};
    }
  }

  RVLayerSelection selection;
  if (!collectLayers(cluster.get_drc_result_shape_list(), selection.routing, selection.cut)) {
    return {};
  }
  uint64_t routing_layers = selection.routing, cut_layers = selection.cut;
  if (!collectLayers(cluster.get_drc_env_shape_list(), routing_layers, cut_layers)) {
    return {};
  }
  return expandLayerSelection(cluster, selection, routing_layers, cut_layers, cut_layers);
}

std::optional<RVLayerSelection> RuleValidator::selectDirtyLayers(RVCluster& cluster, const RVCluster& old)
{
  const auto& old_results = old.get_drc_result_shape_list();
  const auto& results = cluster.get_drc_result_shape_list();
  const auto& env = cluster.get_drc_env_shape_list();
  uint64_t routing_layers = 0, cut_layers = 0, old_cut_layers = 0;
  uint64_t unused_routing = 0;
  if (!collectLayers(env, routing_layers, cut_layers)) {
    return {};
  }
  old_cut_layers = cut_layers;
  if (!collectLayers(results, routing_layers, cut_layers) || !collectLayers(old_results, unused_routing, old_cut_layers)) {
    return {};
  }

  const auto group = [](const auto* shape) { return shape->get_layer_idx() + (shape->get_is_routing() ? 0 : 64); };
  std::array<size_t, 129> ends{};
  for (const auto* shape : old_results) {
    ++ends[group(shape) + 1];
  }
  std::partial_sum(ends.begin(), ends.end(), ends.begin());
  auto cursors = ends;
  std::vector<const DRCShape*> grouped_old(old_results.size());
  for (const auto* shape : old_results) {
    grouped_old[cursors[group(shape)]++] = shape;
  }
  cursors = ends;
  RVLayerSelection selection;
  const auto mark_dirty = [&](int32_t bucket) { (bucket < 64 ? selection.routing : selection.cut) |= layerBit(bucket % 64); };
  for (const auto* shape : results) {
    const auto bucket = group(shape);
    auto& cursor = cursors[bucket];
    if (cursor == ends[bucket + 1] || !sameShape(shape, grouped_old[cursor])) {
      mark_dirty(bucket);
    }
    if (cursor < ends[bucket + 1]) {
      ++cursor;
    }
  }
  for (size_t bucket = 0; bucket + 1 < ends.size(); ++bucket) {
    if (cursors[bucket] != ends[bucket + 1]) {
      mark_dirty(static_cast<int32_t>(bucket));
    }
  }

  return expandLayerSelection(cluster, selection, routing_layers, cut_layers, old_cut_layers);
}

std::optional<RVLayerSelection> RuleValidator::expandLayerSelection(RVCluster& cluster, RVLayerSelection selection, uint64_t routing_layers,
                                                                   uint64_t cut_layers, uint64_t old_cut_layers)
{
  const bool edge = needVerifying(cluster, ViolationType::kEnclosureEdge);
  const bool cut_eol = needVerifying(cluster, ViolationType::kCutEOLSpacing);
  const bool cut_with_routing = edge || cut_eol || needVerifying(cluster, ViolationType::kEnclosure)
                                || needVerifying(cluster, ViolationType::kEnclosureParallel) || needVerifying(cluster, ViolationType::kMinimumCut);
  const bool eol = needVerifying(cluster, ViolationType::kEndOfLineSpacing);
  const bool cut_as_routing = needVerifying(cluster, ViolationType::kOutOfDie) || needVerifying(cluster, ViolationType::kOffGridOrWrongWay);
  const bool all_cuts = selection.cut && (needVerifying(cluster, ViolationType::kDifferentLayerCutSpacing)
                                         || needVerifying(cluster, ViolationType::kMaxViaStack));
  const auto& database_cut_map = DRCDM.getDatabase().get_cut_to_adjacent_routing_map();
  std::array<uint64_t, 64> adjacent_routing{};
  uint64_t edge_width_context = 0, seen_cut_eol_upper = 0;
  bool valid = true;
  const uint64_t geometry_dirty_routing = selection.routing;
  forEachLayer(old_cut_layers | cut_layers, [&](int32_t cut_layer) {
    const auto bit = layerBit(cut_layer);
    const auto found = database_cut_map.find(cut_layer);
    if (found == database_cut_map.end() || found->second.empty()) {
      valid = false;
      return;
    }
    const auto& adjacent = found->second;
    for (int32_t routing_layer : adjacent) {
      const auto routing_bit = layerBit(routing_layer);
      valid &= routing_bit != 0;
      adjacent_routing[cut_layer] |= routing_bit;
    }
    if (cut_as_routing && (selection.cut & bit)) {
      selection.routing |= layerBit(*std::min_element(adjacent.begin(), adjacent.end()));
    }
    if (cut_with_routing && ((selection.cut & bit) || (geometry_dirty_routing & adjacent_routing[cut_layer]))) {
      selection.cut_with_routing |= bit;
    }
    if (edge && ((old_cut_layers ^ cut_layers) & bit)) {
      edge_width_context |= adjacent_routing[cut_layer];
    }
    if (cut_eol) {
      const auto upper = layerBit(*std::max_element(adjacent.begin(), adjacent.end()));
      valid &= !(seen_cut_eol_upper & upper);
      seen_cut_eol_upper |= upper;
    }
  });
  if (!valid) {
    return {};
  }

  auto& routing = DRCDM.getDatabase().get_routing_layer_list();
  if (eol) {
    forEachLayer(routing_layers, [&](int32_t layer) {
      if (!std::ranges::any_of(routing[layer].get_end_of_line_spacing_rule_list(), [](const auto& rule) { return rule.has_enclose_cut; })) {
        return;
      }
      const auto& adjacent = DRCDM.getAdjacentCutLayerIdxList(layer);
      if (adjacent.empty()) {
        valid = false;
        return;
      }
      const auto bit = layerBit(*std::min_element(adjacent.begin(), adjacent.end()));
      valid &= bit != 0;
      if (selection.cut & bit) {
        selection.routing |= layerBit(layer);
      }
      if (selection.routing & layerBit(layer)) {
        selection.prepare_cut |= bit;
      }
    });
  }
  if (!valid) {
    return {};
  }
  selection.prepare_routing = selection.routing;
  forEachLayer(old_cut_layers | cut_layers, [&](int32_t layer) {
    const auto bit = layerBit(layer);
    if (adjacent_routing[layer] & edge_width_context) {
      selection.cut_with_routing |= bit;
    }
    if ((selection.cut_with_routing & bit) && (cut_layers & bit)) {
      selection.prepare_routing |= adjacent_routing[layer];
    }
  });
  selection.prepare_cut |= selection.cut | selection.cut_with_routing | (all_cuts ? cut_layers : 0);
  if (edge && selection.cut_with_routing) {
    forEachLayer(cut_layers, [&](int32_t layer) {
      if (adjacent_routing[layer] & selection.prepare_routing) {
        selection.prepare_cut |= layerBit(layer);
      }
    });
  }
  if ((routing_layers & ~selection.prepare_routing) == 0 && (cut_layers & ~selection.prepare_cut) == 0) {
    return {};
  }
  return selection;
}

void RuleValidator::buildViolationList(RVCluster& rv_cluster, const ids::VerificationOptions* options, const RVCluster* old,
                                       const RVLayerSelection* selection, const RVLayerSelection* dirty_selection, bool exact_check_types)
{
  auto* cached = options && options->cluster_cache ? &rv_cluster.createCachedViolations() : nullptr;
  const RVLayerSelection* dirty = dirty_selection ? dirty_selection : selection;
  const auto copy_reused = [&] {
    if (old && dirty) {
      copyCachedViolations(*old->getCachedViolations(), cached, rv_cluster.get_violation_list(), dirty, exact_check_types,
                           [&](ViolationType type) { return isRequested(rv_cluster, type); });
    }
  };
  if (cached) {
    copy_reused();
  }
  rv_cluster.setLayerSelection(selection);
  prepareRVCluster(rv_cluster, options, selection);
  verifyRVCluster(rv_cluster, cached, selection);
  rv_cluster.setLayerSelection(nullptr);
  if (!cached) {
    copy_reused();
  }

  // destroy cluster cache after verify
  rv_cluster.get_layer_data().clear();

  processRVCluster(rv_cluster);
}


void RuleValidator::prepareRVCluster(RVCluster& rv_cluster, const ids::VerificationOptions* options, const RVLayerSelection* selection)
{
  const std::set<ViolationType>& check_type_set = *rv_cluster.get_drc_check_type_set();
  const bool need_polygon_only = check_type_set.size() == 1 && check_type_set.contains(ViolationType::kMinimumArea);
  const bool need_metal_short = needVerifying(rv_cluster, ViolationType::kMetalShort);
  std::map<int32_t, RVLayerData>& layer_data = rv_cluster.get_layer_data();
  layer_data.clear();
  std::map<int32_t, MetalShortInputs> metal_short_inputs;
  const auto needs_layer_data = [&](const DRCShape* shape) {
    if (selection && !((shape->get_is_routing() ? selection->prepare_routing : selection->prepare_cut) & layerBit(shape->get_layer_idx()))) {
      return false;
    }
    return !need_polygon_only || !options
           || ((options->minimum_area_net < 0 || shape->get_net_idx() == options->minimum_area_net)
               && (!options->minimum_area_layers || options->minimum_area_layers->contains(shape->get_layer_idx())));
  };
  for (DRCShape* drc_shape : rv_cluster.get_drc_env_shape_list()) {
    if (needs_layer_data(drc_shape)) {
      addShapeToLayerData(layer_data, drc_shape, true);
    }
  }
  for (DRCShape* drc_shape : rv_cluster.get_drc_result_shape_list()) {
    if (needs_layer_data(drc_shape)) {
      addShapeToLayerData(layer_data, drc_shape, false);
    }
  }

  if (need_metal_short && std::ranges::any_of(layer_data, [](const auto& entry) { return entry.second.has_obs_shapes; })) {
    const auto& results = rv_cluster.get_drc_result_shape_list();
    for (const auto* shapes : {&rv_cluster.get_drc_env_shape_list(), &results}) {
      for (const DRCShape* shape : *shapes) {
        if (!shape->get_is_routing() || !needs_layer_data(shape)) {
          continue;
        }
        const auto& layer = layer_data.at(shape->get_layer_idx());
        if (!layer.has_obs_shapes) {
          continue;
        }
        if (shape->get_is_obs()) {
          metal_short_inputs[shape->get_layer_idx()].obs_rects.push_back(DRCUTIL.convertToGTLRectInt(shape->get_rect()));
        } else if (layer.nets.at(shape->get_net_idx()).has_obs) {
          auto& mixed_metal = metal_short_inputs[shape->get_layer_idx()].mixed_metal[shape->get_net_idx()];
          mixed_metal.push_back(DRCUTIL.convertToGTLRectInt(shape->get_rect()));
        }
      }
    }
  }

  // Each layer owns flat geometry pools and the indexes that refer to them.
  RectUnion rect_union;
  std::vector<UnionRect> union_rects;
  for (auto& layer_entry : layer_data) {
    RVLayerData& rv_layer_data = layer_entry.second;
    size_t env_rect_count = 0;
    for (const auto& [net_idx, routing_net] : rv_layer_data.nets) {
      (void) net_idx;
      env_rect_count += routing_net.env_rect_list.size();
    }
    std::vector<std::pair<GTLRectInt, int32_t>> env_rect_rtree_inputs;
    env_rect_rtree_inputs.reserve(env_rect_count);
    for (auto& [net_idx, routing_net] : rv_layer_data.nets) {
      prepareRoutingNet(net_idx, routing_net, rv_layer_data, env_rect_rtree_inputs, need_polygon_only, need_metal_short, rect_union,
                        union_rects);
    }
    if (!need_polygon_only) {
      buildLayerSpatialIndexes(rv_layer_data, std::move(env_rect_rtree_inputs));
    }
    if (auto inputs = metal_short_inputs.find(layer_entry.first); inputs != metal_short_inputs.end()) {
      buildMetalShortSpatialIndexes(rv_layer_data, inputs->second, rect_union, union_rects);
    }
  }
}

void RuleValidator::verifyRVCluster(RVCluster& rv_cluster, CachedViolations* cached, const RVLayerSelection* selection)
{
  using Rule = std::pair<ViolationType, void (RuleValidator::*)(RVCluster&)>;
  static constexpr Rule routing_rules[] = {{ViolationType::kCornerFillSpacing, &RuleValidator::verifyCornerFillSpacing},
                                           {ViolationType::kCornerSpacing, &RuleValidator::verifyCornerSpacing},
                                           {ViolationType::kEndOfLineSpacing, &RuleValidator::verifyEndOfLineSpacing},
                                           {ViolationType::kFloatingPatch, &RuleValidator::verifyFloatingPatch},
                                           {ViolationType::kJogToJogSpacing, &RuleValidator::verifyJogToJogSpacing},
                                           {ViolationType::kMaximumWidth, &RuleValidator::verifyMaximumWidth},
                                           {ViolationType::kMetalShort, &RuleValidator::verifyMetalShort},
                                           {ViolationType::kMinHole, &RuleValidator::verifyMinHole},
                                           {ViolationType::kMinimumArea, &RuleValidator::verifyMinimumArea},
                                           {ViolationType::kMinimumWidth, &RuleValidator::verifyMinimumWidth},
                                           {ViolationType::kMinStep, &RuleValidator::verifyMinStep},
                                           {ViolationType::kNonsufficientMetalOverlap, &RuleValidator::verifyNonsufficientMetalOverlap},
                                           {ViolationType::kNotchSpacing, &RuleValidator::verifyNotchSpacing},
                                           {ViolationType::kOffGridOrWrongWay, &RuleValidator::verifyOffGridOrWrongWay},
                                           {ViolationType::kOutOfDie, &RuleValidator::verifyOutOfDie},
                                           {ViolationType::kParallelRunLengthSpacing, &RuleValidator::verifyParallelRunLengthSpacing}};
  static constexpr Rule cut_rules[] = {{ViolationType::kAdjacentCutSpacing, &RuleValidator::verifyAdjacentCutSpacing},
                                       {ViolationType::kCutShort, &RuleValidator::verifyCutShort},
                                       {ViolationType::kSameLayerCutSpacing, &RuleValidator::verifySameLayerCutSpacing}};
  static constexpr Rule cut_with_routing_rules[] = {{ViolationType::kCutEOLSpacing, &RuleValidator::verifyCutEOLSpacing},
                                                    {ViolationType::kEnclosure, &RuleValidator::verifyEnclosure},
                                                    {ViolationType::kEnclosureEdge, &RuleValidator::verifyEnclosureEdge},
                                                    {ViolationType::kEnclosureParallel, &RuleValidator::verifyEnclosureParallel},
                                                    {ViolationType::kMinimumCut, &RuleValidator::verifyMinimumCut}};
  const auto run = [&](Rule rule) {
    if (needVerifying(rv_cluster, rule.first)) {
      (this->*rule.second)(rv_cluster);
    }
  };
  auto& violations = rv_cluster.get_violation_list();
  if (!selection || selection->routing) {
    for (Rule rule : routing_rules) {
      run(rule);
    }
    if (cached) {
      for (auto& violation : violations) {
        cached->routing[violation.get_layer_idx()].push_back(std::move(violation));
      }
      violations.clear();
    }
  }
  if (!selection || selection->cut) {
    for (Rule rule : cut_rules) {
      run(rule);
    }
    run({ViolationType::kDifferentLayerCutSpacing, &RuleValidator::verifyDifferentLayerCutSpacing});
    if (cached) {
      cached->diff_layer_cut = std::exchange(violations, {});
    }
    run({ViolationType::kMaxViaStack, &RuleValidator::verifyMaxViaStack});
    if (cached) {
      cached->max_via_stack = std::exchange(violations, {});
    }
  }
  if (!selection || selection->cut_with_routing) {
    for (Rule rule : cut_with_routing_rules) {
      run(rule);
    }
  }
  if (cached) {
    const auto append = [&](const auto& bucket) { violations.insert(violations.end(), bucket.begin(), bucket.end()); };
    for (const auto& [layer, bucket] : cached->routing) {
      append(bucket);
    }
    for (const auto& [layer, bucket] : cached->cut) {
      append(bucket);
    }
    append(cached->diff_layer_cut);
    append(cached->max_via_stack);
  }
}

bool RuleValidator::needVerifying(RVCluster& rv_cluster, ViolationType violation_type)
{
  std::set<ViolationType>& exist_rule_set = DRCDM.getDatabase().get_exist_rule_set();

  std::set<ViolationType>* drc_check_type_set = rv_cluster.get_drc_check_type_set();

  if (!drc_check_type_set->empty() && !drc_check_type_set->contains(violation_type)) {
    return false;
  }
  if (exist_rule_set.contains(violation_type)) {
    return true;
  }
  // An NDR may be the only spacing rule in a minimal technology.
  return violation_type == ViolationType::kParallelRunLengthSpacing
         && std::ranges::any_of(rv_cluster.get_layer_data(), [](const auto& layer) { return !layer.second.ndr_shapes.empty(); });
}

void RuleValidator::processRVCluster(RVCluster& rv_cluster)
{
  std::vector<Violation> new_violation_list;
  for (Violation& violation : rv_cluster.get_violation_list()) {
    bool has_overlap = false;
    for (PlanarRect& cluster_rect : rv_cluster.get_cluster_rect_list()) {
      if (DRCUTIL.isClosedOverlap(cluster_rect, violation.get_rect())) {
        has_overlap = true;
        break;
      }
    }
    if (!has_overlap) {
      continue;
    }
    new_violation_list.push_back(violation);
  }
  std::sort(new_violation_list.begin(), new_violation_list.end(), CmpViolation());
  new_violation_list.erase(std::unique(new_violation_list.begin(), new_violation_list.end()), new_violation_list.end());
  rv_cluster.set_violation_list(new_violation_list);
}

void RuleValidator::buildViolationList(RVModel& rv_model)
{
  std::vector<Violation>& violation_list = rv_model.get_violation_list();
  // A small polygon extending outside its cluster can be a fragment of a larger
  // connected polygon. Recheck just those layer/net pairs against the full model,
  // keeping the per-cluster cache local even when a remote segment changes.
  using LayerNet = std::pair<int32_t, int32_t>;
  std::map<LayerNet, std::vector<PlanarRect>> fragments;
  for (const RVCluster& cluster : rv_model.get_rv_cluster_list()) {
    for (const Violation& violation : cluster.get_violation_list()) {
      if (violation.get_violation_type() == ViolationType::kMinimumArea
          && !std::ranges::any_of(cluster.get_cluster_rect_list(),
                                 [&](const PlanarRect& rect) { return Utility::isInside(rect, violation.get_rect()); })) {
        fragments[{violation.get_layer_idx(), *violation.get_violation_net_set().begin()}].push_back(violation.get_rect());
      } else {
        violation_list.push_back(violation);
      }
    }
  }
  if (!fragments.empty()) {
    RVCluster complete;
    std::set<ViolationType> checks{ViolationType::kMinimumArea};
    complete.set_drc_check_type_set(&checks);
    const auto collect = [&](auto& shapes, auto& selected) {
      for (auto& shape : shapes) {
        if (shape.get_is_routing() && fragments.contains({shape.get_layer_idx(), shape.get_net_idx()})) {
          selected.push_back(&shape);
        }
      }
    };
    collect(rv_model.get_drc_env_shape_list(), complete.get_mutable_env_shape_list());
    collect(rv_model.get_drc_result_shape_list(), complete.get_drc_result_shape_list());
    prepareRVCluster(complete, nullptr, nullptr);
    verifyMinimumArea(complete);
    for (const Violation& violation : complete.get_violation_list()) {
      // A net can also contain disconnected polygons outside the checked region.
      const auto& boxes = fragments.at({violation.get_layer_idx(), *violation.get_violation_net_set().begin()});
      if (std::ranges::any_of(boxes, [&](const PlanarRect& box) { return Utility::isInside(violation.get_rect(), box); })) {
        violation_list.push_back(violation);
      }
    }
  }
  std::sort(violation_list.begin(), violation_list.end(), CmpViolation());
  violation_list.erase(std::unique(violation_list.begin(), violation_list.end()), violation_list.end());
}


#if 1  // debug

void RuleValidator::debugPlotRVModel(RVModel& rv_model, std::string flag)
{
  Die& die = DRCDM.getDatabase().get_die();
  std::string& rv_temp_directory_path = DRCDM.getConfig().rv_temp_directory_path;

  GPGDS gp_gds;

  GPStruct base_region_struct("base_region");
  GPBoundary gp_boundary;
  gp_boundary.set_layer_idx(0);
  gp_boundary.set_data_type(0);
  gp_boundary.set_rect(die);
  base_region_struct.push(gp_boundary);
  gp_gds.addStruct(base_region_struct);

  for (DRCShape& drc_env_shape : rv_model.get_drc_env_shape_list()) {
    GPStruct drc_env_shape_struct(DRCUTIL.getString("drc_env_shape(net_", drc_env_shape.get_net_idx(), ")"));
    GPBoundary gp_boundary;
    gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kEnvShape));
    gp_boundary.set_rect(drc_env_shape.get_rect());
    if (drc_env_shape.get_is_routing()) {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByRouting(drc_env_shape.get_layer_idx()));
    } else {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByCut(drc_env_shape.get_layer_idx()));
    }
    drc_env_shape_struct.push(gp_boundary);
    gp_gds.addStruct(drc_env_shape_struct);
  }

  for (DRCShape& drc_result_shape : rv_model.get_drc_result_shape_list()) {
    GPStruct drc_result_shape_struct(DRCUTIL.getString("drc_result_shape(net_", drc_result_shape.get_net_idx(), ")"));
    GPBoundary gp_boundary;
    gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kResultShape));
    gp_boundary.set_rect(drc_result_shape.get_rect());
    if (drc_result_shape.get_is_routing()) {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByRouting(drc_result_shape.get_layer_idx()));
    } else {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByCut(drc_result_shape.get_layer_idx()));
    }
    drc_result_shape_struct.push(gp_boundary);
    gp_gds.addStruct(drc_result_shape_struct);
  }

  for (Violation& violation : rv_model.get_violation_list()) {
    std::string net_idx_name = DRCUTIL.getString("net");
    for (int32_t violation_net_idx : violation.get_violation_net_set()) {
      net_idx_name = DRCUTIL.getString(net_idx_name, ",", violation_net_idx);
    }
    GPStruct violation_struct(DRCUTIL.getString("violation(", net_idx_name, ")(rs,", violation.get_required_size(), ")"));
    GPBoundary gp_boundary;
    gp_boundary.set_data_type(static_cast<int32_t>(DRCGP.convertGPDataType(violation.get_violation_type())));
    gp_boundary.set_rect(violation.get_rect());
    if (violation.get_is_routing()) {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByRouting(violation.get_layer_idx()));
    } else {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByCut(violation.get_layer_idx()));
    }
    violation_struct.push(gp_boundary);
    gp_gds.addStruct(violation_struct);
  }

  std::string gds_file_path = DRCUTIL.getString(rv_temp_directory_path, flag, "_rv_model.gds");
  DRCGP.plot(gp_gds, gds_file_path);
}

void RuleValidator::debugPlotRVCluster(RVCluster& rv_cluster, std::string flag)
{
  std::string& rv_temp_directory_path = DRCDM.getConfig().rv_temp_directory_path;

  GPGDS gp_gds;

  GPStruct base_region_struct("base_region");
  for (PlanarRect& cluster_rect : rv_cluster.get_cluster_rect_list()) {
    GPBoundary gp_boundary;
    gp_boundary.set_layer_idx(0);
    gp_boundary.set_data_type(0);
    gp_boundary.set_rect(cluster_rect);
    base_region_struct.push(gp_boundary);
  }
  gp_gds.addStruct(base_region_struct);

  for (DRCShape* drc_env_shape : rv_cluster.get_drc_env_shape_list()) {
    GPStruct drc_env_shape_struct(DRCUTIL.getString("drc_env_shape(net_", drc_env_shape->get_net_idx(), ")"));
    GPBoundary gp_boundary;
    gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kEnvShape));
    gp_boundary.set_rect(drc_env_shape->get_rect());
    if (drc_env_shape->get_is_routing()) {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByRouting(drc_env_shape->get_layer_idx()));
    } else {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByCut(drc_env_shape->get_layer_idx()));
    }
    drc_env_shape_struct.push(gp_boundary);
    gp_gds.addStruct(drc_env_shape_struct);
  }

  for (DRCShape* drc_result_shape : rv_cluster.get_drc_result_shape_list()) {
    GPStruct drc_result_shape_struct(DRCUTIL.getString("drc_result_shape(net_", drc_result_shape->get_net_idx(), ")"));
    GPBoundary gp_boundary;
    gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kResultShape));
    gp_boundary.set_rect(drc_result_shape->get_rect());
    if (drc_result_shape->get_is_routing()) {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByRouting(drc_result_shape->get_layer_idx()));
    } else {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByCut(drc_result_shape->get_layer_idx()));
    }
    drc_result_shape_struct.push(gp_boundary);
    gp_gds.addStruct(drc_result_shape_struct);
  }

  for (Violation& violation : rv_cluster.get_violation_list()) {
    std::string net_idx_name = DRCUTIL.getString("net");
    for (int32_t violation_net_idx : violation.get_violation_net_set()) {
      net_idx_name = DRCUTIL.getString(net_idx_name, ",", violation_net_idx);
    }
    GPStruct violation_struct(DRCUTIL.getString("violation(", net_idx_name, ")(rs,", violation.get_required_size(), ")"));
    GPBoundary gp_boundary;
    gp_boundary.set_data_type(static_cast<int32_t>(DRCGP.convertGPDataType(violation.get_violation_type())));
    gp_boundary.set_rect(violation.get_rect());
    if (violation.get_is_routing()) {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByRouting(violation.get_layer_idx()));
    } else {
      gp_boundary.set_layer_idx(DRCGP.getGDSIdxByCut(violation.get_layer_idx()));
    }
    violation_struct.push(gp_boundary);
    gp_gds.addStruct(violation_struct);
  }

  std::string gds_file_path = DRCUTIL.getString(rv_temp_directory_path, flag, "_rv_cluster_", rv_cluster.get_cluster_idx(), ".gds");

  DRCGP.plot(gp_gds, gds_file_path);
}

#endif

}  // namespace idrc
