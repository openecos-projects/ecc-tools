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
#include <boost/functional/hash.hpp>
#include <climits>
#include <map>
#include <memory>
#include <vector>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IdbCellMaster.h"
#include "IdbObs.h"
#include "IdbSpecialWire.h"
#include "IdbTerm.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "PGGeometry.hpp"
#include "PGSegment.hpp"
#include "PlanarRect.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace ifp {

namespace {

constexpr size_t kMaxViaCacheEntries = 2048;
constexpr size_t kMaxCachedCuts = 128 * 1024;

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

// Build the index only when a via actually projects past a wire endpoint.
class StripeExtensionCheck
{
 public:
  explicit StripeExtensionCheck(std::vector<PGSegment>& segments) : _segments(segments) {}

  bool accept(const PGSegment& line, const PlanarRect& added)
  {
    if (!_geometry) {
      buildIndex();
    }
    const auto& layer = line.get_layer_name();
    const int32_t net = netId(line.get_net_name());
    const auto it = _database.get_routing_layer_name_to_idx_map().find(layer);
    const int32_t spacing = it == _database.get_routing_layer_name_to_idx_map().end() ? 0 : _database.get_routing_layer_list()[it->second].get_spacing();
    const int32_t length = (line.is_vertical() ? line.get_ur_y() - line.get_ll_y() + added.get_height()
                                              : line.get_ur_x() - line.get_ll_x() + added.get_width());
    const int32_t required = std::max(spacing, FPI.getRoutingLayerSpacing(layer, line.get_width(), length));
    if (!_geometry->clear(layer, added, net, required) || !_halos->clear(layer, added, net, 0)) {
      return false;
    }
    // Later extensions, including those on other nets, see the accepted increment.
    _geometry->add(layer, added, net);
    return true;
  }

 private:
  Database& _database = FPDM.getDatabase();
  std::vector<PGSegment>& _segments;
  std::map<std::string, int32_t> _nets;
  std::optional<PGGeometryIndex> _geometry;
  std::optional<PGGeometryIndex> _halos;

  int32_t netId(const std::string& name) { return _nets.try_emplace(name, _nets.size()).first->second; }

  void buildIndex()
  {
    _nets = _database.get_pg_net_name_to_idx_map();
    const int32_t bin = 32 * _database.get_micron_dbu();
    _geometry.emplace(bin);
    _halos.emplace(bin);
    indexPlacedInstanceGeometry(*_geometry, _database);
    indexRetainedRoutingGeometry(*_geometry, _database, replacedPGSpecialNetNames(_database, FPDM.getConfig()));
    auto index_segments = [&](std::vector<PGSegment>& segments) {
      for (auto& segment : segments) {
        const int32_t net = netId(segment.get_net_name());
        if (segment.is_line()) {
          _geometry->add(segment.get_layer_name(), wireRect(segment), net);
        } else if (segment.get_type() == PGSegmentType::kVia) {
          for (const auto& shape : FPI.getPGViaShapes(segment)) {
            _geometry->add(shape.get_layer_name(), shape, net);
          }
        }
      }
    };
    index_segments(_database.get_pg_segment_list());
    if (&_segments != &_database.get_pg_segment_list()) {
      index_segments(_segments);
    }
    for (const auto& instance : _database.get_instance_list()) {
      if (!instance.get_macro() || !instance.get_placed() || instance.is_delete_instance()) {
        continue;
      }
      PlanarRect halo = instance.get_routing_halo_rect();
      if (halo.get_width() <= 0 || halo.get_height() <= 0) {
        const auto& body = instance.get_bounding_rect();
        const int32_t margin = std::max(0, FPUTIL.transMicronToDBU(FPDM.getConfig().macro_routing_halo, _database.get_micron_dbu()));
        halo.set_rect(body.get_ll_x() - margin, body.get_ll_y() - margin, body.get_ur_x() + margin, body.get_ur_y() + margin);
      }
      const int32_t top = macroTopRoutingOrder(_database, instance);
      for (const auto& layer : _database.get_routing_layer_list()) {
        if (top < 0 || layer.get_order() <= top) {
          _halos->add(layer.get_name(), halo, -1);
        }
      }
    }
  }
};

bool extendStripeEnds(std::vector<PGSegment*>& lines, const PlanarRect& enclosure, StripeExtensionCheck& check)
{
  bool covered = false;
  for (auto* line : lines) {
    if (line->get_type() == PGSegmentType::kRing || (!line->is_vertical() && !line->is_horizontal())) {
      continue;
    }
    const bool vertical = line->is_vertical();
    auto low = [vertical](const PlanarRect& r) { return vertical ? r.get_ll_y() : r.get_ll_x(); };
    auto high = [vertical](const PlanarRect& r) { return vertical ? r.get_ur_y() : r.get_ur_x(); };
    const PlanarRect box = wireRect(*line);
    if (low(box) > high(enclosure) || high(box) < low(enclosure)
        || (vertical ? enclosure.get_ll_x() < box.get_ll_x() || enclosure.get_ur_x() > box.get_ur_x()
                     : enclosure.get_ll_y() < box.get_ll_y() || enclosure.get_ur_y() > box.get_ur_y())) {
      continue;
    }
    const bool forward = vertical ? line->get_start_y() <= line->get_end_y() : line->get_start_x() <= line->get_end_x();
    auto extend = [&](int32_t lo, int32_t hi, bool lower) {
      if (lo >= hi) {
        return;
      }
      const PlanarRect added = vertical ? PlanarRect(box.get_ll_x(), lo, box.get_ur_x(), hi) : PlanarRect(lo, box.get_ll_y(), hi, box.get_ur_y());
      if (!check.accept(*line, added)) {
        return;
      }
      const int32_t value = lower ? lo : hi;
      if (vertical) {
        lower == forward ? line->set_start_y(value) : line->set_end_y(value);
      } else {
        lower == forward ? line->set_start_x(value) : line->set_end_x(value);
      }
    };
    extend(low(enclosure), low(box), true);
    extend(high(box), high(enclosure), false);
    const auto result = wireRect(*line);
    covered |= low(result) <= low(enclosure) && high(result) >= high(enclosure);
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
    if (!pg_segment.is_line() || pg_segment.get_type() == PGSegmentType::kFollowPin || pg_segment.get_type() == PGSegmentType::kRing) {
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

  StripeExtensionCheck check(pg_segment_list);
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
          extendStripeEnds(it->second, shape, check);
        }
      }
      if (!index.horizontal_by_y.empty()) {
        const int32_t min_center = shape.get_ur_y() - index.max_horizontal_half_width;
        const int32_t max_center = shape.get_ll_y() + index.max_horizontal_half_width;
        for (auto it = index.horizontal_by_y.lower_bound(min_center); it != index.horizontal_by_y.end() && it->first <= max_center; ++it) {
          extendStripeEnds(it->second, shape, check);
        }
      }
    }
  }
  adjusted_via_count = via_count;
}

