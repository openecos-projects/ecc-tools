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
#include <climits>
#include <map>
#include <vector>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IdbCellMaster.h"
#include "IdbObs.h"
#include "IdbSpecialWire.h"
#include "IdbTerm.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "PGSegment.hpp"
#include "PlanarRect.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace ifp {

namespace {

int32_t coreViaHeightLimit(idb::IdbLayerRouting* routing_layer, const std::vector<idb::IdbCellMaster*>& masters, int32_t via_width, int32_t grid)
{
  auto required_spacing = [&](int32_t eff_width, int32_t prl, int32_t shape_dx) -> int32_t {
    int32_t spacing = 0;
    if (routing_layer->get_spacing_list() != nullptr) {
      for (idb::IdbLayerSpacing* rule : routing_layer->get_spacing_list()->get_spacing_list()) {
        if (rule == nullptr) {
          continue;
        }
        if (rule->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingDefault) {
          spacing = std::max(spacing, rule->get_min_spacing());
        } else if (rule->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingRange) {
          if (eff_width >= rule->get_min_width() && (rule->get_max_width() < 0 || eff_width <= rule->get_max_width())) {
            spacing = std::max(spacing, rule->get_min_spacing());
          }
        } else if (rule->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingEndOfLine && !rule->get_has_parallel_edge()) {
          if ((via_width > 0 && via_width < rule->get_eol_width()) || (shape_dx > 0 && shape_dx < rule->get_eol_width())) {
            spacing = std::max(spacing, rule->get_min_spacing());
          }
        }
      }
    }
    if (const auto table = routing_layer->get_spacing_table(); table != nullptr && table->is_parallel()) {
      spacing = std::max(spacing, table->get_parallel_spacing(0, 0));
      if (eff_width > 0 || prl > 0) {
        spacing = std::max(spacing, table->get_parallel_spacing(eff_width, prl));
      }
    }
    for (const auto& eol_rule : routing_layer->get_lef58_spacing_eol_list()) {
      if (eol_rule == nullptr || eol_rule->get_parallel_edge() || eol_rule->get_end_to_end() || eol_rule->get_adj_edge_length()) {
        continue;
      }
      if (eol_rule->get_enclose_cut()) {
        if (via_width > 0 && via_width < eol_rule->get_eol_width()) {
          spacing = std::max(spacing, eol_rule->get_eol_space());
        }
      } else if ((via_width > 0 && via_width < eol_rule->get_eol_width()) || (shape_dx > 0 && shape_dx < eol_rule->get_eol_width())) {
        spacing = std::max(spacing, eol_rule->get_eol_space());
      }
    }
    return spacing;
  };
  const int32_t base_spacing = required_spacing(0, 0, 0);

  auto extract_maximal_rects = [](const std::vector<PlanarRect>& valid) {
    if (valid.size() <= 1) {
      return valid;
    }
    const size_t n = valid.size();
    std::vector<bool> visited(n, false);
    std::vector<PlanarRect> result;
    result.reserve(n);
    auto shares_positive_edge_or_area = [](const PlanarRect& a, const PlanarRect& b) {
      const int32_t dx = std::min(a.get_ur_x(), b.get_ur_x()) - std::max(a.get_ll_x(), b.get_ll_x());
      const int32_t dy = std::min(a.get_ur_y(), b.get_ur_y()) - std::max(a.get_ll_y(), b.get_ll_y());
      return dx >= 0 && dy >= 0 && (dx > 0 || dy > 0);
    };
    for (size_t i = 0; i < n; ++i) {
      if (visited[i]) {
        continue;
      }
      std::vector<size_t> comp{i};
      visited[i] = true;
      for (size_t head = 0; head < comp.size(); ++head) {
        const PlanarRect& cur = valid[comp[head]];
        for (size_t j = 0; j < n; ++j) {
          if (!visited[j] && shares_positive_edge_or_area(cur, valid[j])) {
            visited[j] = true;
            comp.push_back(j);
          }
        }
      }
      if (comp.size() == 1) {
        result.push_back(valid[comp[0]]);
        continue;
      }
      if (comp.size() > 64) {
        for (size_t idx : comp) {
          result.push_back(valid[idx]);
        }
        continue;
      }
      std::vector<int32_t> xs;
      std::vector<int32_t> ys;
      xs.reserve(comp.size() * 2);
      ys.reserve(comp.size() * 2);
      for (size_t idx : comp) {
        xs.push_back(valid[idx].get_ll_x());
        xs.push_back(valid[idx].get_ur_x());
        ys.push_back(valid[idx].get_ll_y());
        ys.push_back(valid[idx].get_ur_y());
      }
      std::sort(xs.begin(), xs.end());
      xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
      std::sort(ys.begin(), ys.end());
      ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
      const size_t nx = xs.size() - 1;
      const size_t ny = ys.size() - 1;
      std::vector<uint8_t> filled(nx * ny, 0);
      for (size_t idx : comp) {
        const PlanarRect& r = valid[idx];
        const size_t x0 = static_cast<size_t>(std::lower_bound(xs.begin(), xs.end(), r.get_ll_x()) - xs.begin());
        const size_t x1 = static_cast<size_t>(std::lower_bound(xs.begin(), xs.end(), r.get_ur_x()) - xs.begin());
        const size_t y0 = static_cast<size_t>(std::lower_bound(ys.begin(), ys.end(), r.get_ll_y()) - ys.begin());
        const size_t y1 = static_cast<size_t>(std::lower_bound(ys.begin(), ys.end(), r.get_ur_y()) - ys.begin());
        for (size_t y = y0; y < y1; ++y) {
          for (size_t x = x0; x < x1; ++x) {
            filled[y * nx + x] = 1;
          }
        }
      }
      std::vector<size_t> run_right(nx * ny, 0);
      for (size_t y = 0; y < ny; ++y) {
        size_t run = 0;
        for (size_t rx = nx; rx > 0; --rx) {
          const size_t x = rx - 1;
          run = filled[y * nx + x] ? (run + 1) : 0;
          run_right[y * nx + x] = run;
        }
      }
      for (size_t x0 = 0; x0 < nx; ++x0) {
        for (size_t x1 = x0 + 1; x1 <= nx; ++x1) {
          const size_t width_cells = x1 - x0;
          size_t y = 0;
          while (y < ny) {
            if (run_right[y * nx + x0] < width_cells) {
              ++y;
              continue;
            }
            const size_t y0 = y;
            while (y < ny && run_right[y * nx + x0] >= width_cells) {
              ++y;
            }
            const size_t y1 = y;
            bool left_max = (x0 == 0);
            bool right_max = (x1 == nx);
            for (size_t check_y = y0; check_y < y1 && (!left_max || !right_max); ++check_y) {
              if (!left_max && !filled[check_y * nx + (x0 - 1)]) {
                left_max = true;
              }
              if (!right_max && !filled[check_y * nx + x1]) {
                right_max = true;
              }
            }
            if (left_max && right_max) {
              result.emplace_back(xs[x0], ys[y0], xs[x1], ys[y1]);
            }
          }
        }
      }
    }
    return result;
  };

  int32_t max_height = INT32_MAX;
  auto inspect_rect_group = [&](const std::vector<PlanarRect>& raw_rects, int32_t cell_height) {
    std::vector<PlanarRect> valid;
    valid.reserve(raw_rects.size());
    for (const auto& rect : raw_rects) {
      if (rect.get_ll_x() < rect.get_ur_x() && rect.get_ll_y() < rect.get_ur_y()) {
        valid.push_back(rect);
      }
    }
    for (const PlanarRect& rect : extract_maximal_rects(valid)) {
      // Only interior edges limit the library-wide rail clearance.
      int32_t dist_y = INT32_MAX;
      if (0 < rect.get_ll_y() && rect.get_ll_y() < cell_height) {
        dist_y = rect.get_ll_y();
      }
      if (0 < rect.get_ur_y() && rect.get_ur_y() < cell_height) {
        dist_y = std::min(dist_y, cell_height - rect.get_ur_y());
      }
      if (dist_y == INT32_MAX) {
        continue;
      }
      const int32_t shape_dx = std::max(0, rect.get_ur_x() - rect.get_ll_x());
      const int32_t shape_dy = std::max(0, rect.get_ur_y() - rect.get_ll_y());
      const int32_t shape_width = std::min(shape_dx, shape_dy);
      const int32_t prl = via_width > 0 ? std::min(via_width, shape_dx) : shape_dx;

      int32_t h = dist_y > base_spacing ? FPUTIL.alignDown(2 * (dist_y - base_spacing), 2 * grid) : 0;
      while (h > 0) {
        const int32_t via_min_dim = via_width > 0 ? std::min(via_width, h) : h;
        const int32_t eff_width = std::max(via_min_dim, shape_width);
        const int32_t req_spacing = required_spacing(eff_width, prl, shape_dx);
        if (dist_y - h / 2 >= req_spacing) {
          break;
        }
        const int32_t next_h = FPUTIL.alignDown(2 * (dist_y - req_spacing), 2 * grid);
        h = next_h < h ? next_h : (h - 2 * grid);
      }
      // Shapes at or within spacing of the rail edge still require capping
      // multi-row followpin vias down to a single-row cut rather than 0 (uncapped).
      max_height = std::min(max_height, std::max(h, 2 * grid));
    }
  };

  auto append_layer_shape_rects = [&](idb::IdbLayerShape* shape, std::vector<PlanarRect>& out) {
    if (shape == nullptr || shape->get_layer() != routing_layer) {
      return;
    }
    for (idb::IdbRect* rect : shape->get_rect_list()) {
      if (rect != nullptr) {
        out.emplace_back(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
      }
    }
  };

  for (idb::IdbCellMaster* master : masters) {
    if (master == nullptr || !master->is_core() || master->get_height() == 0) {
      continue;
    }
    const int32_t cell_height = static_cast<int32_t>(master->get_height());
    std::vector<PlanarRect> obs_rects;
    for (idb::IdbObs* obs : master->get_obs_list()) {
      if (obs == nullptr) {
        continue;
      }
      for (idb::IdbObsLayer* obs_layer : obs->get_obs_layer_list()) {
        if (obs_layer != nullptr) {
          append_layer_shape_rects(obs_layer->get_shape(), obs_rects);
        }
      }
    }
    inspect_rect_group(obs_rects, cell_height);

    for (idb::IdbTerm* term : master->get_term_list()) {
      if (term == nullptr || term->is_pdn() || term->is_power() || term->is_ground()) {
        continue;
      }
      std::vector<PlanarRect> term_rects;
      for (idb::IdbPort* port : term->get_port_list()) {
        if (port == nullptr) {
          continue;
        }
        for (idb::IdbLayerShape* shape : port->get_layer_shape()) {
          append_layer_shape_rects(shape, term_rects);
        }
      }
      inspect_rect_group(term_rects, cell_height);
    }
  }
  return max_height == INT32_MAX ? 0 : max_height;
}

inline bool extendStripeEnds(std::vector<PGSegment*>& line_segment_list, int32_t enclosure_ll_x, int32_t enclosure_ll_y, int32_t enclosure_ur_x,
                             int32_t enclosure_ur_y)
{
  bool covered = false;
  for (PGSegment* line_segment : line_segment_list) {
    if (line_segment->is_vertical()) {
      if (enclosure_ll_x < line_segment->get_ll_x() || line_segment->get_ur_x() < enclosure_ur_x || line_segment->get_ur_y() < enclosure_ll_y
          || enclosure_ur_y < line_segment->get_ll_y()) {
        continue;
      }
      if (line_segment->get_start_y() <= line_segment->get_end_y()) {
        if (enclosure_ll_y < line_segment->get_ll_y()) {
          line_segment->set_start_y(enclosure_ll_y);
        }
        if (line_segment->get_ur_y() < enclosure_ur_y) {
          line_segment->set_end_y(enclosure_ur_y);
        }
      } else {
        if (enclosure_ll_y < line_segment->get_ll_y()) {
          line_segment->set_end_y(enclosure_ll_y);
        }
        if (line_segment->get_ur_y() < enclosure_ur_y) {
          line_segment->set_start_y(enclosure_ur_y);
        }
      }
      covered = (enclosure_ll_y >= line_segment->get_ll_y() && line_segment->get_ur_y() >= enclosure_ur_y) || covered;
    } else if (line_segment->is_horizontal()) {
      if (enclosure_ll_y < line_segment->get_ll_y() || line_segment->get_ur_y() < enclosure_ur_y || line_segment->get_ur_x() < enclosure_ll_x
          || enclosure_ur_x < line_segment->get_ll_x()) {
        continue;
      }
      if (line_segment->get_start_x() <= line_segment->get_end_x()) {
        if (enclosure_ll_x < line_segment->get_ll_x()) {
          line_segment->set_start_x(enclosure_ll_x);
        }
        if (line_segment->get_ur_x() < enclosure_ur_x) {
          line_segment->set_end_x(enclosure_ur_x);
        }
      } else {
        if (enclosure_ll_x < line_segment->get_ll_x()) {
          line_segment->set_end_x(enclosure_ll_x);
        }
        if (line_segment->get_ur_x() < enclosure_ur_x) {
          line_segment->set_start_x(enclosure_ur_x);
        }
      }
      covered = (enclosure_ll_x >= line_segment->get_ll_x() && line_segment->get_ur_x() >= enclosure_ur_x) || covered;
    }
  }
  return covered;
}

template <typename ViaShapes>
void extendStripesForVias(std::vector<PGSegment>& pg_segment_list, size_t& adjusted_via_count, ViaShapes via_shapes)
{
  size_t via_count = 0;
  for (const PGSegment& pg_segment : pg_segment_list) {
    if (pg_segment.get_type() == PGSegmentType::kVia) {
      ++via_count;
    }
  }
  if (via_count <= adjusted_via_count) {
    return;
  }

  struct LayerStripeIndex
  {
    std::map<int32_t, std::vector<PGSegment*>> vertical_by_x;
    std::map<int32_t, std::vector<PGSegment*>> horizontal_by_y;
    int32_t max_vertical_half_width = 0;
    int32_t max_horizontal_half_width = 0;
  };
  std::map<std::string, LayerStripeIndex> stripe_index_by_net_layer;
  for (PGSegment& pg_segment : pg_segment_list) {
    if (!pg_segment.is_line() || pg_segment.get_type() == PGSegmentType::kFollowPin) {
      continue;
    }
    const std::string pg_net_layer_key = FPUTIL.getString(pg_segment.get_net_name(), "|", pg_segment.get_layer_name());
    auto& index = stripe_index_by_net_layer[pg_net_layer_key];
    const int32_t half_width = pg_segment.get_width() / 2;
    if (pg_segment.is_vertical()) {
      index.vertical_by_x[pg_segment.get_start_x()].push_back(&pg_segment);
      index.max_vertical_half_width = std::max(index.max_vertical_half_width, half_width);
    } else if (pg_segment.is_horizontal()) {
      index.horizontal_by_y[pg_segment.get_start_y()].push_back(&pg_segment);
      index.max_horizontal_half_width = std::max(index.max_horizontal_half_width, half_width);
    }
  }

  size_t via_ordinal = 0;
  for (PGSegment& pg_segment : pg_segment_list) {
    if (pg_segment.get_type() != PGSegmentType::kVia) {
      continue;
    }
    if (via_ordinal++ < adjusted_via_count) {
      continue;
    }

    // Match every stripe whose transverse span covers the via enclosure,
    // including off-center vias near macro pin edges.
    for (const auto& shape : via_shapes(pg_segment)) {
      const std::string pg_net_layer_key = FPUTIL.getString(pg_segment.get_net_name(), "|", shape.get_layer_name());
      auto layer_iter = stripe_index_by_net_layer.find(pg_net_layer_key);
      if (layer_iter == stripe_index_by_net_layer.end()) {
        continue;
      }
      auto& index = layer_iter->second;
      if (!index.vertical_by_x.empty()) {
        const int32_t min_center = shape.get_ur_x() - index.max_vertical_half_width;
        const int32_t max_center = shape.get_ll_x() + index.max_vertical_half_width;
        for (auto it = index.vertical_by_x.lower_bound(min_center); it != index.vertical_by_x.end() && it->first <= max_center; ++it) {
          extendStripeEnds(it->second, shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y());
        }
      }
      if (!index.horizontal_by_y.empty()) {
        const int32_t min_center = shape.get_ur_y() - index.max_horizontal_half_width;
        const int32_t max_center = shape.get_ll_y() + index.max_horizontal_half_width;
        for (auto it = index.horizontal_by_y.lower_bound(min_center); it != index.horizontal_by_y.end() && it->first <= max_center; ++it) {
          extendStripeEnds(it->second, shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y());
        }
      }
    }
  }
  adjusted_via_count = via_count;
}

std::vector<idb::IdbLayerCut*> resolvePGViaCutLayers(const PGSegment& pg_segment)
{
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return {};
  }
  auto* layers = idb_layout->get_layers();
  auto* bottom = layers->find_layer(pg_segment.get_bottom_layer_name());
  auto* top = layers->find_layer(pg_segment.get_top_layer_name());
  if (bottom == nullptr || top == nullptr || !bottom->is_routing() || !top->is_routing() || bottom == top) {
    return {};
  }
  if (bottom->get_order() > top->get_order()) {
    std::swap(bottom, top);
  }
  auto cuts = layers->find_cut_layer_list(bottom->get_name(), top->get_name());
  if (!pg_segment.get_cut_layer_name().empty() && (cuts.size() != 1 || cuts.front()->get_name() != pg_segment.get_cut_layer_name())) {
    return {};
  }
  idb::IdbLayer* current = bottom;
  for (auto* cut : cuts) {
    auto* rule = cut->get_via_rule();
    if (rule == nullptr || rule->get_layer_bottom() != current || rule->get_layer_top() == nullptr) {
      return {};
    }
    current = rule->get_layer_top();
  }
  if (current != top) {
    return {};
  }
  return cuts;
}

// Cut pitch of a generated array before any ADJACENTCUTS rule applies. All cuts
// of one array are on the same net, so a SAMENET spacing replaces the plain
// SPACING; ADJACENTCUTS spacings only bind dense arrays (resolveArrayCutPitch).
// VIARULE GENERATE SPACING is a centre-to-centre pitch.
std::pair<int32_t, int32_t> resolveCutPitch(idb::IdbLayerCut* idb_cut_layer, idb::IdbViaRuleGenerate* idb_via_rule)
{
  if (idb_via_rule == nullptr || idb_via_rule->get_cut_rect() == nullptr) {
    return {0, 0};
  }
  const int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  const int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  int32_t plain_spacing = -1;
  int32_t same_net_spacing = -1;
  for (idb::IdbLayerCutSpacing* rule : idb_cut_layer->get_spacings()) {
    if (rule == nullptr || rule->get_adjacent_cuts().has_value()) {
      continue;
    }
    int32_t& spacing = rule->get_has_same_net() ? same_net_spacing : plain_spacing;
    spacing = std::max(spacing, rule->get_spacing());
  }
  const int32_t cut_spacing = same_net_spacing >= 0 ? same_net_spacing : plain_spacing;
  int32_t cut_pitch_x = idb_via_rule->get_spacing_x();
  int32_t cut_pitch_y = idb_via_rule->get_spacing_y();
  if (cut_spacing >= 0) {
    cut_pitch_x = std::max(cut_pitch_x, cut_size_x + cut_spacing);
    cut_pitch_y = std::max(cut_pitch_y, cut_size_y + cut_spacing);
  }
  return {cut_pitch_x, cut_pitch_y};
}

// True when a cut of a row_num x col_num array at this pitch breaks the rule:
// it has at least adjacent_cuts cuts closer than cut_within, and one of them is
// closer than the rule spacing. Distances are edge to edge, as in iDRC.
bool violatesAdjacentCuts(const idb::IdbLayerCutSpacing& rule, int32_t row_num, int32_t col_num, int32_t cut_size_x, int32_t cut_size_y, int32_t cut_pitch_x,
                          int32_t cut_pitch_y)
{
  const auto adjacent = rule.get_adjacent_cuts();
  if (!adjacent.has_value() || row_num <= 0 || col_num <= 0 || cut_pitch_x <= 0 || cut_pitch_y <= 0) {
    return false;
  }
  const int64_t within = adjacent->get_cut_within();
  const int64_t spacing = rule.get_spacing();
  auto gap
      = [](int32_t steps, int32_t pitch, int32_t size) -> int64_t { return steps == 0 ? 0 : std::max<int64_t>(0, static_cast<int64_t>(steps) * pitch - size); };
  const int32_t reach_x = std::min(col_num - 1, static_cast<int32_t>(within / cut_pitch_x) + 1);
  const int32_t reach_y = std::min(row_num - 1, static_cast<int32_t>(within / cut_pitch_y) + 1);
  // The centre cut of the array has the most neighbours; others have a subset.
  const int32_t row = row_num / 2;
  const int32_t col = col_num / 2;
  int32_t count = 0;
  bool too_close = false;
  for (int32_t dr = -reach_y; dr <= reach_y; ++dr) {
    for (int32_t dc = -reach_x; dc <= reach_x; ++dc) {
      if ((dr == 0 && dc == 0) || row + dr < 0 || row + dr >= row_num || col + dc < 0 || col + dc >= col_num) {
        continue;
      }
      const int64_t dx = gap(std::abs(dc), cut_pitch_x, cut_size_x);
      const int64_t dy = gap(std::abs(dr), cut_pitch_y, cut_size_y);
      const int64_t distance_sq = dx * dx + dy * dy;
      if (distance_sq < within * within) {
        ++count;
        too_close = too_close || distance_sq < spacing * spacing;
      }
    }
  }
  return count >= adjacent->get_adjacent_cuts() && too_close;
}

// Widens the pitch until no ADJACENTCUTS rule of the layer binds the array that
// fits the via footprint. fit_array returns the {row_num, col_num} for a pitch.
template <typename FitArray>
std::pair<int32_t, int32_t> resolveArrayCutPitch(idb::IdbLayerCut* idb_cut_layer, idb::IdbViaRuleGenerate* idb_via_rule, FitArray fit_array)
{
  auto [cut_pitch_x, cut_pitch_y] = resolveCutPitch(idb_cut_layer, idb_via_rule);
  if (cut_pitch_x <= 0 || cut_pitch_y <= 0) {
    return {cut_pitch_x, cut_pitch_y};
  }
  const int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  const int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  // Each pass can only widen the pitch, so this ends after at most one pass per rule.
  for (bool changed = true; changed;) {
    changed = false;
    const auto [row_num, col_num] = fit_array(cut_pitch_x, cut_pitch_y);
    for (idb::IdbLayerCutSpacing* rule : idb_cut_layer->get_spacings()) {
      if (rule == nullptr || !violatesAdjacentCuts(*rule, row_num, col_num, cut_size_x, cut_size_y, cut_pitch_x, cut_pitch_y)) {
        continue;
      }
      cut_pitch_x = std::max(cut_pitch_x, cut_size_x + rule->get_spacing());
      cut_pitch_y = std::max(cut_pitch_y, cut_size_y + rule->get_spacing());
      changed = true;
      break;
    }
  }
  return {cut_pitch_x, cut_pitch_y};
}

}  // namespace

