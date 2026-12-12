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
#pragma once

#include <algorithm>
#include <climits>

#include "IdbCellMaster.h"
#include "IdbObs.h"
#include "IdbTerm.h"
#include "PlanarRect.hpp"
#include "Utility.hpp"

namespace ifp::detail {

inline int32_t coreViaHeightLimit(idb::IdbLayerRouting* routing_layer, const std::vector<idb::IdbCellMaster*>& masters, int32_t via_width, int32_t grid)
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

}  // namespace ifp::detail