std::vector<idb::IdbLayerCut*> interveningCuts(const std::string& bottom_name, const std::string& top_name)
{
  auto* layout = dmInst->get_idb_layout();
  auto* layers = layout != nullptr ? layout->get_layers() : nullptr;
  if (layers == nullptr) {
    return {};
  }
  auto* bottom = layers->find_layer(bottom_name);
  auto* top = layers->find_layer(top_name);
  if (bottom == nullptr || top == nullptr || !bottom->is_routing() || !top->is_routing() || bottom == top) {
    return {};
  }
  return layers->find_cut_layer_list(bottom_name, top_name);
}

std::vector<idb::IdbLayerCut*> resolvePGViaCutLayers(const PGSegment& segment)
{
  auto cuts = interveningCuts(segment.get_bottom_layer_name(), segment.get_top_layer_name());
  if (cuts.empty() || (!segment.get_cut_layer_name().empty() && (cuts.size() != 1 || cuts.front()->get_name() != segment.get_cut_layer_name()))) {
    return {};
  }
  auto* layers = dmInst->get_idb_layout()->get_layers();
  auto* bottom = layers->find_layer(segment.get_bottom_layer_name());
  auto* top = layers->find_layer(segment.get_top_layer_name());
  if (bottom->get_order() > top->get_order()) {
    std::swap(bottom, top);
  }
  auto* current = bottom;
  for (auto* cut : cuts) {
    auto* rule = cut->get_via_rule();
    if (rule == nullptr || rule->get_layer_bottom() != current || rule->get_layer_cut() != cut || rule->get_layer_top() == nullptr) {
      return {};
    }
    current = rule->get_layer_top();
  }
  if (current != top) {
    return {};
  }
  return cuts;
}

PGCutSpacingRule cutSpacings(idb::IdbLayerCut* cut, const std::vector<idb::IdbLayerCutSpacing*>& spacings)
{
  int32_t diff_spacing = -1;
  int32_t same_spacing = -1;
  for (const auto* entry : spacings) {
    if (entry == nullptr || entry->get_adjacent_cuts().has_value()) {
      continue;
    }
    auto& spacing = entry->get_has_same_net() ? same_spacing : diff_spacing;
    spacing = std::max(spacing, entry->get_spacing());
  }
  PGCutSpacingRule rule;
  rule.diff_net = std::max(0, diff_spacing);
  // iDRC falls back to the first cut class of the last same-layer table.
  if (diff_spacing < 0) {
    for (const auto& table : cut->get_lef58_spacing_table()) {
      if (table == nullptr || table->get_second_layer().has_value()) {
        continue;
      }
      const auto& classes = table->get_cutclass();
      if (classes.get_class_name1_list().empty() || classes.get_class_name2_list().empty()) {
        continue;
      }
      const auto entry = classes.get_cut_spacing(0, 0);
      const auto prl = table->get_prl();
      rule.diff_net = std::max(0, entry.get_cut_spacing1().value_or(0));
      rule.prl = prl ? prl->get_prl() : -1;
      rule.prl_spacing = prl ? entry.get_cut_spacing2().value_or(-1) : -1;
    }
  }
  rule.has_same_net = same_spacing >= 0;
  rule.same_net = rule.has_same_net ? same_spacing : rule.diff_net;
  return rule;
}