std::vector<InstancePinShape> FPInterface::getPGViaShapes(PGSegment& pg_segment)
{
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return {};
  }
  const int32_t grid = std::max(idb_layout->get_munufacture_grid(), 1);
  const std::string cache_key
      = FPUTIL.getString(pg_segment.get_bottom_layer_name(), "|", pg_segment.get_top_layer_name(), "|", pg_segment.get_cut_layer_name(), "|",
                         pg_segment.get_via_width(), "|", pg_segment.get_via_height(), "|", grid, "|", pg_segment.is_followpin_via() ? 1 : 0);
  auto cache_iter = _pg_via_shapes_cache.find(cache_key);
  if (cache_iter == _pg_via_shapes_cache.end()) {
    const auto cuts = resolvePGViaCutLayers(pg_segment);
    if (cuts.empty()) {
      return {};
    }
    auto* idb_design = dmInst->get_idb_design();
    auto* idb_via_list = idb_design != nullptr ? idb_design->get_via_list() : nullptr;
    std::vector<PGViaLayerRect> relative_shapes;
    relative_shapes.reserve(cuts.size() * 2);
    for (auto* cut : cuts) {
      PGSegment effective_segment = resolveEffectiveViaSegment(cut, pg_segment);
      const std::string via_name
          = cut->get_name() + "_" + std::to_string(effective_segment.get_via_width()) + "x" + std::to_string(effective_segment.get_via_height());
      idb::IdbVia* existing = idb_via_list != nullptr ? idb_via_list->find_via(via_name) : nullptr;
      if (existing != nullptr) {
        for (auto layer_shape : {existing->get_bottom_layer_shape(), existing->get_top_layer_shape()}) {
          for (auto* rect : layer_shape.get_rect_list()) {
            relative_shapes.push_back({layer_shape.get_layer()->get_name(), rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()});
          }
        }
        continue;
      }
      // Compute enclosure shapes directly from the via rule without registering
      // speculative candidate masters into the design's VIAS list.
      auto* rule = cut->get_via_rule();
      const PGViaGeometry geometry = getIDBViaGeometry(cut, effective_segment);
      if (geometry.cut_row_num == 0 || geometry.cut_col_num == 0) {
        return {};
      }
      const int32_t cut_width = rule->get_cut_rect()->get_width() + (geometry.cut_col_num - 1) * geometry.cut_pitch_x;
      const int32_t cut_height = rule->get_cut_rect()->get_height() + (geometry.cut_row_num - 1) * geometry.cut_pitch_y;
      const int32_t cut_ll_x = -cut_width / 2;
      const int32_t cut_ll_y = -cut_height / 2;
      const int32_t cut_ur_x = cut_ll_x + cut_width;
      const int32_t cut_ur_y = cut_ll_y + cut_height;
      relative_shapes.push_back({rule->get_layer_bottom()->get_name(), cut_ll_x - geometry.bottom_enclosure_x, cut_ll_y - geometry.bottom_enclosure_y,
                                 cut_ur_x + geometry.bottom_enclosure_x, cut_ur_y + geometry.bottom_enclosure_y});
      relative_shapes.push_back({rule->get_layer_top()->get_name(), cut_ll_x - geometry.top_enclosure_x, cut_ll_y - geometry.top_enclosure_y,
                                 cut_ur_x + geometry.top_enclosure_x, cut_ur_y + geometry.top_enclosure_y});
    }
    cache_iter = _pg_via_shapes_cache.emplace(cache_key, std::move(relative_shapes)).first;
  }

  std::vector<InstancePinShape> shapes;
  shapes.reserve(cache_iter->second.size());
  for (const auto& rect : cache_iter->second) {
    InstancePinShape shape;
    shape.set_layer_name(rect.layer_name);
    shape.set_rect(pg_segment.get_start_x() + rect.ll_x, pg_segment.get_start_y() + rect.ll_y, pg_segment.get_start_x() + rect.ur_x,
                   pg_segment.get_start_y() + rect.ur_y);
    shapes.push_back(std::move(shape));
  }
  return shapes;
}

