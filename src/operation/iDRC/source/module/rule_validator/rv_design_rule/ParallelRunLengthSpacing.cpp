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
#include <algorithm>
#include <limits>

#include "RuleValidator.hpp"

namespace idrc {

void RuleValidator::verifyParallelRunLengthSpacing(RVCluster& rv_cluster)
{
  std::vector<RoutingLayer>& routing_layer_list = DRCDM.getDatabase().get_routing_layer_list();
  const auto& layer_data = rv_cluster.get_layer_data();

  for (auto& [routing_layer_idx, rv_layer_data] : layer_data) {
    if (!rv_cluster.checksRoutingLayer(routing_layer_idx)) {
      continue;
    }
    if (rv_layer_data.max_rect_pool.empty()) {
      continue;
    }
    RoutingLayer& routing_layer = routing_layer_list[routing_layer_idx];
    ParallelRunLengthSpacingRule& parallel_run_length_spacing_rule = routing_layer.get_parallel_run_length_spacing_rule();
    const bool has_spacing_table = parallel_run_length_spacing_rule.has_spacing_table;
    const bool has_spacing_list = parallel_run_length_spacing_rule.has_spacing_list;
    if (!has_spacing_table && !has_spacing_list) {
      continue;
    }
    const int32_t spacing_table_check = has_spacing_table ? parallel_run_length_spacing_rule.getMaxSpacing() : 0;
    const int32_t spacing_list_check = has_spacing_list ? parallel_run_length_spacing_rule.getSpacingMaxWidth() : 0;
    const int32_t check_spacing = std::max(spacing_table_check, spacing_list_check);

    // Check both directions when clipping or shrinking can change which shapes cover the spacing rectangle.
    const auto obs_net = rv_layer_data.nets.find(-1);
    const bool symmetric_queries = check_spacing >= 0 && (obs_net == rv_layer_data.nets.end() || !obs_net->second.has_result)
                                   && std::ranges::all_of(rv_layer_data.max_rect_pool, [check_spacing](const MaxRectData& max_rect) {
                                        const auto& rect = max_rect.rect;
                                        const int32_t max_coord = std::numeric_limits<int32_t>::max() - check_spacing;
                                        return gtl::xl(rect) >= 0 && gtl::yl(rect) >= 0 && gtl::xh(rect) <= max_coord && gtl::yh(rect) <= max_coord;
                                      });

    using RequiredViolationRects = std::map<int32_t, std::vector<PlanarRect>>;
    std::map<std::set<int32_t>, RequiredViolationRects> net_required_violation_rect_map;
    std::map<std::set<int32_t>, RequiredViolationRects> env_net_required_violation_rect_map;
    std::set<int32_t> nets_needing_env_checks;
    std::vector<std::pair<GTLRectInt, int32_t>> neighbor_rect_id_list;
    const auto collect_violations = [&](bool env_pass) {
      for (const auto& [net_idx, routing_net] : rv_layer_data.nets) {
        if (net_idx == -1 || (env_pass && (!routing_net.has_env || !nets_needing_env_checks.contains(net_idx)))
            || (!env_pass && symmetric_queries && !routing_net.has_result)) {
          continue;
        }
        for (const MaxRectData& max_rect_data : rv_layer_data.getMaxRects(routing_net)) {
          if ((env_pass && !max_rect_data.isEnv) || (!env_pass && symmetric_queries && max_rect_data.isEnv)) {
            continue;
          }
          PlanarRect rect = DRCUTIL.convertToPlanarRect(max_rect_data.rect);
          PlanarRect check_rect = DRCUTIL.getEnlargedRect(rect, check_spacing);
          const int32_t curr_id = static_cast<int32_t>(&max_rect_data - rv_layer_data.max_rect_pool.data());
          neighbor_rect_id_list.clear();
          rv_layer_data.queryMaxRects(DRCUTIL.convertToGTLRectInt(check_rect), std::back_inserter(neighbor_rect_id_list));

          for (const auto& [gtl_rect, env_max_rect_id] : neighbor_rect_id_list) {
            const MaxRectData& other = rv_layer_data.getMaxRect(env_max_rect_id);
            if ((max_rect_data.isEnv && other.isEnv) != env_pass) {
              continue;
            }
            if (!env_pass && symmetric_queries && !other.isEnv && env_max_rect_id < curr_id) {
              continue;
            }
            const int32_t env_net_idx = rv_layer_data.getNetIdxByPolygonId(other.polygon_id);
            PlanarRect env_rect = DRCUTIL.convertToPlanarRect(gtl_rect);
            if (DRCUTIL.isClosedOverlap(rect, env_rect)) {
              continue;
            }

            PlanarRect violation_rect = DRCUTIL.getSpacingRect(rect, env_rect);
            bool is_prl_violation = false, is_spacing_violation = false;
            int32_t real_prl_spacing = 0, real_spacing = 0;
            // prl rules
            if (has_spacing_table) {
              int32_t prl = DRCUTIL.getParallelLength(rect, env_rect);
              real_prl_spacing = parallel_run_length_spacing_rule.getSpacing(std::max(rect.getWidth(), env_rect.getWidth()), prl);
              is_prl_violation = DRCUTIL.getEuclideanDistance(rect, env_rect) < real_prl_spacing;
            }

            // spacing rules
            if (has_spacing_list) {
              real_spacing = parallel_run_length_spacing_rule.getSpacingWithWidth(std::max(rect.getWidth(), env_rect.getWidth()));
              is_spacing_violation = DRCUTIL.getEuclideanDistance(rect, env_rect) < real_spacing;
            }

            if (!is_prl_violation && !is_spacing_violation) {
              continue;
            }

            std::set<int32_t> violation_net_set{net_idx, env_net_idx};
            if (env_pass) {
              auto result_it = net_required_violation_rect_map.find(violation_net_set);
              if (result_it == net_required_violation_rect_map.end()) {
                continue;
              }
              is_prl_violation = is_prl_violation && result_it->second.contains(real_prl_spacing);
              is_spacing_violation = is_spacing_violation && result_it->second.contains(real_spacing);
              if (!is_prl_violation && !is_spacing_violation) {
                continue;
              }
            }

            // sameNet
            if (net_idx == env_net_idx) {
              std::set<Orientation> orient_inside;
              bool total_inside = false;
              // for violation area = 0
              bool zero_area_inside = false;
              GTLPolySetInt violation_ps;
              violation_ps += DRCUTIL.convertToGTLRectInt(violation_rect);
              for (const auto& [gtl_rect, max_rect_id] : neighbor_rect_id_list) {
                PlanarRect violation_env_rect = DRCUTIL.convertToPlanarRect(gtl_rect);
                int32_t violation_env_net_idx = rv_layer_data.getNetIdxByMaxRectId(max_rect_id);
                if (violation_env_net_idx == net_idx) {
                  if (DRCUTIL.isOpenOverlap(violation_env_rect, violation_rect)) {
                    violation_ps -= gtl_rect;
                  }
                  if (gtl::empty(violation_ps)) {
                    total_inside = true;
                  }
                  if (DRCUTIL.isInside(violation_env_rect, violation_rect)) {
                    zero_area_inside = true;
                  }

                  for (auto orient : {Orientation::kEast, Orientation::kWest, Orientation::kNorth, Orientation::kSouth}) {
                    if (!DRCUTIL.exist(orient_inside, orient) && DRCUTIL.isInside(violation_env_rect, violation_rect.getOrientEdge(orient))) {
                      orient_inside.insert(orient);
                    }
                  }
                }
              }
              bool hor = DRCUTIL.exist(orient_inside, Orientation::kWest) && DRCUTIL.exist(orient_inside, Orientation::kEast);
              bool ver = DRCUTIL.exist(orient_inside, Orientation::kNorth) && DRCUTIL.exist(orient_inside, Orientation::kSouth);

              if (violation_rect.getArea() == 0) {
                if (zero_area_inside) {
                  continue;
                }
              } else if ((orient_inside.size() != 0 && !hor && !ver) || total_inside) {
                continue;
              } else {
                GTLRectInt violation_bbox;
                violation_ps.extents(violation_bbox);
                violation_rect = DRCUTIL.convertToPlanarRect(violation_bbox);
              }
            }

            // diffNet
            if (net_idx != env_net_idx && DRCUTIL.getParallelLength(rect, env_rect) > 0) {
              bool total_inside = false;
              GTLPolySetInt violation_ps;
              violation_ps += DRCUTIL.convertToGTLRectInt(violation_rect);
              for (const auto& [gtl_rect, max_rect_id] : neighbor_rect_id_list) {
                (void) max_rect_id;
                PlanarRect violation_env_rect = DRCUTIL.convertToPlanarRect(gtl_rect);
                if (DRCUTIL.isOpenOverlap(violation_env_rect, violation_rect)) {
                  violation_ps -= gtl_rect;
                }
              }
              if (gtl::empty(violation_ps)) {
                total_inside = true;
              }
              GTLRectInt violation_bbox;
              violation_ps.extents(violation_bbox);
              PlanarRect new_violation_rect = DRCUTIL.convertToPlanarRect(violation_bbox);
              if (!DRCUTIL.isClosedOverlap(new_violation_rect, rect) || !DRCUTIL.isClosedOverlap(new_violation_rect, env_rect)) {
                total_inside = true;
              }

              if (total_inside) {
                continue;
              }
            }

            auto& violations = env_pass ? env_net_required_violation_rect_map : net_required_violation_rect_map;
            auto& required_rects = violations[std::move(violation_net_set)];
            if (is_prl_violation) {
              required_rects[real_prl_spacing].push_back(violation_rect);
            }
            if (is_spacing_violation) {
              required_rects[real_spacing].push_back(violation_rect);
            }
          }
        }
      }
    };

    collect_violations(false);
    if (net_required_violation_rect_map.empty()) {
      continue;
    }
    // Environment markers can exempt only the identical net set and spacing requirement.
    for (const auto& entry : net_required_violation_rect_map) {
      nets_needing_env_checks.insert(entry.first.begin(), entry.first.end());
    }
    collect_violations(true);

    for (auto& [violation_net_set, required_violation_rect_map] : net_required_violation_rect_map) {
      auto env_it = env_net_required_violation_rect_map.find(violation_net_set);
      if (env_it == env_net_required_violation_rect_map.end()) {
        continue;
      }
      for (auto& [required_size, violation_rect_list] : required_violation_rect_map) {
        auto spacing_it = env_it->second.find(required_size);
        if (spacing_it == env_it->second.end()) {
          continue;
        }
        std::erase_if(violation_rect_list, [&](const PlanarRect& violation_rect) {
          return std::ranges::any_of(spacing_it->second, [&](const PlanarRect& env_violation) {
            const bool closed_inside = violation_rect.getXSpan() == env_violation.getXSpan() || violation_rect.getYSpan() == env_violation.getYSpan();
            return closed_inside && DRCUTIL.isInside(env_violation, violation_rect);
          });
        });
      }
    }

    for (auto& [violation_net_set, required_violation_rect_map] : net_required_violation_rect_map) {
      for (auto& [required_size, violation_rect_list] : required_violation_rect_map) {
        for (PlanarRect& violation_rect : violation_rect_list) {
          bool is_inside = false;
          for (PlanarRect& other_violation_rect : violation_rect_list) {
            if (other_violation_rect == violation_rect) {
              continue;
            }
            if (DRCUTIL.isInside(other_violation_rect, violation_rect)) {
              is_inside = true;
              break;
            }
          }
          if (!is_inside) {
            Violation violation;
            violation.set_violation_type(ViolationType::kParallelRunLengthSpacing);
            violation.set_is_routing(true);
            violation.set_violation_net_set(violation_net_set);
            violation.set_layer_idx(routing_layer_idx);
            violation.set_rect(violation_rect);
            violation.set_required_size(required_size);
            rv_cluster.get_violation_list().push_back(violation);
          }
        }
      }
    }
  }
}

}  // namespace idrc