// IDB rules can be edited in place without replacing the layout or design.
size_t cutRuleSignature(const std::vector<idb::IdbLayerCut*>& cuts)
{
  size_t hash = 0;
  auto add = [&](auto... values) { (boost::hash_combine(hash, values), ...); };
  for (auto* cut : cuts) {
    auto* rule = cut->get_via_rule();
    add(cut, rule);
    if (rule == nullptr) {
      continue;
    }
    add(rule->get_layer_cut(), rule->get_spacing_x(), rule->get_spacing_y());
    for (auto* layer : {rule->get_layer_bottom(), rule->get_layer_top()}) {
      add(layer, layer != nullptr ? layer->get_area() : 0);
    }
    if (auto* rect = rule->get_cut_rect()) {
      add(rect->get_width(), rect->get_height());
    }
    for (auto* enclosure : {rule->get_enclosure_bottom(), rule->get_enclosure_top()}) {
      add(enclosure);
      if (enclosure != nullptr) {
        add(enclosure->get_overhang_1(), enclosure->get_overhang_2());
      }
    }
    const auto spacings = cut->get_spacings();
    const auto limits = cutSpacings(cut, spacings);
    add(limits.diff_net, limits.same_net, limits.has_same_net, limits.prl, limits.prl_spacing);
    for (const auto* entry : spacings) {
      if (entry != nullptr && entry->get_adjacent_cuts().has_value()) {
        const auto& adjacent = *entry->get_adjacent_cuts();
        add(entry->get_spacing(), entry->get_has_same_net(), adjacent.get_adjacent_cuts(), adjacent.get_cut_within());
      }
    }
    if (auto* array = cut->get_array_spacing()) {
      add(array->get_cut_spacing(), array->get_array_cut_list().size());
      for (const auto& entry : array->get_array_cut_list()) {
        add(entry._array_cut, entry._array_spacing);
      }
    }
  }
  return hash;
}

// Cut pitch of a generated array before any ADJACENTCUTS rule applies. All cuts
// of one array are on the same net, so a SAMENET spacing replaces the plain
// SPACING; ADJACENTCUTS spacings only bind dense arrays (resolveCutArray).
// VIARULE GENERATE SPACING is a centre-to-centre pitch.
std::pair<int32_t, int32_t> resolveCutPitch(idb::IdbLayerCut* cut, idb::IdbViaRuleGenerate* rule)
{
  if (cut == nullptr || rule == nullptr || rule->get_cut_rect() == nullptr) {
    return {0, 0};
  }
  const auto spacings = cut->get_spacings();
  const auto limits = cutSpacings(cut, spacings);
  const int32_t width = rule->get_cut_rect()->get_width();
  const int32_t height = rule->get_cut_rect()->get_height();
  auto pitch = [&](int32_t step, int32_t size, int32_t parallel) {
    int64_t gap = std::max(1, limits.same_net);
    if (limits.sameNetUsesPrl()) {
      gap = std::max(gap, -int64_t(limits.prl));
      if (parallel > limits.prl) {
        gap = std::max<int64_t>(gap, limits.prl_spacing);
      }
    }
    return static_cast<int32_t>(std::clamp<int64_t>(size + gap, step, INT32_MAX));
  };
  return {pitch(rule->get_spacing_x(), width, height), pitch(rule->get_spacing_y(), height, width)};
}