int32_t FPInterface::getCoreObsMaxViaHeight(idb::IdbLayerRouting* routing_layer, int32_t via_width)
{
  auto* idb_layout = dmInst->get_idb_layout();
  if (routing_layer == nullptr || idb_layout == nullptr || idb_layout->get_cell_master_list() == nullptr) {
    return 0;
  }

  const auto& masters = idb_layout->get_cell_master_list()->get_cell_master();
  const size_t spacing_count = routing_layer->get_spacing_list() != nullptr ? routing_layer->get_spacing_list()->get_spacing_list().size() : 0;
  const size_t eol_count = routing_layer->get_lef58_spacing_eol_list().size();
  const size_t has_table = (routing_layer->get_spacing_table() != nullptr && routing_layer->get_spacing_table()->is_parallel()) ? 1 : 0;
  const size_t rule_sig = (spacing_count << 16) ^ (eol_count << 1) ^ has_table;
  const CoreObsViaCapKey cache_key{idb_layout, routing_layer, via_width, masters.size(), rule_sig};
  auto cache_iter = _core_obs_max_via_height_cache.find(cache_key);
  if (cache_iter != _core_obs_max_via_height_cache.end()) {
    return cache_iter->second;
  }
  const int32_t grid = std::max(idb_layout->get_munufacture_grid(), 1);
  const int32_t resolved = coreViaHeightLimit(routing_layer, masters, via_width, grid);
  _core_obs_max_via_height_cache[cache_key] = resolved;
  return resolved;
}

