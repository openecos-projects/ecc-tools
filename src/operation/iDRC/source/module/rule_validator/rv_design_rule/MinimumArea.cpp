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

#include "RuleValidator.hpp"
#include "Utility.hpp"

namespace idrc {

void RuleValidator::verifyMinimumArea(RVCluster& rv_cluster)
{
  using ViolationBBoxRTree = bgi::rtree<GTLRectInt, bgi::quadratic<16>>;

  std::vector<RoutingLayer>& routing_layer_list = DRCDM.getDatabase().get_routing_layer_list();
  const auto& layer_data = rv_cluster.get_layer_data();
  std::map<int32_t, std::vector<std::pair<GTLRectInt, int32_t>>> candidates_by_layer;
  for (const auto& [routing_layer_idx, rv_layer_data] : layer_data) {
    if (!rv_cluster.checksRoutingLayer(routing_layer_idx)) {
      continue;
    }
    const int32_t min_area = routing_layer_list[routing_layer_idx].get_minimum_area_rule().min_area;
    for (const auto& [net_idx, routing_net] : rv_layer_data.nets) {
      for (const PolygonData& polygon : rv_layer_data.getPolygons(routing_net)) {
        if (polygon.isEnv || gtl::area(polygon.hole_poly) >= min_area) {
          continue;
        }
        GTLRectInt bbox;
        gtl::extents(bbox, polygon.hole_poly);
        candidates_by_layer[routing_layer_idx].emplace_back(bbox, net_idx);
      }
    }
  }
  if (candidates_by_layer.empty()) {
    return;
  }

  std::map<int32_t, std::map<int32_t, std::vector<GTLRectInt>>> env_layer_net_rect_map;
  for (const DRCShape* drc_shape : rv_cluster.get_drc_env_shape_list()) {
    if (!drc_shape->get_is_routing() || drc_shape->get_net_idx() == -1 || !candidates_by_layer.contains(drc_shape->get_layer_idx())) {
      continue;
    }
    env_layer_net_rect_map[drc_shape->get_layer_idx()][drc_shape->get_net_idx()].push_back(DRCUTIL.convertToGTLRectInt(drc_shape->get_rect()));
  }

  for (const auto& [routing_layer_idx, candidates] : candidates_by_layer) {
    const int32_t min_area = routing_layer_list[routing_layer_idx].get_minimum_area_rule().min_area;
    std::vector<GTLRectInt> env_violation_rtree_inputs;
    auto env_layer_it = env_layer_net_rect_map.find(routing_layer_idx);
    if (env_layer_it != env_layer_net_rect_map.end()) {
      for (const auto& net_entry : env_layer_it->second) {
        const auto& env_rect_list = net_entry.second;
        if (env_rect_list.size() == 1) {
          const GTLRectInt& rect = env_rect_list.front();
          const int64_t x_span = static_cast<int64_t>(gtl::xh(rect)) - gtl::xl(rect);
          const int64_t y_span = static_cast<int64_t>(gtl::yh(rect)) - gtl::yl(rect);
          // Use the single-rectangle shortcut only for positive-area metal because the polygon set drops degenerate rectangles.
          if (x_span == 0 || y_span == 0) {
            continue;
          }
          if (x_span <= std::numeric_limits<int32_t>::max() && y_span <= std::numeric_limits<int32_t>::max()) {
            if (x_span * y_span < min_area) {
              env_violation_rtree_inputs.push_back(rect);
            }
            continue;
          }
        }
        GTLPolySetInt env_polyset;
        env_polyset.insert(env_rect_list.begin(), env_rect_list.end());
        std::vector<GTLPolyInt> gtl_poly_list;
        env_polyset.get_polygons(gtl_poly_list);
        for (GTLPolyInt& gtl_poly : gtl_poly_list) {
          if (gtl::area(gtl_poly) >= min_area) {
            continue;
          }
          GTLRectInt bbox;
          gtl::extents(bbox, gtl_poly);
          env_violation_rtree_inputs.push_back(bbox);
        }
      }
    }
    const ViolationBBoxRTree env_violation_rtree(env_violation_rtree_inputs);

    for (const auto& [bbox, net_idx] : candidates) {
      const PlanarRect rect = DRCUTIL.convertToPlanarRect(bbox);
      bool is_exempted = false;
      for (auto it = env_violation_rtree.qbegin(bgi::intersects(bbox)); it != env_violation_rtree.qend(); ++it) {
        if (DRCUTIL.isInside(rect, DRCUTIL.convertToPlanarRect(*it))) {
          is_exempted = true;
          break;
        }
      }
      if (is_exempted) {
        continue;
      }

      Violation violation;
      violation.set_violation_type(ViolationType::kMinimumArea);
      violation.set_is_routing(true);
      violation.set_violation_net_set({net_idx});
      violation.set_required_size(min_area);
      violation.set_layer_idx(routing_layer_idx);
      violation.set_rect(rect);
      rv_cluster.get_violation_list().push_back(std::move(violation));
    }
  }
}

}  // namespace idrc