// DEF export centers the array without an ORIGIN offset. For a grid-aligned
// starting edge, the span must have an integral half-span in grid units.
// Try both pitch parities and keep the largest array that fits.
std::pair<int32_t, int32_t> fitCutAxis(int64_t available, int32_t size, int32_t min_pitch, int32_t grid)
{
  if (size % grid != 0 || available < size) {
    return {};
  }
  int32_t best_count = 0;
  int32_t best_pitch = 0;
  const int64_t first = (int64_t(min_pitch) + grid - 1) / grid * grid;
  for (int64_t pitch : {first, first + grid}) {
    if (pitch > INT32_MAX) {
      continue;
    }
    int32_t count = 1 + (available - size) / pitch;
    auto aligned = [&](int32_t n) { return ((size + (n - 1) * pitch) / 2) % grid == 0; };
    if (!aligned(count)) {
      --count;
    }
    if (count > best_count && aligned(count)) {
      best_count = count;
      best_pitch = static_cast<int32_t>(pitch);
    }
  }
  return {best_count, best_pitch};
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

struct CutArrayFit
{
  int32_t row_num = 0;
  int32_t col_num = 0;
  int32_t cut_pitch_x = 0;
  int32_t cut_pitch_y = 0;
};

// Fits a grid-aligned cut array and widens the pitch floor until no
// ADJACENTCUTS rule of the layer binds the resulting array.
CutArrayFit resolveCutArray(idb::IdbLayerCut* idb_cut_layer, idb::IdbViaRuleGenerate* idb_via_rule, int64_t available_x, int64_t available_y,
                            int32_t min_pitch_x, int32_t min_pitch_y, int32_t grid)
{
  const int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  const int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  int32_t floor_x = min_pitch_x;
  int32_t floor_y = min_pitch_y;
  // Each pass strictly raises at least one pitch floor to a rule's spacing,
  // so this ends after at most one pass per ADJACENTCUTS rule.
  while (true) {
    const auto [col_num, cut_pitch_x] = fitCutAxis(available_x, cut_size_x, floor_x, grid);
    const auto [row_num, cut_pitch_y] = fitCutAxis(available_y, cut_size_y, floor_y, grid);
    if (col_num == 0 || row_num == 0) {
      return {};
    }
    bool changed = false;
    for (idb::IdbLayerCutSpacing* rule : idb_cut_layer->get_spacings()) {
      if (rule == nullptr || !violatesAdjacentCuts(*rule, row_num, col_num, cut_size_x, cut_size_y, cut_pitch_x, cut_pitch_y)) {
        continue;
      }
      const int32_t next_x = static_cast<int32_t>(std::min<int64_t>(INT32_MAX, std::max<int64_t>(floor_x, int64_t(cut_size_x) + rule->get_spacing())));
      const int32_t next_y = static_cast<int32_t>(std::min<int64_t>(INT32_MAX, std::max<int64_t>(floor_y, int64_t(cut_size_y) + rule->get_spacing())));
      if (next_x > floor_x || next_y > floor_y) {
        floor_x = next_x;
        floor_y = next_y;
        changed = true;
        break;
      }
    }
    if (!changed) {
      return {row_num, col_num, cut_pitch_x, cut_pitch_y};
    }
  }
}

idb::IdbRect cutBounds(const PGViaTransition& transition)
{
  const auto& geometry = transition.geometry;
  auto* rect = transition.layer->get_via_rule()->get_cut_rect();
  const int32_t width = rect->get_width() + (geometry.cut_col_num - 1) * geometry.cut_pitch_x;
  const int32_t height = rect->get_height() + (geometry.cut_row_num - 1) * geometry.cut_pitch_y;
  return {-width / 2, -height / 2, width - width / 2, height - height / 2};
}

std::string cutPattern(const PGViaTransition& transition)
{
  idb::IdbVias factory;
  return factory.createViaPatternString(transition.geometry.cut_row_num, transition.geometry.cut_col_num, transition.layer->get_array_spacing());
}

// Build off-list so a probe or an infeasible upper transition leaves no DEF master.
std::unique_ptr<idb::IdbVia> makeGeneratedVia(const PGViaTransition& transition)
{
  const auto& geometry = transition.geometry;
  const int32_t cut_row_num = geometry.cut_row_num;
  const int32_t cut_col_num = geometry.cut_col_num;
  auto* idb_cut_layer = transition.layer;
  auto* idb_via_rule = idb_cut_layer->get_via_rule();
  const int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  const int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  auto idb_via = std::make_unique<idb::IdbVia>();
  idb::IdbViaMaster* idb_via_master = idb_via->get_instance();
  idb_via_master->set_type_generate();
  idb::IdbViaMasterGenerate* idb_via_master_generate = idb_via_master->get_master_generate();
  idb_via_master_generate->set_rule_name(idb_via_rule->get_name());
  idb_via_master_generate->set_rule_generate(idb_via_rule);
  idb_via_master_generate->set_layer_bottom(idb_via_rule->get_layer_bottom());
  idb_via_master_generate->set_layer_cut(idb_cut_layer);
  idb_via_master_generate->set_layer_top(idb_via_rule->get_layer_top());
  idb_via_master_generate->set_cut_size(cut_size_x, cut_size_y);
  idb_via_master_generate->set_cut_spacing(geometry.cut_pitch_x - cut_size_x, geometry.cut_pitch_y - cut_size_y);
  idb_via_master_generate->set_cut_row_col(cut_row_num, cut_col_num);
  idb_via_master->set_cut_row_col(cut_row_num, cut_col_num);
  const std::string pattern_string = cutPattern(transition);
  if (!pattern_string.empty()) {
    idb_via_master_generate->set_patttern(pattern_string);
  }
  idb_via_master_generate->set_enclosure_bottom(geometry.bottom_enclosure_x, geometry.bottom_enclosure_y);
  idb_via_master_generate->set_enclosure_top(geometry.top_enclosure_x, geometry.top_enclosure_y);

  const auto bounds = cutBounds(transition);
  for (int32_t row_idx = 0; row_idx < cut_row_num; ++row_idx) {
    for (int32_t col_idx = 0; col_idx < cut_col_num; ++col_idx) {
      if (idb_via_master_generate->get_patttern() != nullptr && !idb_via_master_generate->is_pattern_cut_exist(row_idx, col_idx)) {
        continue;
      }
      const int32_t ll_x = bounds.get_low_x() + col_idx * geometry.cut_pitch_x;
      const int32_t ll_y = bounds.get_low_y() + row_idx * geometry.cut_pitch_y;
      idb_via_master_generate->add_cut_rect(ll_x, ll_y, ll_x + cut_size_x, ll_y + cut_size_y);
    }
  }
  idb_via_master_generate->set_cut_bouding_rect(bounds.get_low_x(), bounds.get_low_y(), bounds.get_high_x(), bounds.get_high_y());
  if (idb_via_master_generate->get_cut_rect_list().empty()) {
    return nullptr;
  }
  idb_via_master->set_via_shape();
  return idb_via;
}

bool validFixedCuts(std::vector<idb::IdbRect*> cuts, idb::IdbLayerCut* layer)
{
  const auto rule = cutSpacings(layer, layer->get_spacings());
  const int64_t spacing = rule.same_net;
  const int64_t prl = -int64_t(rule.prl);
  const int64_t reach = rule.sameNetUsesPrl() ? std::max({spacing, prl, int64_t(rule.prl_spacing)}) : spacing;
  std::sort(cuts.begin(), cuts.end(), [](const auto* a, const auto* b) { return a->get_low_x() < b->get_low_x(); });
  for (size_t i = 0; i < cuts.size(); ++i) {
    const auto* a = cuts[i];
    for (size_t j = i + 1; j < cuts.size(); ++j) {
      const auto* b = cuts[j];
      // Signed gaps preserve parallel overlap for the two iDRC PRL windows.
      const int64_t dx = int64_t(b->get_low_x()) - a->get_high_x();
      if (dx > reach) {
        break;
      }
      const int64_t dy = int64_t(std::max(a->get_low_y(), b->get_low_y())) - std::min(a->get_high_y(), b->get_high_y());
      if ((dx <= 0 && dy <= 0) || (rule.sameNetUsesPrl() && ((dx < prl && dy < rule.prl_spacing) || (dy < prl && dx < rule.prl_spacing)))) {
        return false;
      }
      const int64_t x = std::max<int64_t>(0, dx);
      const int64_t y = std::max<int64_t>(0, dy);
      if (x < spacing && y < spacing && x * x + y * y < spacing * spacing) {
        return false;
      }
    }
  }
  return true;
}

bool compatibleVia(idb::IdbVia& via, const PGViaTransition& expected)
{
  auto* master = via.peek_instance();
  if (master == nullptr || (!master->is_generate() && !master->is_fix())) {
    return false;
  }
  auto* rule = expected.layer->get_via_rule();
  const auto& geometry = expected.geometry;
  const int32_t width = rule->get_cut_rect()->get_width();
  const int32_t height = rule->get_cut_rect()->get_height();
  if (master->is_generate()) {
    auto* gen = master->get_master_generate();
    if (gen == nullptr || gen->get_rule_name() != rule->get_name() || (gen->get_rule_generate() != nullptr && gen->get_rule_generate() != rule)
        || gen->get_layer_bottom() != rule->get_layer_bottom() || gen->get_layer_cut() != expected.layer || gen->get_layer_top() != rule->get_layer_top()
        || gen->get_cut_size_x() != width || gen->get_cut_size_y() != height || gen->get_cut_rows() != geometry.cut_row_num
        || gen->get_cut_cols() != geometry.cut_col_num || gen->get_cut_spcing_x() != geometry.cut_pitch_x - width
        || gen->get_cut_spcing_y() != geometry.cut_pitch_y - height) {
      return false;
    }
    // A published dense master can outlive an edit that now requires a PATTERN.
    const auto pattern = cutPattern(expected);
    if (!pattern.empty() && (gen->get_patttern() == nullptr || gen->get_patttern()->get_pattern_string() != pattern)) {
      return false;
    }
  }
  const auto bounds = cutBounds(expected);
  auto matches_pad = [&](idb::IdbLayerShape* shape, idb::IdbLayerRouting* layer, int32_t x, int32_t y) {
    if (shape == nullptr || shape->get_layer() != layer || shape->get_rect_list_num() != 1) {
      return false;
    }
    const auto* rect = shape->get_rect(0);
    return rect != nullptr && rect->get_low_x() == bounds.get_low_x() - x && rect->get_high_x() == bounds.get_high_x() + x
           && rect->get_low_y() == bounds.get_low_y() - y && rect->get_high_y() == bounds.get_high_y() + y;
  };
  auto* cuts = master->get_cut_layer_shape();
  if (!matches_pad(master->get_bottom_layer_shape(), rule->get_layer_bottom(), geometry.bottom_enclosure_x, geometry.bottom_enclosure_y)
      || !matches_pad(master->get_top_layer_shape(), rule->get_layer_top(), geometry.top_enclosure_x, geometry.top_enclosure_y)
      || cuts == nullptr || cuts->get_layer() != expected.layer || cuts->get_rect_list().empty()) {
    return false;
  }
  auto* layout = dmInst->get_idb_layout();
  const int32_t grid = master->is_fix() && layout != nullptr ? std::max(1, layout->get_munufacture_grid()) : 1;
  for (const auto* rect : cuts->get_rect_list()) {
    if (rect == nullptr || int64_t(rect->get_high_x()) - rect->get_low_x() != width || int64_t(rect->get_high_y()) - rect->get_low_y() != height
        || rect->get_low_x() < bounds.get_low_x() || rect->get_low_y() < bounds.get_low_y() || rect->get_high_x() > bounds.get_high_x()
        || rect->get_high_y() > bounds.get_high_y()
        || (grid > 1 && (rect->get_low_x() % grid || rect->get_low_y() % grid || rect->get_high_x() % grid || rect->get_high_y() % grid))) {
      return false;
    }
  }
  return !master->is_fix() || validFixedCuts(cuts->get_rect_list(), expected.layer);
}

struct PlannedVia
{
  idb::IdbVia* existing = nullptr;
  std::unique_ptr<idb::IdbVia> pending;

  idb::IdbVia* get() const { return existing != nullptr ? existing : pending.get(); }
  idb::IdbVia* publish(idb::IdbVias& vias) { return existing != nullptr ? existing : vias.add_via(pending.release()); }
};

std::string viaName(idb::IdbLayerCut* cut, const PGSegment& segment)
{
  return cut->get_name() + "_" + std::to_string(segment.get_via_width()) + "x" + std::to_string(segment.get_via_height());
}

idb::IdbVia* findCompatibleVia(idb::IdbVias* vias, const PGViaTransition& transition, std::string& name)
{
  name = transition.name;
  if (vias == nullptr || vias->get_via_list().empty()) {
    return nullptr;
  }
  for (size_t suffix = 1; auto* existing = vias->find_via(name); ++suffix) {
    if (compatibleVia(*existing, transition)) {
      return existing;
    }
    name = transition.name + "_IFP_" + std::to_string(suffix);
  }
  return nullptr;
}

PlannedVia planVia(idb::IdbVias* vias, const PGViaTransition& transition)
{
  std::string name;
  if (auto* existing = findCompatibleVia(vias, transition, name)) {
    return {existing, nullptr};
  }
  auto via = makeGeneratedVia(transition);
  if (via != nullptr) {
    via->set_name(name);
  }
  return {nullptr, std::move(via)};
}

std::vector<PlannedVia> planViaStack(idb::IdbVias* vias, const std::vector<PGViaTransition>& transitions)
{
  std::vector<PlannedVia> stack;
  stack.reserve(transitions.size());
  for (const auto& transition : transitions) {
    auto via = planVia(vias, transition);
    if (via.get() == nullptr) {
      return {};
    }
    stack.push_back(std::move(via));
  }
  return stack;
}

std::vector<InstancePinShape> placeViaShapes(const PGSegment& segment, const std::vector<PGViaLayerRect>& relative_shapes)
{
  std::vector<InstancePinShape> shapes;
  shapes.reserve(relative_shapes.size());
  for (const auto& rect : relative_shapes) {
    auto& shape = shapes.emplace_back();
    shape.set_layer_name(rect.layer_name);
    shape.set_rect(segment.get_start_x() + rect.ll_x, segment.get_start_y() + rect.ll_y, segment.get_start_x() + rect.ur_x, segment.get_start_y() + rect.ur_y);
  }
  return shapes;
}

}  // namespace