PGSegment FPInterface::resolveEffectiveViaSegment(idb::IdbLayerCut* idb_cut_layer, const PGSegment& pg_segment)
{
  if (!pg_segment.is_followpin_via() || idb_cut_layer == nullptr || idb_cut_layer->get_via_rule() == nullptr) {
    return pg_segment;
  }
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return pg_segment;
  }
  auto* layers = idb_layout->get_layers();
  auto* bottom_layer = layers->find_layer(pg_segment.get_bottom_layer_name());
  auto* top_layer = layers->find_layer(pg_segment.get_top_layer_name());
  if (bottom_layer == nullptr || top_layer == nullptr) {
    return pg_segment;
  }
  idb::IdbLayer* base_layer = bottom_layer->get_order() <= top_layer->get_order() ? bottom_layer : top_layer;

  int32_t cap = 0;
  auto* rule = idb_cut_layer->get_via_rule();
  for (idb::IdbLayerRouting* layer : {rule->get_layer_bottom(), rule->get_layer_top()}) {
    if (layer == nullptr || layer == base_layer) {
      continue;
    }
    const int32_t layer_cap = getCoreObsMaxViaHeight(layer, pg_segment.get_via_width());
    if (layer_cap > 0) {
      cap = cap == 0 ? layer_cap : std::min(cap, layer_cap);
    }
  }
  if (cap <= 0 || cap >= pg_segment.get_via_height()) {
    return pg_segment;
  }

  const int32_t grid = std::max(idb_layout->get_munufacture_grid(), 1);
  const int32_t cut_size_y = rule->get_cut_rect() != nullptr ? rule->get_cut_rect()->get_height() : 0;
  const int32_t min_bottom_y = rule->get_enclosure_bottom() != nullptr ? std::min(std::max(rule->get_enclosure_bottom()->get_overhang_1(), 0),
                                                                                  std::max(rule->get_enclosure_bottom()->get_overhang_2(), 0))
                                                                       : 0;
  const int32_t min_top_y = rule->get_enclosure_top() != nullptr
                                ? std::min(std::max(rule->get_enclosure_top()->get_overhang_1(), 0), std::max(rule->get_enclosure_top()->get_overhang_2(), 0))
                                : 0;
  const int32_t min_one_row_height = FPUTIL.alignUp(cut_size_y + 2 * std::max(min_bottom_y, min_top_y), 2 * grid);
  const int32_t effective_cap = std::max(cap, min_one_row_height);
  if (effective_cap >= pg_segment.get_via_height()) {
    return pg_segment;
  }

  PGSegment capped = pg_segment;
  capped.set_via_height(effective_cap);
  const PGViaGeometry candidate_geometry = getIDBViaGeometry(idb_cut_layer, capped);
  if (candidate_geometry.cut_row_num > 0 && candidate_geometry.cut_col_num > 0) {
    return capped;
  }
  return pg_segment;
}

