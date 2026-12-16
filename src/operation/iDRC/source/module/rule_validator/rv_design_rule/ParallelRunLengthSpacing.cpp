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
#include <tuple>

#include "RuleValidator.hpp"

namespace idrc {
namespace {

size_t firstPositivePRLIndex(const ParallelRunLengthSpacingRule& rule)
{
  for (size_t index = 1; index < rule.parallel_length_list.size(); ++index) {
    if (rule.parallel_length_list[index] > 0) {
      return index;
    }
  }
  return rule.parallel_length_list.size();
}

int32_t mergedPRLWidthThreshold(const ParallelRunLengthSpacingRule& rule, size_t first_pos)
{
  if (!rule.has_spacing_table || first_pos >= rule.parallel_length_list.size()) {
    return std::numeric_limits<int32_t>::max();
  }
  for (size_t i = 0; i < rule.width_list.size(); ++i) {
    auto row = rule.width_parallel_length_map[i];
    if (row.back() > row[first_pos - 1]) {
      return i == 0 ? -1 : rule.width_list[i];
    }
  }
  return std::numeric_limits<int32_t>::max();
}

Orientation facingSide(const PlanarRect& anchor, const PlanarRect& target)
{
  if (anchor.get_ur_y() < target.get_ll_y()) {
    return Orientation::kNorth;
  }
  if (target.get_ur_y() < anchor.get_ll_y()) {
    return Orientation::kSouth;
  }
  return anchor.get_ur_x() < target.get_ll_x() ? Orientation::kEast : Orientation::kWest;
}

// Face-aligned coordinate system for the four sides of an anchor rectangle.
struct PRLFace
{
  PRLFace(const PlanarRect& anchor, Orientation side)
      : horizontal(side == Orientation::kNorth || side == Orientation::kSouth),
        positive(side == Orientation::kNorth || side == Orientation::kEast),
        lo(horizontal ? anchor.get_ll_x() : anchor.get_ll_y()),
        hi(horizontal ? anchor.get_ur_x() : anchor.get_ur_y()),
        edge(horizontal ? (positive ? anchor.get_ur_y() : anchor.get_ll_y()) : (positive ? anchor.get_ur_x() : anchor.get_ll_x()))
  {
  }

  int32_t begin(const GTLRectInt& r) const { return horizontal ? gtl::xl(r) : gtl::yl(r); }
  int32_t end(const GTLRectInt& r) const { return horizontal ? gtl::xh(r) : gtl::yh(r); }
  int64_t gap(const GTLRectInt& r) const
  {
    return positive ? (horizontal ? gtl::yl(r) : gtl::xl(r)) - edge : edge - (horizontal ? gtl::yh(r) : gtl::xh(r));
  }

  PlanarRect strip(int32_t start, int32_t stop, int32_t near_gap, int32_t far_gap) const
  {
    const auto clamp = [](int64_t coord) {
      return static_cast<int32_t>(std::clamp<int64_t>(coord, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()));
    };
    const int32_t low = clamp(positive ? edge + near_gap : edge - far_gap);
    const int32_t high = clamp(positive ? edge + far_gap : edge - near_gap);
    return horizontal ? PlanarRect(start, low, stop, high) : PlanarRect(low, start, high, stop);
  }

  bool horizontal;
  bool positive;
  int32_t lo;
  int32_t hi;
  int64_t edge;
};

struct PRLPiece
{
  int32_t lo;
  int32_t hi;
  int32_t gap;
  int32_t width;
  bool has_result_pair;
};

struct MergedPRL
{
  MergedPRL(const RVLayerData& layer, ParallelRunLengthSpacingRule& rule, size_t first_pos, bool env_pass)
      : layer(layer), rule(rule), first_pos(first_pos), env_pass(env_pass)
  {
  }

  const RVLayerData& layer;
  ParallelRunLengthSpacingRule& rule;
  const size_t first_pos;
  bool env_pass;
  std::set<std::tuple<int32_t, int32_t, Orientation>> visited;
  std::vector<int32_t> spacings;
  std::vector<std::pair<GTLRectInt, int32_t>> neighbors;
  std::vector<std::pair<int32_t, int32_t>> blocked;
  std::vector<PRLPiece> pieces;
  std::vector<std::pair<int32_t, int32_t>> reported;