std::vector<std::string> FPInterface::getPGViaCutLayerNames(const std::string& bottom_layer_name, const std::string& top_layer_name)
{
  std::vector<std::string> names;
  for (auto* cut : interveningCuts(bottom_layer_name, top_layer_name)) {
    names.push_back(cut->get_name());
  }
  return names;
}

std::pair<int32_t, int32_t> FPInterface::getPGViaCutPitch(const std::string& cut_layer_name)
{
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_layout == nullptr || idb_layout->get_layers() == nullptr) {
    return {0, 0};
  }
  auto* cut = dynamic_cast<idb::IdbLayerCut*>(idb_layout->get_layers()->find_layer(cut_layer_name));
  if (cut == nullptr || cut->get_via_rule() == nullptr || cut->get_via_rule()->get_cut_rect() == nullptr) {
    return {0, 0};
  }
  return resolveCutPitch(cut, cut->get_via_rule());
}

PGCutSpacingRule FPInterface::getCutLayerSpacingRule(const std::string& cut_layer_name)
{
  auto* layout = dmInst->get_idb_layout();
  auto* layers = layout != nullptr ? layout->get_layers() : nullptr;
  auto* cut = layers != nullptr ? dynamic_cast<idb::IdbLayerCut*>(layers->find_layer(cut_layer_name)) : nullptr;
  return cut != nullptr ? cutSpacings(cut, cut->get_spacings()) : PGCutSpacingRule{};
}