idb::IdbVia* FPInterface::getIDBVia(idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment)
{
  if (idb_cut_layer == nullptr) {
    return nullptr;
  }
  PGSegment effective_segment = resolveEffectiveViaSegment(idb_cut_layer, pg_segment);
  std::string via_name
      = idb_cut_layer->get_name() + "_" + std::to_string(effective_segment.get_via_width()) + "x" + std::to_string(effective_segment.get_via_height());
  idb::IdbVia* idb_via = dmInst->get_idb_design()->get_via_list()->find_via(via_name);
  if (idb_via == nullptr) {
    idb_via = buildIDBVia(via_name, idb_cut_layer, effective_segment);
  }
  return idb_via;
}

std::vector<idb::IdbVia*> FPInterface::getPGViaStack(PGSegment& pg_segment)
{
  const std::string cache_key = FPUTIL.getString(pg_segment.get_bottom_layer_name(), "|", pg_segment.get_top_layer_name(), "|", pg_segment.get_cut_layer_name(),
                                                 "|", pg_segment.get_via_width(), "|", pg_segment.get_via_height(), "|", pg_segment.is_followpin_via() ? 1 : 0);
  auto cache_iter = _pg_via_stack_cache.find(cache_key);
  if (cache_iter != _pg_via_stack_cache.end()) {
    return cache_iter->second;
  }

  const auto cuts = resolvePGViaCutLayers(pg_segment);
  if (cuts.empty()) {
    return {};
  }
  std::vector<idb::IdbVia*> stack;
  stack.reserve(cuts.size());
  for (auto* cut : cuts) {
    auto* via = getIDBVia(cut, pg_segment);
    if (via == nullptr) {
      return {};
    }
    stack.push_back(via);
  }
  _pg_via_stack_cache[cache_key] = stack;
  return stack;
}