  void addVisiblePieces(const PRLFace& face, int32_t anchor_id, int32_t contrib_id, PRLPiece piece)
  {
    const PlanarRect gap_rect = face.strip(piece.lo, piece.hi, 0, piece.gap);
    blocked.clear();
    for (const auto& [rect, id] : neighbors) {
      if (id != anchor_id && id != contrib_id && DRCUTIL.isOpenOverlap(DRCUTIL.convertToPlanarRect(rect), gap_rect)) {
        blocked.emplace_back(face.begin(rect), face.end(rect));
      }
    }
    std::ranges::sort(blocked);
    for (const auto& [lo, hi] : blocked) {
      if (piece.lo < lo) {
        pieces.push_back({piece.lo, lo, piece.gap, piece.width, piece.has_result_pair});
      }
      piece.lo = std::max(piece.lo, hi);
      if (piece.lo >= piece.hi) {
        return;
      }
    }
    pieces.push_back(piece);
  }

  void collectPieces(const PRLFace& face, int32_t anchor_id, int32_t anchor_w, int32_t target_poly_id, int32_t spacing)
  {
    const bool anchor_env = layer.getMaxRect(anchor_id).isEnv;
    const PlanarRect halo = face.strip(face.lo, face.hi, 1, spacing - 1);
    neighbors.clear();
    layer.queryMaxRects(DRCUTIL.convertToGTLRectInt(halo), std::back_inserter(neighbors));
    pieces.clear();
    for (const auto& [rect, id] : neighbors) {
      const auto& contrib = layer.getMaxRect(id);
      const bool result_pair = !(anchor_env && contrib.isEnv);
      if (contrib.polygon_id != target_poly_id || (env_pass && result_pair)) {
        continue;
      }
      const int32_t lo = std::max(face.lo, face.begin(rect));
      const int32_t hi = std::min(face.hi, face.end(rect));
      const int64_t gap = face.gap(rect);
      if (lo < hi && gap > 0 && gap < spacing) {
        const int32_t width = std::max(anchor_w, DRCUTIL.convertToPlanarRect(rect).getWidth());
        addVisiblePieces(face, anchor_id, id, {lo, hi, static_cast<int32_t>(gap), width, result_pair});
      }
    }
  }

  void collect(int32_t anchor_id, const PlanarRect& anchor, int32_t target_poly_id, const PlanarRect& target, auto&& emit)
  {
    const Orientation side = facingSide(anchor, target);
    const PRLFace face(anchor, side);
    const auto& target_poly = layer.getPolygon(target_poly_id);
    if (target_poly.max_rect_count < 2 || first_pos >= rule.parallel_length_list.size()
        || face.hi - face.lo <= rule.parallel_length_list[first_pos] || !visited.emplace(anchor_id, target_poly_id, side).second) {
      return;
    }
    const int32_t anchor_w = anchor.getWidth();
    const int32_t probe_w = std::max(anchor_w, target_poly.max_rect_width);
    const int32_t base = rule.getSpacing(anchor_w, 1);
    spacings.clear();
    for (size_t i = 0; i < rule.width_list.size(); ++i) {
      if (i > 0 && rule.width_list[i] >= probe_w) {
        break;
      }
      if (i + 1 < rule.width_list.size() && rule.width_list[i + 1] < anchor_w) {
        continue;
      }
      const auto row = rule.width_parallel_length_map[i];
      for (size_t j = first_pos - 1; j < rule.parallel_length_list.size(); ++j) {
        if (j > 0 && rule.parallel_length_list[j] >= face.hi - face.lo) {
          break;
        }
        const int32_t spacing = row[j];
        if (spacing > base && spacing > 1) {
          spacings.push_back(spacing);
        }
      }
    }
    std::ranges::sort(spacings, std::greater<>());
    spacings.erase(std::unique(spacings.begin(), spacings.end()), spacings.end());
    reported.clear();
    for (int32_t spacing : spacings) {
      collectPieces(face, anchor_id, anchor_w, target_poly_id, spacing);
      std::ranges::sort(pieces, [](const PRLPiece& a, const PRLPiece& b) {
        return std::tie(a.lo, a.hi) < std::tie(b.lo, b.hi);
      });
      for (size_t i = 0; i < pieces.size();) {
        PRLPiece run = pieces[i++];
        while (i < pieces.size() && pieces[i].lo <= run.hi) {
          const auto& piece = pieces[i++];
          run.hi = std::max(run.hi, piece.hi);
          run.gap = std::max(run.gap, piece.gap);
          run.width = std::max(run.width, piece.width);
          run.has_result_pair |= piece.has_result_pair;
        }
        if (!env_pass && !run.has_result_pair) {
          continue;
        }
        const int32_t required = rule.getSpacing(run.width, run.hi - run.lo);
        const auto covers_run = [&](const auto& span) { return span.first <= run.lo && run.hi <= span.second; };
        if (required < spacing || run.gap >= required || std::ranges::any_of(reported, covers_run)) {
          continue;
        }
        if (emit(anchor_id, target_poly_id, required, face.strip(run.lo, run.hi, 0, run.gap)) && spacing != spacings.back()) {
          reported.emplace_back(run.lo, run.hi);
        }
      }
    }
  }
};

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
    const size_t first_pos = firstPositivePRLIndex(parallel_run_length_spacing_rule);
    const int32_t merged_width_threshold = mergedPRLWidthThreshold(parallel_run_length_spacing_rule, first_pos);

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
      MergedPRL merged(rv_layer_data, parallel_run_length_spacing_rule, first_pos, env_pass);
      auto& violations = env_pass ? env_net_required_violation_rect_map : net_required_violation_rect_map;
      const auto emit = [&](int32_t anchor_id, int32_t target_poly_id, int32_t required, const PlanarRect& marker) {
        std::set<int32_t> nets{rv_layer_data.getNetIdxByMaxRectId(anchor_id), rv_layer_data.getNetIdxByPolygonId(target_poly_id)};
        const Requirement requirement{required, false};
        if (env_pass) {
          const auto it = net_required_violation_rect_map.find(nets);
          if (it == net_required_violation_rect_map.end() || !it->second.contains(requirement)) {
            return false;
          }
        }
        auto& rects = violations[std::move(nets)][requirement];
        if (std::ranges::find(rects, marker) == rects.end()) {
          rects.push_back(marker);
        }
        return true;
      };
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