int32_t FPInterface::getCutLayerSpacing(const std::string& cut_layer_name, bool same_net)
{
  const auto rule = getCutLayerSpacingRule(cut_layer_name);
  return same_net ? rule.same_net : rule.diff_net;
}

void FPInterface::clearPGViaCaches()
{
  _pg_via_min_size_cache.clear();
  _pg_via_stack_cache.clear();
  _pg_via_plan_cache.clear();
  _pg_via_cached_cuts = 0;
  _core_obs_max_via_height_cache.clear();
}

FPInterface::PGViaKey FPInterface::getPGViaKey(const PGSegment& segment)
{
  auto* layout = dmInst->get_idb_layout();
  return {layout, dmInst->get_idb_design(), layout != nullptr ? std::max(layout->get_munufacture_grid(), 1) : 1,
          segment.get_bottom_layer_name(), segment.get_top_layer_name(), segment.get_cut_layer_name(),
          segment.get_via_width(), segment.get_via_height(), segment.is_followpin_via(),
          cutRuleSignature(interveningCuts(segment.get_bottom_layer_name(), segment.get_top_layer_name()))};
}

const std::vector<PGViaTransition>& FPInterface::getPGViaTransitions(const PGSegment& segment, const PGViaKey& key)
{
  if (auto it = _pg_via_stack_cache.find(key); it != _pg_via_stack_cache.end()) {
    return it->second;
  }
  std::vector<PGViaTransition> transitions;
  for (auto* cut : resolvePGViaCutLayers(segment)) {
    auto effective = resolveEffectiveViaSegment(cut, segment);
    const auto geometry = getIDBViaGeometry(cut, effective);
    if (geometry.cut_row_num == 0 || geometry.cut_col_num == 0) {
      transitions.clear();
      break;
    }
    transitions.push_back({cut, viaName(cut, effective), geometry});
  }
  if (transitions.empty()) {
    static const std::vector<PGViaTransition> empty;
    return empty;
  }
  if (_pg_via_stack_cache.size() >= kMaxViaCacheEntries) {
    _pg_via_stack_cache.clear();
  }
  return _pg_via_stack_cache.emplace(key, std::move(transitions)).first->second;
}