std::pair<int32_t, int32_t> FPInterface::getPGViaMinSize(const std::string& bottom_layer_name, const std::string& top_layer_name)
{
  const auto cache_key = std::make_pair(bottom_layer_name, top_layer_name);
  auto cache_iter = _pg_via_min_size_cache.find(cache_key);
  if (cache_iter != _pg_via_min_size_cache.end()) {
    return cache_iter->second;
  }

  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return {0, 0};
  }
  auto* layers = idb_layout->get_layers();
  auto* bottom = layers->find_layer(bottom_layer_name);
  auto* top = layers->find_layer(top_layer_name);
  if (bottom == nullptr || top == nullptr || !bottom->is_routing() || !top->is_routing() || bottom == top) {
    return {0, 0};
  }
  if (bottom->get_order() > top->get_order()) {
    std::swap(bottom, top);
  }
  int32_t required_width = 0;
  int32_t required_height = 0;
  for (auto* cut : layers->find_cut_layer_list(bottom->get_name(), top->get_name())) {
    auto* rule = cut->get_via_rule();
    if (rule == nullptr || rule->get_cut_rect() == nullptr || rule->get_enclosure_bottom() == nullptr || rule->get_enclosure_top() == nullptr) {
      return {0, 0};
    }
    const int32_t cut_x = rule->get_cut_rect()->get_width();
    const int32_t cut_y = rule->get_cut_rect()->get_height();
    const int32_t b1 = std::max(rule->get_enclosure_bottom()->get_overhang_1(), 0);
    const int32_t b2 = std::max(rule->get_enclosure_bottom()->get_overhang_2(), 0);
    const int32_t t1 = std::max(rule->get_enclosure_top()->get_overhang_1(), 0);
    const int32_t t2 = std::max(rule->get_enclosure_top()->get_overhang_2(), 0);
    // Pick the orientation that needs the smallest square; the layer's pair
    // must be feasible in one orientation, not two independently.
    int32_t layer_width = 0;
    int32_t layer_height = 0;
    int64_t best_span = INT64_MAX;
    for (int32_t bottom_swap = 0; bottom_swap < 2; ++bottom_swap) {
      const int32_t bottom_x = bottom_swap == 0 ? b1 : b2;
      const int32_t bottom_y = bottom_swap == 0 ? b2 : b1;
      for (int32_t top_swap = 0; top_swap < 2; ++top_swap) {
        const int32_t top_x = top_swap == 0 ? t1 : t2;
        const int32_t top_y = top_swap == 0 ? t2 : t1;
        const int32_t width = cut_x + 2 * std::max(bottom_x, top_x);
        const int32_t height = cut_y + 2 * std::max(bottom_y, top_y);
        const int64_t span = std::max(width, height);
        if (span < best_span) {
          best_span = span;
          layer_width = width;
          layer_height = height;
        }
      }
    }
    required_width = std::max(required_width, layer_width);
    required_height = std::max(required_height, layer_height);
  }
  const std::pair<int32_t, int32_t> result{required_width, required_height};
  _pg_via_min_size_cache[cache_key] = result;
  return result;
}

int32_t FPInterface::getPGViaMinSpan(const std::string& bottom_layer_name, const std::string& top_layer_name)
{
  const auto [width, height] = getPGViaMinSize(bottom_layer_name, top_layer_name);
  return std::max(width, height);
}

int32_t FPInterface::getRoutingLayerSpacing(const std::string& layer_name, int32_t width, int32_t parallel_length)
{
  int32_t spacing = 0;
  const auto& layer_map = FPDM.getDatabase().get_routing_layer_name_to_idx_map();
  auto layer_iter = layer_map.find(layer_name);
  if (layer_iter != layer_map.end()) {
    spacing = std::max(0, FPDM.getDatabase().get_routing_layer_list()[layer_iter->second].get_spacing());
  }
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return spacing;
  }
  auto* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layout->get_layers()->find_layer(layer_name));
  if (idb_routing_layer == nullptr) {
    return spacing;
  }
  const int32_t eff_width = std::max(0, width);
  const int32_t eff_prl = std::max(0, parallel_length);
  if (idb_routing_layer->get_spacing_list() != nullptr) {
    for (idb::IdbLayerSpacing* rule : idb_routing_layer->get_spacing_list()->get_spacing_list()) {
      if (rule == nullptr) {
        continue;
      }
      if (rule->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingDefault) {
        spacing = std::max(spacing, rule->get_min_spacing());
      } else if (rule->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingRange && eff_width >= rule->get_min_width()
                 && (rule->get_max_width() < 0 || eff_width <= rule->get_max_width())) {
        spacing = std::max(spacing, rule->get_min_spacing());
      }
    }
  }
  if (const auto table = idb_routing_layer->get_spacing_table(); table != nullptr && table->is_parallel()) {
    spacing = std::max(spacing, table->get_parallel_spacing(eff_width, eff_prl));
  }
  return spacing;
}

