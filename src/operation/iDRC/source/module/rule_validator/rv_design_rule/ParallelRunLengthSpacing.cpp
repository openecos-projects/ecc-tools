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

namespace {
using Source = std::pair<GTLRectInt, const DRCShape*>;
using Requirement = std::pair<int32_t, bool>;  // required DBU, advisory only
using SpacingMarker = std::pair<Requirement, PlanarRect>;

// The polygon union used by PRL can combine consecutive NDR and TAPER paths.
// Partition the facing edges at source boundaries so that only the actual
// NDR intervals contribute spacing. A corner has just one distance to check.
bool collectNdrSpacing(const std::vector<Source>& candidates, int32_t net, const PlanarRect& rect, int32_t other_net, const PlanarRect& other,
                       const PlanarRect& gap, int32_t minimum, std::vector<SpacingMarker>& markers)
{
  struct Interval
  {
    int32_t lo, hi;
    const DRCShape* shape;
  };
  const bool parallel = DRCUTIL.getParallelLength(rect, other) > 0;
  const bool along_x = rect.get_ur_y() <= other.get_ll_y() || other.get_ur_y() <= rect.get_ll_y();
  const auto low = [along_x](const PlanarRect& box) { return along_x ? box.get_ll_x() : box.get_ll_y(); };
  const auto high = [along_x](const PlanarRect& box) { return along_x ? box.get_ur_x() : box.get_ur_y(); };
  std::vector<Interval> intervals;
  std::vector<int32_t> cuts;
  for (const auto& [box, shape] : candidates) {
    const auto& metal = shape->get_rect();
    if (!(shape->get_net_idx() == net && DRCUTIL.isOpenOverlap(metal, rect)) && !(shape->get_net_idx() == other_net && DRCUTIL.isOpenOverlap(metal, other))) {
      continue;
    }
    const int32_t lo = parallel ? std::max(low(metal), low(gap)) : 0;
    const int32_t hi = parallel ? std::min(high(metal), high(gap)) : 1;
    if (lo >= hi) {
      continue;
    }
    intervals.push_back({lo, hi, shape});
    cuts.push_back(lo);
    cuts.push_back(hi);
  }
  if (intervals.empty()) {
    return false;
  }
  if (net == other_net) {
    return true;
  }
  cuts.push_back(parallel ? low(gap) : 0);
  cuts.push_back(parallel ? high(gap) : 1);
  std::sort(cuts.begin(), cuts.end());
  cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
  const auto distance = DRCUTIL.getEuclideanDistance(rect, other);
  for (size_t i = 1; i < cuts.size(); ++i) {
    const auto lo = cuts[i - 1], hi = cuts[i];
    int32_t required = minimum, hard = minimum;
    for (const auto& interval : intervals) {
      if (interval.hi <= lo || interval.lo >= hi) {
        continue;
      }
      required = std::max(required, interval.shape->get_ndr_spacing());
      if (interval.shape->has_hard_spacing()) {
        hard = std::max(hard, interval.shape->get_ndr_spacing());
      }
    }
    if (distance >= required) {
      continue;
    }
    const Requirement requirement{required, distance >= hard};
    const bool merge = !markers.empty() && markers.back().first == requirement && high(markers.back().second) == lo;
    if (!merge) {
      markers.emplace_back(requirement, gap);
    }
    auto& marker = markers.back().second;
    if (parallel && along_x) {
      marker.set_ll_x(merge ? marker.get_ll_x() : lo);
      marker.set_ur_x(hi);
    } else if (parallel) {
      marker.set_ll_y(merge ? marker.get_ll_y() : lo);
      marker.set_ur_y(hi);
    }
  }
  return true;
}
}  // namespace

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
    if (!has_spacing_table && !has_spacing_list && rv_layer_data.ndr_shapes.empty()) {
      continue;
    }
    const int32_t spacing_table_check = has_spacing_table ? parallel_run_length_spacing_rule.getMaxSpacing() : 0;
    const int32_t spacing_list_check = has_spacing_list ? parallel_run_length_spacing_rule.getSpacingMaxWidth() : 0;
    int32_t check_spacing = std::max(spacing_table_check, spacing_list_check);
    std::vector<Source> sources;
    for (const auto* shape : rv_layer_data.ndr_shapes) {
      check_spacing = std::max(check_spacing, shape->get_ndr_spacing());
      sources.emplace_back(DRCUTIL.convertToGTLRectInt(shape->get_rect()), shape);
    }
    const bgi::rtree<Source, bgi::quadratic<16>> ndr_index(sources);
    std::vector<Source> candidates;

    // Check both directions when clipping or shrinking can change which shapes cover the spacing rectangle.
    const auto obs_net = rv_layer_data.nets.find(-1);
    const bool symmetric_queries = check_spacing >= 0 && (obs_net == rv_layer_data.nets.end() || !obs_net->second.has_result)
                                   && std::ranges::all_of(rv_layer_data.max_rect_pool, [check_spacing](const MaxRectData& max_rect) {
                                        const auto& rect = max_rect.rect;
                                        const int32_t max_coord = std::numeric_limits<int32_t>::max() - check_spacing;
                                        return gtl::xl(rect) >= 0 && gtl::yl(rect) >= 0 && gtl::xh(rect) <= max_coord && gtl::yh(rect) <= max_coord;
                                      });

    // Keep advisories separate from hard violations during environment filtering.
    std::vector<SpacingMarker> ndr_markers;
    using RequiredViolationRects = std::map<Requirement, std::vector<PlanarRect>>;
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

            ndr_markers.clear();
            if (!sources.empty() && (net_idx != env_net_idx || is_spacing_violation || is_prl_violation)) {
              candidates.clear();
              ndr_index.query(bgi::intersects(DRCUTIL.convertToGTLRectInt(violation_rect)), std::back_inserter(candidates));
              if (!candidates.empty()
                  && collectNdrSpacing(candidates, net_idx, rect, env_net_idx, env_rect, violation_rect, std::max(real_prl_spacing, real_spacing),
                                       ndr_markers)) {
                is_prl_violation = is_spacing_violation = false;
              }
            }
            if (!is_prl_violation && !is_spacing_violation && ndr_markers.empty()) {
              continue;
            }

            std::set<int32_t> violation_net_set{net_idx, env_net_idx};
            if (env_pass) {
              auto result_it = net_required_violation_rect_map.find(violation_net_set);
              if (result_it == net_required_violation_rect_map.end()) {
                continue;
              }
              is_prl_violation = is_prl_violation && result_it->second.contains({real_prl_spacing, false});
              is_spacing_violation = is_spacing_violation && result_it->second.contains({real_spacing, false});
              std::erase_if(ndr_markers, [&](const auto& marker) { return !result_it->second.contains(marker.first); });
              if (!is_prl_violation && !is_spacing_violation && ndr_markers.empty()) {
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
            for (const auto& [requirement, marker] : ndr_markers) {
              required_rects[requirement].push_back(marker);
            }
            if (is_prl_violation) {
              required_rects[{real_prl_spacing, false}].push_back(violation_rect);
            }
            if (is_spacing_violation) {
              required_rects[{real_spacing, false}].push_back(violation_rect);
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
            violation.set_required_size(required_size.first);
            violation.set_soft_spacing(required_size.second);
            rv_cluster.get_violation_list().push_back(violation);
          }
        }
      }
    }
  }
}

}  // namespace idrc