size_t FPInterface::getPGViaCutCount(PGSegment& pg_segment)
{
  auto* design = dmInst->get_idb_design();
  auto* vias = design != nullptr ? design->get_via_list() : nullptr;
  size_t total = 0;
  for (const auto& transition : getPGViaTransitions(pg_segment, getPGViaKey(pg_segment))) {
    std::string name;
    if (auto* existing = findCompatibleVia(vias, transition, name)) {
      total += existing->peek_instance()->get_cut_layer_shape()->get_rect_list().size();
      continue;
    }
    const size_t rows = transition.geometry.cut_row_num;
    const size_t cols = transition.geometry.cut_col_num;
    const auto pattern = cutPattern(transition);
    if (pattern.empty()) {
      total += rows * cols;
      continue;
    }
    idb::IdbViaMasterRulePattern occupancy;
    occupancy.set_pattern(pattern, rows, cols);
    size_t occupied = 0;
    for (size_t row = 0; row < rows; ++row) {
      for (size_t col = 0; col < cols; ++col) {
        occupied += occupancy.is_cut_exist(row, col);
      }
    }
    if (occupied == 0) {
      return 0;
    }
    total += occupied;
  }
  return total;
}

std::shared_ptr<const PGViaPlan> FPInterface::getPGViaPlan(const PGSegment& segment)
{
  const auto key = getPGViaKey(segment);
  const auto& transitions = getPGViaTransitions(segment, key);
  if (transitions.empty()) {
    return nullptr;
  }
  auto* design = dmInst->get_idb_design();
  auto* vias = design != nullptr ? design->get_via_list() : nullptr;
  // Only cache unshadowed technology geometry. Check names in the live list
  // even when reset and repopulation leave its address and size unchanged.
  const bool cacheable = vias == nullptr || vias->get_via_list().empty()
                         || std::none_of(transitions.begin(), transitions.end(), [&](const auto& t) { return vias->find_via(t.name) != nullptr; });
  if (cacheable) {
    if (auto it = _pg_via_plan_cache.find(key); it != _pg_via_plan_cache.end()) {
      return it->second;
    }
  }
  const auto stack = planViaStack(cacheable ? nullptr : vias, transitions);
  if (stack.empty()) {
    return nullptr;
  }
  auto plan = std::make_shared<PGViaPlan>();
  plan->metal_shapes.reserve(stack.size() * 2);
  for (const auto& transition : stack) {
    auto* via = transition.get();
    // IDB's instance accessors include its placement. Store just the offsets.
    const int32_t x = via->get_coordinate()->get_x();
    const int32_t y = via->get_coordinate()->get_y();
    auto append = [x, y](idb::IdbLayerShape shape, std::vector<PGViaLayerRect>& out) {
      for (const auto* rect : shape.get_rect_list()) {
        out.push_back({shape.get_layer()->get_name(), rect->get_low_x() - x, rect->get_low_y() - y, rect->get_high_x() - x, rect->get_high_y() - y});
      }
    };
    append(via->get_bottom_layer_shape(), plan->metal_shapes);
    append(via->get_top_layer_shape(), plan->metal_shapes);
    append(via->get_cut_layer_shape(), plan->cut_shapes);
  }
  // Limit both the number of speculative sizes and the total retained cuts.
  if (cacheable && plan->cut_shapes.size() <= kMaxCachedCuts) {
    if (_pg_via_plan_cache.size() >= kMaxViaCacheEntries || _pg_via_cached_cuts + plan->cut_shapes.size() > kMaxCachedCuts) {
      _pg_via_plan_cache.clear();
      _pg_via_cached_cuts = 0;
    }
    _pg_via_cached_cuts += plan->cut_shapes.size();
    _pg_via_plan_cache.emplace(key, plan);
  }
  return plan;
}

std::vector<InstancePinShape> FPInterface::getPGViaShapes(PGSegment& pg_segment)
{
  const auto plan = getPGViaPlan(pg_segment);
  return plan != nullptr ? placeViaShapes(pg_segment, plan->metal_shapes) : std::vector<InstancePinShape>{};
}

std::vector<InstancePinShape> FPInterface::getPGViaCutShapes(PGSegment& pg_segment)
{
  const auto plan = getPGViaPlan(pg_segment);
  return plan != nullptr ? placeViaShapes(pg_segment, plan->cut_shapes) : std::vector<InstancePinShape>{};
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
  const int32_t grid = std::max(idb_layout->get_munufacture_grid(), 1);
  const CoreObsViaCapKey cache_key{idb_layout, routing_layer, via_width, grid, masters.size(), rule_sig};
  auto cache_iter = _core_obs_max_via_height_cache.find(cache_key);
  if (cache_iter != _core_obs_max_via_height_cache.end()) {
    return cache_iter->second;
  }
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
  return buildIDBVia(viaName(idb_cut_layer, effective_segment), idb_cut_layer, effective_segment);
}