idb::IdbVia* FPInterface::buildIDBVia(std::string via_name, idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment)
{
  idb::IdbViaRuleGenerate* idb_via_rule = idb_cut_layer != nullptr ? idb_cut_layer->get_via_rule() : nullptr;
  if (idb_via_rule == nullptr) {
    return nullptr;
  }

  PGViaGeometry geometry = getIDBViaGeometry(idb_cut_layer, pg_segment);
  int32_t cut_row_num = geometry.cut_row_num;
  int32_t cut_col_num = geometry.cut_col_num;
  if (cut_row_num == 0 || cut_col_num == 0) {
    return nullptr;
  }

  int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  int32_t cut_spacing_x = geometry.cut_pitch_x - cut_size_x;
  int32_t cut_spacing_y = geometry.cut_pitch_y - cut_size_y;

  int32_t cut_width = cut_col_num * cut_size_x + (cut_col_num - 1) * cut_spacing_x;
  int32_t cut_height = cut_row_num * cut_size_y + (cut_row_num - 1) * cut_spacing_y;

  idb::IdbVias* idb_via_list = dmInst->get_idb_design()->get_via_list();
  idb::IdbVia* idb_via = idb_via_list->add_via(via_name);
  idb::IdbViaMaster* idb_via_master = idb_via->get_instance();
  idb_via_master->set_type_generate();
  idb::IdbViaMasterGenerate* idb_via_master_generate = idb_via_master->get_master_generate();
  idb_via_master_generate->set_rule_name(idb_via_rule->get_name());
  idb_via_master_generate->set_rule_generate(idb_via_rule);
  idb_via_master_generate->set_layer_bottom(idb_via_rule->get_layer_bottom());
  idb_via_master_generate->set_layer_cut(idb_cut_layer);
  idb_via_master_generate->set_layer_top(idb_via_rule->get_layer_top());
  idb_via_master_generate->set_cut_size(cut_size_x, cut_size_y);
  idb_via_master_generate->set_cut_spacing(cut_spacing_x, cut_spacing_y);
  idb_via_master_generate->set_cut_row_col(cut_row_num, cut_col_num);
  idb_via_master->set_cut_row_col(cut_row_num, cut_col_num);
  std::string pattern_string = idb_via_list->createViaPatternString(cut_row_num, cut_col_num, idb_cut_layer->get_array_spacing());
  if (!pattern_string.empty()) {
    idb_via_master_generate->set_patttern(pattern_string);
  }
  idb_via_master_generate->set_enclosure_bottom(geometry.bottom_enclosure_x, geometry.bottom_enclosure_y);
  idb_via_master_generate->set_enclosure_top(geometry.top_enclosure_x, geometry.top_enclosure_y);

  int32_t cut_ll_x = -cut_width / 2 + idb_via_master_generate->get_original_offset_x();
  int32_t cut_ll_y = -cut_height / 2 + idb_via_master_generate->get_original_offset_y();
  for (int32_t row_idx = 0; row_idx < cut_row_num; ++row_idx) {
    for (int32_t col_idx = 0; col_idx < cut_col_num; ++col_idx) {
      if (idb_via_master_generate->get_patttern() != nullptr && !idb_via_master_generate->is_pattern_cut_exist(row_idx, col_idx)) {
        continue;
      }
      int32_t ll_x = cut_ll_x + col_idx * (cut_size_x + cut_spacing_x);
      int32_t ll_y = cut_ll_y + row_idx * (cut_size_y + cut_spacing_y);
      idb_via_master_generate->add_cut_rect(ll_x, ll_y, ll_x + cut_size_x, ll_y + cut_size_y);
    }
  }
  idb_via_master_generate->set_cut_bouding_rect(cut_ll_x, cut_ll_y, cut_ll_x + cut_width, cut_ll_y + cut_height);
  idb_via_master->set_via_shape();
  return idb_via;
}

PGViaGeometry FPInterface::getIDBViaGeometry(idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment)
{
  PGViaGeometry result;
  idb::IdbViaRuleGenerate* idb_via_rule = idb_cut_layer != nullptr ? idb_cut_layer->get_via_rule() : nullptr;
  if (idb_via_rule == nullptr || idb_via_rule->get_cut_rect() == nullptr || idb_via_rule->get_enclosure_bottom() == nullptr
      || idb_via_rule->get_enclosure_top() == nullptr) {
    return result;
  }

  int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  if (cut_size_x <= 0 || cut_size_y <= 0 || idb_via_rule->get_spacing_x() <= 0 || idb_via_rule->get_spacing_y() <= 0) {
    return result;
  }
  int32_t bottom_overhang_1 = std::max(idb_via_rule->get_enclosure_bottom()->get_overhang_1(), 0);
  int32_t bottom_overhang_2 = std::max(idb_via_rule->get_enclosure_bottom()->get_overhang_2(), 0);
  int32_t top_overhang_1 = std::max(idb_via_rule->get_enclosure_top()->get_overhang_1(), 0);
  int32_t top_overhang_2 = std::max(idb_via_rule->get_enclosure_top()->get_overhang_2(), 0);
  int64_t max_cut_num = 0;

  // LEF generated VIA 的 ENCLOSURE 使用长边和短边约束，X/Y 可以交换。
  for (int32_t bottom_swap = 0; bottom_swap < 2; ++bottom_swap) {
    int32_t bottom_enclosure_x = bottom_swap == 0 ? bottom_overhang_1 : bottom_overhang_2;
    int32_t bottom_enclosure_y = bottom_swap == 0 ? bottom_overhang_2 : bottom_overhang_1;
    for (int32_t top_swap = 0; top_swap < 2; ++top_swap) {
      int32_t top_enclosure_x = top_swap == 0 ? top_overhang_1 : top_overhang_2;
      int32_t top_enclosure_y = top_swap == 0 ? top_overhang_2 : top_overhang_1;
      int32_t min_width = cut_size_x + std::max(bottom_enclosure_x, top_enclosure_x) * 2;
      int32_t min_height = cut_size_y + std::max(bottom_enclosure_y, top_enclosure_y) * 2;
      if (pg_segment.get_via_width() < min_width || pg_segment.get_via_height() < min_height) {
        continue;
      }
      auto fit_array = [&](int32_t pitch_x, int32_t pitch_y) {
        return std::make_pair(1 + (pg_segment.get_via_height() - min_height) / pitch_y, 1 + (pg_segment.get_via_width() - min_width) / pitch_x);
      };
      const auto [cut_pitch_x, cut_pitch_y] = resolveArrayCutPitch(idb_cut_layer, idb_via_rule, fit_array);
      const auto [candidate_row_num, candidate_col_num] = fit_array(cut_pitch_x, cut_pitch_y);
      int32_t cut_width = cut_size_x + (candidate_col_num - 1) * cut_pitch_x;
      int32_t cut_height = cut_size_y + (candidate_row_num - 1) * cut_pitch_y;
      int32_t candidate_bottom_x = bottom_enclosure_x;
      int32_t candidate_bottom_y = bottom_enclosure_y;
      int32_t candidate_top_x = top_enclosure_x;
      int32_t candidate_top_y = top_enclosure_y;
      if (!adjustIDBViaEnclosureArea(idb_via_rule->get_layer_bottom(), cut_width, cut_height, pg_segment, candidate_bottom_x, candidate_bottom_y)
          || !adjustIDBViaEnclosureArea(idb_via_rule->get_layer_top(), cut_width, cut_height, pg_segment, candidate_top_x, candidate_top_y)) {
        continue;
      }
      int64_t candidate_cut_num = static_cast<int64_t>(candidate_row_num) * candidate_col_num;
      if (max_cut_num < candidate_cut_num) {
        max_cut_num = candidate_cut_num;
        result.cut_row_num = candidate_row_num;
        result.cut_col_num = candidate_col_num;
        result.bottom_enclosure_x = candidate_bottom_x;
        result.bottom_enclosure_y = candidate_bottom_y;
        result.top_enclosure_x = candidate_top_x;
        result.top_enclosure_y = candidate_top_y;
        result.cut_pitch_x = cut_pitch_x;
        result.cut_pitch_y = cut_pitch_y;
      }
    }
  }
  return result;
}

