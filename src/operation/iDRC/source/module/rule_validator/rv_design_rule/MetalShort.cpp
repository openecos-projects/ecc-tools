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

#include <algorithm>

namespace idrc {

namespace {

void addMetalShortFixedOverlapRect(GTLPolySetInt& overlap_polyset, std::vector<GTLRectInt>& zero_area_overlap_rects, const PlanarRect& overlap_rect);
void collectMetalShortFixedOverlapRects(const RVLayerData& rv_layer_data, const std::vector<GTLRectInt>& fixed_rect_list,
                                        std::vector<GTLRectInt>& overlap_rects);
void removeMetalShortViolationsCoveredByFixed(const RVLayerData& rv_layer_data, std::vector<Violation>& layer_violations);

}  // namespace

void RuleValidator::verifyMetalShort(RVCluster& rv_cluster)
{
  const auto by_rect = [](const Violation& a, const Violation& b) {
    const auto& ra = a.get_rect();
    const auto& rb = b.get_rect();
    if (ra.get_ll_x() != rb.get_ll_x())
      return ra.get_ll_x() < rb.get_ll_x();
    if (ra.get_ur_x() != rb.get_ur_x())
      return ra.get_ur_x() > rb.get_ur_x();
    if (ra.get_ll_y() != rb.get_ll_y())
      return ra.get_ll_y() < rb.get_ll_y();
    return ra.get_ur_y() > rb.get_ur_y();
  };

  for (const auto& [routing_layer_idx, rv_layer_data] : rv_cluster.get_layer_data()) {
    if (!rv_cluster.checksRoutingLayer(routing_layer_idx)) {
      continue;
    }
    std::vector<Violation> layer_violations;
    const auto collect_violations = [&](bool preserve_order) {
      RVLayerData::MetalShortMetalRTree legacy_metal_rtree;
      decltype(rv_layer_data.metal_short_obs_rtree) legacy_obs_rtree;
      if (preserve_order) {
        std::vector<std::pair<GTLRectInt, int32_t>> inputs;
        std::vector<GTLRectInt> rectangles;
        const auto append_metal = [&](int32_t net_idx, const GTLPolySetInt& polyset) {
          rectangles.clear();
          gtl::get_max_rectangles(rectangles, polyset);
          for (const auto& rect : rectangles) {
            inputs.emplace_back(rect, net_idx);
          }
        };
        if (rv_layer_data.has_obs_shapes) {
          GTLPolySetInt obs;
          std::map<int32_t, GTLPolySetInt> metal;
          const auto& results = rv_cluster.get_drc_result_shape_list();
          for (const auto* shapes : {&rv_cluster.get_drc_env_shape_list(), &results}) {
            for (const auto* shape : *shapes) {
              if (shape->get_is_routing() && shape->get_layer_idx() == routing_layer_idx) {
                auto& polyset = shape->get_is_obs() ? obs : metal[shape->get_net_idx()];
                polyset += DRCUTIL.convertToGTLRectInt(shape->get_rect());
              }
            }
          }
          for (const auto& [net_idx, polyset] : metal) {
            append_metal(net_idx, polyset);
          }
          rectangles.clear();
          gtl::get_max_rectangles(rectangles, obs);
          legacy_obs_rtree = decltype(legacy_obs_rtree)(rectangles);
        } else {
          for (const auto& [net_idx, net] : rv_layer_data.nets) {
            append_metal(net_idx, net.getPolyset());
          }
        }
        legacy_metal_rtree = RVLayerData::MetalShortMetalRTree(inputs);
      }

      std::vector<std::pair<GTLRectInt, int32_t>> overlap_metal_rects;
      std::vector<GTLRectInt> overlap_obs_rects;
      std::vector<GTLRectInt> checking_rects;
      for (const auto& [net_idx, net] : rv_layer_data.nets) {
        if (net_idx == -1 || !net.has_result) {
          continue;
        }
        const auto check_rect = [&](const GTLRectInt& gtl_rect) {
          PlanarRect rect = DRCUTIL.convertToPlanarRect(gtl_rect);
          const auto add_overlap = [&](const PlanarRect& other, int32_t other_net) {
            Violation violation;
            violation.set_violation_type(ViolationType::kMetalShort);
            violation.set_is_routing(true);
            violation.set_violation_net_set({net_idx, other_net});
            violation.set_layer_idx(routing_layer_idx);
            violation.set_rect(DRCUTIL.getOverlap(rect, other));
            violation.set_required_size(0);
            layer_violations.push_back(std::move(violation));
          };

          overlap_metal_rects.clear();
          if (preserve_order) {
            legacy_metal_rtree.query(bgi::intersects(gtl_rect), std::back_inserter(overlap_metal_rects));
          } else {
            rv_layer_data.queryMetalShortMetalRects(gtl_rect, std::back_inserter(overlap_metal_rects));
          }
          for (const auto& [env_gtl_rect, env_net_idx] : overlap_metal_rects) {
            if (net_idx == env_net_idx) {
              continue;
            }
            PlanarRect env_rect = DRCUTIL.convertToPlanarRect(env_gtl_rect);
            if (DRCUTIL.isClosedOverlap(rect, env_rect)) {
              add_overlap(env_rect, env_net_idx);
            }
          }

          if (rv_layer_data.has_obs_shapes) {
            overlap_obs_rects.clear();
            if (preserve_order) {
              legacy_obs_rtree.query(bgi::intersects(gtl_rect), std::back_inserter(overlap_obs_rects));
            } else {
              rv_layer_data.queryMetalShortObsRects(gtl_rect, std::back_inserter(overlap_obs_rects));
            }
            for (const GTLRectInt& obs_gtl_rect : overlap_obs_rects) {
              PlanarRect obs_rect = DRCUTIL.convertToPlanarRect(obs_gtl_rect);
              if (DRCUTIL.isClosedOverlap(rect, obs_rect) && (!net.result_is_special || DRCUTIL.isOpenOverlap(rect, obs_rect))) {
                add_overlap(obs_rect, -1);
              }
            }
          }
        };

        if (!net.has_env && !preserve_order) {
          for (const auto& max_rect : rv_layer_data.getMaxRects(net)) {
            check_rect(max_rect.rect);
          }
          continue;
        }
        if (net.result_rect_list.size() == 1) {
          const auto& rect = net.result_rect_list.front();
          if (gtl::xl(rect) < gtl::xh(rect) && gtl::yl(rect) < gtl::yh(rect)) {
            check_rect(rect);
          }
          continue;
        }

        checking_rects.clear();
        if (net.has_env) {
          GTLPolySetInt checking_polyset;
          checking_polyset.insert(net.result_rect_list.begin(), net.result_rect_list.end());
          gtl::get_max_rectangles(checking_rects, checking_polyset);
        } else {
          gtl::get_max_rectangles(checking_rects, net.getPolyset());
        }
        for (const auto& rect : checking_rects) {
          check_rect(rect);
        }
      }

      if (!layer_violations.empty()) {
        removeMetalShortViolationsCoveredByFixed(rv_layer_data, layer_violations);
      }
    };

    collect_violations(false);

    // Revisit coincident shorts with different net pairs in layer traversal order before containment filtering.
    if (layer_violations.size() > 1) {
      std::sort(layer_violations.begin(), layer_violations.end(), by_rect);
      const auto different_nets = [](const Violation& a, const Violation& b) {
        return a.get_rect() == b.get_rect() && a.get_violation_net_set() != b.get_violation_net_set();
      };
      if (std::adjacent_find(layer_violations.begin(), layer_violations.end(), different_nets) != layer_violations.end()) {
        layer_violations.clear();
        collect_violations(true);
        std::sort(layer_violations.begin(), layer_violations.end(), by_rect);
      }

      std::vector<Violation> results;
      results.reserve(layer_violations.size());

      std::vector<const Violation*> active_set;

      for (const auto& v : layer_violations) {
        bool is_redundant = false;
        const auto& cur_r = v.get_rect();

        active_set.erase(
            std::remove_if(active_set.begin(), active_set.end(), [&](const Violation* p) { return p->get_rect().get_ur_x() < cur_r.get_ll_x(); }),
            active_set.end());

        for (const auto* p_active : active_set) {
          if (DRCUTIL.isInside(p_active->get_rect(), cur_r)) {
            is_redundant = true;
            break;
          }
        }

        if (!is_redundant) {
          results.push_back(v);
          active_set.push_back(&results.back());
        }
      }
      layer_violations = std::move(results);
    }
    rv_cluster.get_violation_list().insert(rv_cluster.get_violation_list().end(), std::make_move_iterator(layer_violations.begin()),
                                           std::make_move_iterator(layer_violations.end()));
  }
}

namespace {

void addMetalShortFixedOverlapRect(GTLPolySetInt& overlap_polyset, std::vector<GTLRectInt>& zero_area_overlap_rects, const PlanarRect& overlap_rect)
{
  // polygon_90_set drops zero-area geometry, so edge-touch overlaps are kept aside.
  if (overlap_rect.getArea() == 0) {
    zero_area_overlap_rects.push_back(DRCUTIL.convertToGTLRectInt(overlap_rect));
  } else {
    overlap_polyset += DRCUTIL.convertToGTLRectInt(overlap_rect);
  }
}

void collectMetalShortFixedOverlapRects(const RVLayerData& rv_layer_data, const std::vector<GTLRectInt>& fixed_rect_list,
                                        std::vector<GTLRectInt>& overlap_rects)
{
  GTLPolySetInt overlap_polyset;
  std::vector<GTLRectInt> zero_area_overlap_rects;
  std::vector<GTLRectInt> overlap_obs_rects;
  std::vector<std::pair<GTLRectInt, int32_t>> overlap_metal_rects;
  for (const GTLRectInt& fixed_gtl_rect : fixed_rect_list) {
    PlanarRect fixed_rect = DRCUTIL.convertToPlanarRect(fixed_gtl_rect);
    // Full-chip flow keeps obstructions in the obs index.
    if (rv_layer_data.has_obs_shapes) {
      overlap_obs_rects.clear();
      rv_layer_data.queryMetalShortObsRects(fixed_gtl_rect, std::back_inserter(overlap_obs_rects));
      for (const GTLRectInt& obs_gtl_rect : overlap_obs_rects) {
        PlanarRect obs_rect = DRCUTIL.convertToPlanarRect(obs_gtl_rect);
        if (!DRCUTIL.isClosedOverlap(fixed_rect, obs_rect)) {
          continue;
        }
        addMetalShortFixedOverlapRect(overlap_polyset, zero_area_overlap_rects, DRCUTIL.getOverlap(fixed_rect, obs_rect));
      }
    }
    // Routing flow passes obstructions as net -1 metal shapes.
    overlap_metal_rects.clear();
    rv_layer_data.queryMetalShortMetalRects(fixed_gtl_rect, std::back_inserter(overlap_metal_rects));
    for (const auto& [metal_gtl_rect, metal_net_idx] : overlap_metal_rects) {
      if (metal_net_idx != -1) {
        continue;
      }
      PlanarRect metal_rect = DRCUTIL.convertToPlanarRect(metal_gtl_rect);
      if (!DRCUTIL.isClosedOverlap(fixed_rect, metal_rect)) {
        continue;
      }
      addMetalShortFixedOverlapRect(overlap_polyset, zero_area_overlap_rects, DRCUTIL.getOverlap(fixed_rect, metal_rect));
    }
  }
  if (!gtl::empty(overlap_polyset)) {
    gtl::get_max_rectangles(overlap_rects, overlap_polyset);
  }
  overlap_rects.insert(overlap_rects.end(), zero_area_overlap_rects.begin(), zero_area_overlap_rects.end());
}

void removeMetalShortViolationsCoveredByFixed(const RVLayerData& rv_layer_data, std::vector<Violation>& layer_violations)
{
  const auto fixed_net = [](const Violation& violation) {
    const auto& nets = violation.get_violation_net_set();
    return nets.size() == 2 && nets.contains(-1) ? *nets.rbegin() : -1;
  };
  if (rv_layer_data.env_rect_rtree.empty()) {
    return;
  }
  std::map<int32_t, std::vector<GTLRectInt>> fixed_rects_by_net;
  for (const Violation& violation : layer_violations) {
    if (int32_t net_idx = fixed_net(violation); net_idx != -1) {
      fixed_rects_by_net.try_emplace(net_idx);
    }
  }
  if (fixed_rects_by_net.empty()) {
    return;
  }
  // Obstructions are assigned to net -1 when they enter iDRC.
  for (const auto& [rect, net_idx] : rv_layer_data.env_rect_rtree) {
    if (auto it = fixed_rects_by_net.find(net_idx); it != fixed_rects_by_net.end()) {
      it->second.push_back(rect);
    }
  }

  std::map<int32_t, std::vector<GTLRectInt>> fixed_overlap_rects;
  for (const auto& [net_idx, fixed_rects] : fixed_rects_by_net) {
    if (!fixed_rects.empty()) {
      collectMetalShortFixedOverlapRects(rv_layer_data, fixed_rects, fixed_overlap_rects[net_idx]);
    }
  }
  if (!fixed_overlap_rects.empty()) {
    std::erase_if(layer_violations, [&](const Violation& violation) {
      const auto it = fixed_overlap_rects.find(fixed_net(violation));
      return it != fixed_overlap_rects.end() && std::ranges::any_of(it->second, [&](const GTLRectInt& rect) {
        return DRCUTIL.isInside(DRCUTIL.convertToPlanarRect(rect), violation.get_rect());
      });
    });
  }
}

}  // namespace

}  // namespace idrc