idb::IdbVia* FPInterface::buildIDBVia(std::string via_name, idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment)
{
  auto* design = dmInst->get_idb_design();
  auto* vias = design != nullptr ? design->get_via_list() : nullptr;
  if (vias == nullptr || idb_cut_layer == nullptr) {
    return nullptr;
  }
  const auto geometry = getIDBViaGeometry(idb_cut_layer, pg_segment);
  if (geometry.cut_row_num == 0 || geometry.cut_col_num == 0) {
    return nullptr;
  }
  auto via = planVia(vias, {idb_cut_layer, std::move(via_name), geometry});
  return via.get() != nullptr ? via.publish(*vias) : nullptr;
}

std::vector<idb::IdbVia*> FPInterface::getPGViaStack(PGSegment& pg_segment)
{
  auto* design = dmInst->get_idb_design();
  auto* vias = design != nullptr ? design->get_via_list() : nullptr;
  if (vias == nullptr) {
    return {};
  }
  auto planned = planViaStack(vias, getPGViaTransitions(pg_segment, getPGViaKey(pg_segment)));
  if (planned.empty()) {
    return {};
  }

  // No publication until every transition has a compatible or fully built master.
  std::vector<idb::IdbVia*> stack;
  stack.reserve(planned.size());
  for (auto& via : planned) {
    stack.push_back(via.publish(*vias));
  }
  return stack;
}

std::pair<int32_t, int32_t> FPInterface::getPGViaMinSize(const std::string& bottom_layer_name, const std::string& top_layer_name)
{
  const auto cuts = interveningCuts(bottom_layer_name, top_layer_name);
  if (cuts.empty()) {
    return {0, 0};
  }
  const auto cache_key = std::make_tuple(bottom_layer_name, top_layer_name, cutRuleSignature(cuts));
  if (auto it = _pg_via_min_size_cache.find(cache_key); it != _pg_via_min_size_cache.end()) {
    return it->second;
  }
  int32_t required_width = 0;
  int32_t required_height = 0;
  for (auto* cut : cuts) {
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

PGViaGeometry FPInterface::getIDBViaGeometry(idb::IdbLayerCut* idb_cut_layer, PGSegment& pg_segment)
{
  PGViaGeometry result;
  idb::IdbViaRuleGenerate* idb_via_rule = idb_cut_layer != nullptr ? idb_cut_layer->get_via_rule() : nullptr;
  if (idb_via_rule == nullptr || idb_via_rule->get_layer_bottom() == nullptr || idb_via_rule->get_layer_top() == nullptr
      || idb_via_rule->get_layer_cut() != idb_cut_layer || idb_via_rule->get_cut_rect() == nullptr || idb_via_rule->get_enclosure_bottom() == nullptr
      || idb_via_rule->get_enclosure_top() == nullptr) {
    return result;
  }

  int32_t cut_size_x = idb_via_rule->get_cut_rect()->get_width();
  int32_t cut_size_y = idb_via_rule->get_cut_rect()->get_height();
  if (cut_size_x <= 0 || cut_size_y <= 0 || idb_via_rule->get_spacing_x() <= 0 || idb_via_rule->get_spacing_y() <= 0) {
    return result;
  }
  const auto [min_pitch_x, min_pitch_y] = resolveCutPitch(idb_cut_layer, idb_via_rule);
  auto* layout = dmInst->get_idb_layout();
  const int32_t grid = layout != nullptr ? std::max(1, layout->get_munufacture_grid()) : 1;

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
      const int64_t available_x = pg_segment.get_via_width() - 2LL * std::max(bottom_enclosure_x, top_enclosure_x);
      const int64_t available_y = pg_segment.get_via_height() - 2LL * std::max(bottom_enclosure_y, top_enclosure_y);
      const auto fitted = resolveCutArray(idb_cut_layer, idb_via_rule, available_x, available_y, min_pitch_x, min_pitch_y, grid);
      if (fitted.col_num == 0 || fitted.row_num == 0) {
        continue;
      }
      const int32_t candidate_row_num = fitted.row_num;
      const int32_t candidate_col_num = fitted.col_num;
      const int32_t cut_pitch_x = fitted.cut_pitch_x;
      const int32_t cut_pitch_y = fitted.cut_pitch_y;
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

void FPInterface::applyViaEnclosureAdjustment(std::vector<PGSegment>& segments)
{
  auto* layout = dmInst->get_idb_layout();
  if (layout == nullptr || layout->get_layers() == nullptr) {
    return;
  }
  size_t adjusted = 0;
  extendStripesForVias(segments, adjusted, [this](PGSegment& segment) { return getPGViaShapes(segment); });
}

bool FPInterface::adjustLineSegmentByViaEnclosure(std::vector<PGSegment*>& line_segment_list, int32_t enclosure_ll_x, int32_t enclosure_ll_y,
                                                  int32_t enclosure_ur_x, int32_t enclosure_ur_y)
{
  StripeExtensionCheck check(FPDM.getDatabase().get_pg_segment_list());
  return extendStripeEnds(line_segment_list, {enclosure_ll_x, enclosure_ll_y, enclosure_ur_x, enclosure_ur_y}, check);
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