bool FPInterface::adjustIDBViaEnclosureArea(idb::IdbLayerRouting* idb_layer, int32_t cut_width, int32_t cut_height, PGSegment& pg_segment, int32_t& enclosure_x,
                                            int32_t& enclosure_y)
{
  int32_t min_area = idb_layer->get_area();
  if (min_area <= 0 || (cut_width + 2.0 * enclosure_x) * (cut_height + 2.0 * enclosure_y) >= min_area) {
    return true;
  }

  int32_t grid = std::max(dmInst->get_idb_layout()->get_munufacture_grid(), 1);
  int32_t max_enclosure_x = FPUTIL.alignDown((pg_segment.get_via_width() - cut_width) / 2, grid);
  int32_t max_enclosure_y = FPUTIL.alignDown((pg_segment.get_via_height() - cut_height) / 2, grid);
  if (max_enclosure_x < enclosure_x || max_enclosure_y < enclosure_y) {
    return false;
  }

  // 中间层可能没有同网导线补足面积，仅在原 via 范围内沿两轴尝试扩展，不加宽 rail。
  double best_area = 0.0;
  int32_t best_growth = 0;
  int32_t best_x = enclosure_x;
  int32_t best_y = enclosure_y;
  for (int32_t swap_axis = 0; swap_axis < 2; swap_axis++) {
    int32_t first_cut = swap_axis == 0 ? cut_width : cut_height;
    int32_t second_cut = swap_axis == 0 ? cut_height : cut_width;
    int32_t first_enclosure = swap_axis == 0 ? enclosure_x : enclosure_y;
    int32_t second_enclosure = swap_axis == 0 ? enclosure_y : enclosure_x;
    int32_t first_limit = swap_axis == 0 ? max_enclosure_x : max_enclosure_y;
    int32_t second_limit = swap_axis == 0 ? max_enclosure_y : max_enclosure_x;
    int32_t second_span = second_cut + 2 * second_enclosure;
    int32_t required_first = min_area / second_span + (min_area % second_span != 0);
    first_enclosure = std::min(first_limit, std::max(first_enclosure, FPUTIL.alignUp((required_first - first_cut + 1) / 2, grid)));
    int32_t first_span = first_cut + 2 * first_enclosure;
    int32_t required_second = min_area / first_span + (min_area % first_span != 0);
    second_enclosure = std::max(second_enclosure, FPUTIL.alignUp((required_second - second_cut + 1) / 2, grid));
    if (second_limit < second_enclosure) {
      continue;
    }
    double area = first_span * (second_cut + 2.0 * second_enclosure);
    int32_t growth = first_enclosure + second_enclosure - enclosure_x - enclosure_y;
    if (area < min_area || (best_area > 0.0 && (best_growth < growth || (best_growth == growth && best_area <= area)))) {
      continue;
    }
    best_area = area;
    best_growth = growth;
    best_x = swap_axis == 0 ? first_enclosure : second_enclosure;
    best_y = swap_axis == 0 ? second_enclosure : first_enclosure;
  }
  if (best_area == 0.0) {
    return false;
  }
  enclosure_x = best_x;
  enclosure_y = best_y;
  return true;
}

void FPInterface::resetPGViaAdjustment()
{
  _adjusted_via_count = 0;
}

void FPInterface::adjustPGLineSegmentListByViaEnclosure()
{
  auto* layout = dmInst->get_idb_layout();
  if (layout == nullptr || layout->get_layers() == nullptr) {
    return;
  }
  extendStripesForVias(FPDM.getDatabase().get_pg_segment_list(), _adjusted_via_count, [this](PGSegment& segment) { return getPGViaShapes(segment); });
}

bool FPInterface::adjustLineSegmentByViaEnclosure(std::vector<PGSegment*>& line_segment_list, int32_t enclosure_ll_x, int32_t enclosure_ll_y,
                                                  int32_t enclosure_ur_x, int32_t enclosure_ur_y)
{
  return extendStripeEnds(line_segment_list, enclosure_ll_x, enclosure_ll_y, enclosure_ur_x, enclosure_ur_y);
}

bool FPInterface::outputPGVia(idb::IdbSpecialWire* idb_special_wire, PGSegment& pg_segment)
{
  const auto stack = getPGViaStack(pg_segment);
  if (stack.empty()) {
    return false;
  }
  for (idb::IdbVia* idb_via : stack) {
    idb::IdbSpecialWireSegment* idb_segment = idb_special_wire->add_segment();
    idb_segment->set_is_via(true);
    idb_segment->add_point(pg_segment.get_start_x(), pg_segment.get_start_y());
    idb_segment->set_layer_as_new();
    idb_segment->set_layer(idb_via->get_top_layer_shape().get_layer());
    idb_segment->set_shape_type(idb::IdbWireShapeType::kStripe);
    idb_segment->set_route_width(0);
    idb::IdbVia* idb_via_copy = idb_segment->copy_via(idb_via);
    idb_via_copy->set_coordinate(pg_segment.get_start_x(), pg_segment.get_start_y());
    idb_segment->set_bounding_box();
  }
  return true;
}

}  // namespace ifp