            const int32_t max_w = std::max(rect.getWidth(), env_rect.getWidth());
            const double dist = DRCUTIL.getEuclideanDistance(rect, env_rect);
            bool is_prl_violation = false, is_spacing_violation = false;
            int32_t real_prl_spacing = 0, real_spacing = 0;
            // prl rules
            if (has_spacing_table) {
              const int32_t prl = DRCUTIL.getParallelLength(rect, env_rect);
              real_prl_spacing = parallel_run_length_spacing_rule.getSpacing(max_w, prl);
              is_prl_violation = dist < real_prl_spacing;
              if (net_idx != env_net_idx && prl > 0) {
                const auto try_merged = [&](int32_t anchor_id, const PlanarRect& anchor, int32_t target_poly_id, const PlanarRect& target) {
                  const auto& target_poly = rv_layer_data.getPolygon(target_poly_id);
                  if (target_poly.max_rect_count < 2) {
                    return;
                  }
                  const int32_t probe_w = std::max(anchor.getWidth(), target_poly.max_rect_width);
                  if (probe_w > merged_width_threshold) {
                    const int32_t max_possible_spacing = parallel_run_length_spacing_rule.getSpacing(probe_w, std::numeric_limits<int32_t>::max());
                    if (max_possible_spacing > real_prl_spacing && dist < max_possible_spacing) {
                      merged.collect(anchor_id, anchor, target_poly_id, target, emit);
                    }
                  }
                };
                try_merged(env_max_rect_id, env_rect, max_rect_data.polygon_id, rect);
                try_merged(curr_id, rect, other.polygon_id, env_rect);
              }
            }

            // spacing rules
            if (has_spacing_list) {
              real_spacing = parallel_run_length_spacing_rule.getSpacingWithWidth(max_w);
              is_spacing_violation = dist < real_spacing;
            }

            const bool check_ndr = !sources.empty() && (net_idx != env_net_idx || is_spacing_violation || is_prl_violation);
            if (!check_ndr && !is_prl_violation && !is_spacing_violation) {
              continue;
            }

            PlanarRect violation_rect = DRCUTIL.getSpacingRect(rect, env_rect);
            ndr_markers.clear();
            if (check_ndr) {
              candidates.clear();
              ndr_index.query(bgi::intersects(DRCUTIL.convertToGTLRectInt(violation_rect)), std::back_inserter(candidates));
              if (!candidates.empty()
                  && collectNdrSpacing(candidates, net_idx, rect, env_net_idx, env_rect, violation_rect,
                                       std::max(real_prl_spacing, real_spacing), ndr_markers)) {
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
        if (violation_rect_list.size() > 1) {
          std::ranges::sort(violation_rect_list, CmpPlanarRectByXASC());
          violation_rect_list.erase(std::unique(violation_rect_list.begin(), violation_rect_list.end()), violation_rect_list.end());
        }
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
