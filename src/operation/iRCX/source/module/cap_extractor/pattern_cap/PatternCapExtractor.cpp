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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "PatternCapExtractor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CrossingFringe.hpp"
#include "DataManager.hpp"
#include "ExactCrossCoverage.hpp"
#include "FieldStackAdapter.hpp"
#include "GeometricCouplingScale.hpp"
#include "Logger.hpp"
#include "MultiNeighborCache.hpp"
#include "PatchCoverage.hpp"
#include "PatternCapBundle.hpp"
#include "ProcessBinding.hpp"
#include "ReciprocalCap.hpp"
#include "RetentionAndXLayer.hpp"
#include "StudyPatternGrid.hpp"
#include "Utility.hpp"

namespace ircx::pattern_cap {
namespace {

struct CrossSpan
{
  int32_t lo;
  int32_t hi;
  int32_t below_lid;  // 0 = SUBSTRATE
  int32_t above_lid;  // 0 = none ("-")
};

struct LayerSpans
{
  int32_t layer_idx;
  std::vector<std::pair<int32_t, int32_t>> segs;
};

std::vector<CrossSpan> mergeExactCrossSpans(int32_t lo, int32_t hi, const std::vector<LayerSpans>& below_layers,
                                            const std::vector<LayerSpans>& above_layers)
{
  if (hi <= lo) return {};
  std::vector<int32_t> bp;
  bp.reserve(2 + below_layers.size() * 8 + above_layers.size() * 8);
  bp.push_back(lo);
  bp.push_back(hi);
  for (const auto& l : below_layers) {
    for (const auto& s : l.segs) {
      bp.push_back(std::max(lo, s.first));
      bp.push_back(std::min(hi, s.second));
    }
  }
  for (const auto& l : above_layers) {
    for (const auto& s : l.segs) {
      bp.push_back(std::max(lo, s.first));
      bp.push_back(std::min(hi, s.second));
    }
  }
  std::sort(bp.begin(), bp.end());
  bp.erase(std::unique(bp.begin(), bp.end()), bp.end());

  std::vector<std::size_t> b_cur(below_layers.size(), 0);
  std::vector<std::size_t> a_cur(above_layers.size(), 0);
  auto first_layer = [](const std::vector<LayerSpans>& layers, std::vector<std::size_t>& curs, int32_t a, int32_t b) {
    for (std::size_t i = 0; i < layers.size(); ++i) {
      const auto& segs = layers[i].segs;
      auto& idx = curs[i];
      while (idx < segs.size() && segs[idx].second <= a) ++idx;
      if (idx < segs.size() && segs[idx].first < b && segs[idx].second > a) {
        return layers[i].layer_idx;
      }
    }
    return 0;
  };

  std::vector<CrossSpan> out;
  out.reserve(bp.size());
  for (std::size_t i = 0; i + 1 < bp.size(); ++i) {
    const int32_t a = bp[i];
    const int32_t b = bp[i + 1];
    if (b <= a) continue;
    const int32_t blw = first_layer(below_layers, b_cur, a, b);
    const int32_t abv = first_layer(above_layers, a_cur, a, b);
    if (!out.empty() && out.back().hi == a && out.back().below_lid == blw && out.back().above_lid == abv) {
      out.back().hi = b;
    } else {
      out.push_back({a, b, blw, abv});
    }
  }
  return out;
}

struct DirectedLateralObs
{
  int32_t first;
  int32_t second;
  int32_t corner;
  int32_t lo;
  int32_t hi;
  double cap;
};

struct DirectedCrossObs
{
  int32_t first;
  int32_t second;
  int32_t corner;
  double cap;
};

struct CornerTableBundle
{
  std::shared_ptr<const PatternCapLibrary> base_lib;
  std::shared_ptr<const FinitePatternLibrary> finite_lib;
  std::shared_ptr<const FallbackPatternGrid> fallback_grid;
  std::shared_ptr<const CrossLayerTable> xlayer_table;
  std::shared_ptr<const RetentionCurve> retention_curve;
};

}  // namespace

void extractPatternCapacitance()
{
  namespace gtl = boost::polygon;

  Database& database = RCXDM.getDatabase();
  LayoutData& layout_data = database.get_layout_data();
  LayerTable& layer_table = database.get_layer_table();
  TopoPool& orig_pool = database.get_topo_pool();

  const int32_t corner_num = static_cast<int32_t>(database.get_corner_data_list().size());
  const int32_t net_num = layout_data.get_regular_net_num();
  const int32_t dbu_per_micron = layout_data.get_dbu_per_micron();
  const auto& routing_layers = layout_data.get_routing_layer_map();
  const int32_t min_lid = routing_layers.empty() ? 0 : routing_layers.begin()->first;
  const int32_t max_lid = routing_layers.empty() ? 0 : routing_layers.rbegin()->first;
  const int32_t thread_num = RCXUTIL.getThreadNum(net_num, RCXDM.getConfig().thread_number);

  database.get_rc_data().initCapacitance(corner_num, net_num, orig_pool);
  if (corner_num == 0) {
    return;
  }

  using Clock = std::chrono::steady_clock;
  auto elapsed_s = [](Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
  };
  const auto t_start = Clock::now();

  // 1. Validate topology-affecting config consistency across corners & build capacitance-only topology
  const PatternCapConfig& primary_cfg = database.get_corner_data_list().front().get_pattern_cap_config();
  for (int32_t c = 1; c < corner_num; ++c) {
    const auto& other = database.get_corner_data_list()[static_cast<std::size_t>(c)].get_pattern_cap_config();
    if (other.patch_coverage != primary_cfg.patch_coverage || other.via_pad_union != primary_cfg.via_pad_union ||
        other.via_pad_skip_pin != primary_cfg.via_pad_skip_pin || other.pin_metal_union != primary_cfg.pin_metal_union ||
        other.stdcell_obs_context != primary_cfg.stdcell_obs_context ||
        other.power_via_context != primary_cfg.power_via_context ||
        other.stdcell_pg_pin_context != primary_cfg.stdcell_pg_pin_context) {
      RCXLOG.error(Loc::current(), "PatternCapExtractor: topology context options (patch_coverage, via_pad_union, "
                                   "stdcell_obs_context, power_via_context) must match across all corners");
    }
  }
  PatchTopology patch_topo = buildCapTopology(layout_data, orig_pool, primary_cfg, thread_num);
  const auto t_topo = Clock::now();
  TopoPool& cap_pool = patch_topo.topology;
  RCXLOG.info(Loc::current(), "PatternCapExtractor: cap_edges=", cap_pool.get_edge_pool().size(),
              ", special_edges=", cap_pool.get_special_edge_pool().size(), " (obs=", patch_topo.added_obs_edges,
              ", pvia=", patch_topo.added_pvia_edges, "), patches=", patch_topo.patches,
              ", changed_layers=", patch_topo.changed_layers, ", topo_s=", elapsed_s(t_start, t_topo));

  // 2. Build 2D spatial index in parallel with loading corner 0's tables
  using BundleCacheKey = std::tuple<std::string, bool, std::string>;
  std::map<BundleCacheKey, PatternCapBundle> bundle_cache;
  std::map<std::pair<std::string, std::string>, std::shared_ptr<const FinitePatternLibrary>> finite_cache;
  std::map<std::string, std::shared_ptr<const FallbackPatternGrid>> grid_cache;
  std::map<std::string, std::shared_ptr<const CrossLayerTable>> xlayer_cache;
  std::map<std::string, std::shared_ptr<const RetentionCurve>> retention_cache;

  std::unique_ptr<MultiNeighborCache> multi_ptr;
  PatternCapBundle c0_bundle;
  std::shared_ptr<const FinitePatternLibrary> c0_finite;
  std::string err_idx, err_base, err_finite;

  const int32_t setup_threads = std::min<int32_t>(3, std::max<int32_t>(1, RCXDM.getConfig().thread_number));
#pragma omp parallel sections num_threads(setup_threads)
  {
#pragma omp section
    {
      try {
        multi_ptr = std::make_unique<MultiNeighborCache>(cap_pool, &layer_table);
      } catch (const std::exception& ex) {
        err_idx = ex.what();
      }
    }
#pragma omp section
    {
      try {
        c0_bundle = loadPatternCapBundleFile(primary_cfg.pattern_table_path, primary_cfg.green_coords,
                                             primary_cfg.finite_interpolation);
      } catch (const std::exception& ex) {
        err_base = ex.what();
      }
    }
#pragma omp section
    {
      if (!primary_cfg.finite_table_path.empty()) {
        try {
          c0_finite = std::make_shared<const FinitePatternLibrary>(primary_cfg.finite_table_path,
                                                                   primary_cfg.finite_interpolation);
        } catch (const std::exception& ex) {
          err_finite = ex.what();
        }
      }
    }
  }
  if (!err_idx.empty()) RCXLOG.error(Loc::current(), "PatternCapExtractor spatial index failed: ", err_idx);
  if (!err_base.empty()) RCXLOG.error(Loc::current(), "PatternCapExtractor base table load failed: ", err_base);
  if (!err_finite.empty()) RCXLOG.error(Loc::current(), "PatternCapExtractor finite table load failed: ", err_finite);

  bundle_cache[{primary_cfg.pattern_table_path, primary_cfg.green_coords, primary_cfg.finite_interpolation}] = c0_bundle;
  if (c0_finite) {
    finite_cache[{primary_cfg.finite_table_path, primary_cfg.finite_interpolation}] = c0_finite;
  }
  MultiNeighborCache& multi = *multi_ptr;

  auto loadCornerTables = [&](const PatternCapConfig& cfg) -> CornerTableBundle {
    CornerTableBundle b;
    const BundleCacheKey bkey{cfg.pattern_table_path, cfg.green_coords, cfg.finite_interpolation};
    auto bit = bundle_cache.find(bkey);
    if (bit == bundle_cache.end()) {
      bit = bundle_cache
                .emplace(bkey, loadPatternCapBundleFile(cfg.pattern_table_path, cfg.green_coords,
                                                        cfg.finite_interpolation))
                .first;
    }
    const PatternCapBundle& loaded = bit->second;
    b.base_lib = loaded.base_lib;
    b.finite_lib = loaded.finite_lib;
    b.fallback_grid = loaded.fallback_grid;
    b.xlayer_table = loaded.xlayer_table;
    b.retention_curve = loaded.retention_curve;

    if (!cfg.finite_table_path.empty()) {
      const auto k = std::make_pair(cfg.finite_table_path, cfg.finite_interpolation);
      auto& entry = finite_cache[k];
      if (!entry) {
        entry = std::make_shared<const FinitePatternLibrary>(cfg.finite_table_path, cfg.finite_interpolation);
      }
      b.finite_lib = entry;
    }
    if (!cfg.fallback_grid_path.empty()) {
      auto& entry = grid_cache[cfg.fallback_grid_path];
      if (!entry) {
        entry = std::make_shared<const FallbackPatternGrid>(cfg.fallback_grid_path);
      }
      b.fallback_grid = entry;
    }
    if (!cfg.xlayer_table_path.empty()) {
      auto& entry = xlayer_cache[cfg.xlayer_table_path];
      if (!entry) {
        entry = std::make_shared<const CrossLayerTable>(cfg.xlayer_table_path);
      }
      b.xlayer_table = entry;
    } else if (!b.xlayer_table) {
      b.xlayer_table = std::make_shared<const CrossLayerTable>();
    }
    if (!cfg.retention_file_path.empty()) {
      auto& entry = retention_cache[cfg.retention_file_path];
      if (!entry) {
        entry = std::make_shared<const RetentionCurve>(cfg.retention_file_path);
      }
      b.retention_curve = entry;
    } else if (!b.retention_curve) {
      b.retention_curve = std::make_shared<const RetentionCurve>();
    }
    return b;
  };

  const auto t_multi = Clock::now();
  RCXLOG.info(Loc::current(), "PatternCapExtractor setup: multi_s=", elapsed_s(t_topo, t_multi),
              ", etched_cross=", primary_cfg.etched_cross ? 1 : 0, ", cross_ext=", primary_cfg.cross_extension);

  // Per-corner per-net ground caps on cap_topology + per-net coupling lists
  std::vector<std::vector<std::vector<double>>> cap_gcap(
      static_cast<std::size_t>(corner_num), std::vector<std::vector<double>>(static_cast<std::size_t>(net_num)));
  for (int32_t c = 0; c < corner_num; ++c) {
    for (int32_t n = 0; n < net_num; ++n) {
      cap_gcap[static_cast<std::size_t>(c)][static_cast<std::size_t>(n)].assign(cap_pool.get_net_edge_list(n).size(),
                                                                                0.0);
    }
  }
  std::vector<std::vector<DirectedLateralObs>> directed_lateral(static_cast<std::size_t>(net_num));
  std::vector<std::vector<DirectedCrossObs>> directed_cross(static_cast<std::size_t>(net_num));

  const TopoEdge* const cap_edge_base = cap_pool.get_edge_pool().data();
  auto capEdgeGlobalIdx = [&](const TopoEdge* e) -> int32_t { return static_cast<int32_t>(e - cap_edge_base); };

  constexpr int32_t kCrossLayerDelta = 3;

  // 3. Extract each corner
  for (int32_t corner_idx = 0; corner_idx < corner_num; ++corner_idx) {
    CornerData& corner = database.get_corner_data_list()[static_cast<std::size_t>(corner_idx)];
    const PatternCapConfig& cfg = corner.get_pattern_cap_config();

    const CornerTableBundle tables = loadCornerTables(cfg);
    multi.bindCorner(cfg, tables.base_lib, tables.finite_lib);

    const std::string_view cross_ext_sv = cfg.cross_extension;
    const bool half_width = (cross_ext_sv == "half_width");
    const bool half_target_width = (cross_ext_sv == "half_target_width");
    const bool process_edge_floor = (cross_ext_sv == "process_edge_floor");
    const bool process_edge_unclamped = (cross_ext_sv == "process_edge_unclamped");
    const bool process_gap_fringe = (cross_ext_sv == "process_gap_fringe");
    const bool etched_process_edge = (cross_ext_sv == "etched_process_edge");
    const bool process_fringe = (cross_ext_sv == "process_fringe");
    const bool process_edge = isProcessCrossExtension(cross_ext_sv);
    const bool etched_cross = cfg.etched_cross;

    const bool hns_enabled = cfg.half_node_scale;
    const bool add_via_cap = cfg.via_3d_cap;
    const bool skip_pin_via_cap = cfg.via_3d_skip_pin_via;
    const double via_cap_scale = cfg.via_3d_scale;
    const double cross_fringe_factor = cfg.cross_fringe_factor;
    const bool corridor_signed = cfg.corridor_signed;
    const bool retention_exact_layer = cfg.retention_exact_layer;
    const bool xlayer_special_full = cfg.xlayer_special_full;
    const double xlayer_gnd_sub = cfg.xlayer_gnd_sub;

    const std::string_view cross_same_sv = cfg.cross_same_orient;
    const bool cross_same_special = (cross_same_sv == "special" || cross_same_sv == "special_adj");
    const bool cross_same_all = (cross_same_sv == "all" || cross_same_sv == "all_adj");
    const bool cross_same_adj_only = (cross_same_sv == "special_adj" || cross_same_sv == "all_adj");
    const bool cross_same_m1_only = (cross_same_sv == "m1");
    const bool cross_same_enabled = cross_same_special || cross_same_all || cross_same_m1_only;

    const double eol_scale = cfg.eol_3d_scale;
    const bool add_eol_cap = (eol_scale > 0.0);
    const bool crossing_transmission = cfg.crossing_transmission;
    const bool retention_upper = cfg.retention_upper;
    const int xlayer_min_span = cfg.xlayer_min_span;
    const int xlayer_max_span = cfg.xlayer_max_span;
    const double xlayer_max_gap = cfg.xlayer_max_gap;
    const double xlayer_max_gap_smin_ratio = cfg.xlayer_max_gap_smin_ratio;

    const double hns = hns_enabled ? corner.get_half_node_scale_factor() : 1.0;
    const double micron_per_dbu = (1.0 / static_cast<double>(dbu_per_micron)) * hns;

    const field_solver::FieldStack fstack =
        field_solver::FieldStackAdapter::buildFromLayerTable(*corner.get_process_technology(), layer_table);
    std::vector<int32_t> ordered_design_lids;
    ordered_design_lids.reserve(fstack.routing_layers.size());
    std::unordered_map<int32_t, const field_solver::FieldLayer*> design_to_flayer;
    std::unordered_map<int32_t, std::int64_t> etch_delta_dbu;
    std::map<int32_t, CrossingLayerGeometry> cross_geom;
    for (const auto& fl : fstack.routing_layers) {
      if (fl.design_layer_idx > 0) {
        ordered_design_lids.push_back(fl.design_layer_idx);
        design_to_flayer[fl.design_layer_idx] = &fl;
        const double se = fl.capacitive_etch;
        const std::int64_t delta_dbu = etched_cross ? -std::llround(se / micron_per_dbu) : 0;
        etch_delta_dbu[fl.design_layer_idx] = delta_dbu;
        const double w_eff = etched_cross ? std::max(0.001, fl.wmin - 2.0 * se) : fl.wmin;
        cross_geom[fl.design_layer_idx] = CrossingLayerGeometry{
            (etched_process_edge || process_edge_floor || process_edge_unclamped) ? w_eff : fl.wmin, fl.z0, fl.z1};
      }
    }
    multi.setLayerOrder(ordered_design_lids);

    const auto t_cidx_begin = Clock::now();
    std::map<int32_t, ExactCrossCoverage> exact_horz;
    std::map<int32_t, ExactCrossCoverage> exact_vert;
    std::map<int32_t, ExactCrossCoverage> exact_same_for_horz;
    std::map<int32_t, ExactCrossCoverage> exact_same_for_vert;
    {
      auto apply_etch = [](std::int64_t& a, std::int64_t& b, std::int64_t d) {
        if (d == 0) return;
        const std::int64_t na = a - d;
        const std::int64_t nb = b + d;
        if (nb > na) {
          a = na;
          b = nb;
        } else {
          const std::int64_t mid = (a + b) / 2;
          a = mid;
          b = mid + 1;
        }
      };
      auto add_edge_cross = [&](const TopoEdge& edge, bool is_special) {
        if (!edge.get_is_wire()) return;
        const auto& r = edge.get_shape();
        const bool horz = edge.get_line_segment().get_is_horizontal();
        const int32_t lid = edge.get_layer_idx();
        std::int64_t x0 = gtl::xl(r), x1 = gtl::xh(r), y0 = gtl::yl(r), y1 = gtl::yh(r);
        const std::int64_t d = etch_delta_dbu.count(lid) ? etch_delta_dbu.at(lid) : 0;
        if (horz) {
          apply_etch(y0, y1, d);
        } else {
          apply_etch(x0, x1, d);
        }
        if (half_width) {
          const std::int64_t hw = (horz ? (y1 - y0) : (x1 - x0)) / 2;
          if (horz) {
            y0 -= hw;
            y1 += hw;
          } else {
            x0 -= hw;
            x1 += hw;
          }
        }
        if (horz) {
          exact_horz[lid].add(y0, y1, x0, x1);
        } else {
          exact_vert[lid].add(x0, x1, y0, y1);
        }
        if (cross_same_enabled) {
          const bool include = cross_same_all || (cross_same_special && is_special) ||
                               (cross_same_m1_only && lid == min_lid);
          if (include) {
            if (horz) {
              exact_same_for_horz[lid].add(x0, x1, y0, y1);
            } else {
              exact_same_for_vert[lid].add(y0, y1, x0, x1);
            }
          }
        }
      };
      for (const auto& e : cap_pool.get_edge_pool()) add_edge_cross(e, false);
      for (const auto& e : cap_pool.get_special_edge_pool()) add_edge_cross(e, true);

      if (!cfg.pin_cross_context.empty() && cfg.pin_cross_context != "0" && cfg.pin_cross_context != "off") {
        const bool m1_only = (cfg.pin_cross_context == "m1");
        for (auto& net : layout_data.get_net_list()) {
          for (auto& pin : net.get_pin_list()) {
            if (pin.get_is_port()) continue;
            for (const auto& ls : pin.get_layer_shape_list()) {
              const int32_t lid = ls.get_layer_idx();
              if (!routing_layers.count(lid)) continue;
              if (m1_only && lid != min_lid) continue;
              const auto& r = ls.get_shape();
              std::int64_t x0 = gtl::xl(r), x1 = gtl::xh(r), y0 = gtl::yl(r), y1 = gtl::yh(r);
              if (x1 <= x0 || y1 <= y0) continue;
              const std::int64_t d = etch_delta_dbu.count(lid) ? etch_delta_dbu.at(lid) : 0;
              if ((x1 - x0) >= (y1 - y0)) {
                apply_etch(y0, y1, d);
                exact_horz[lid].add(y0, y1, x0, x1);
              } else {
                apply_etch(x0, x1, d);
                exact_vert[lid].add(x0, x1, y0, y1);
              }
            }
          }
        }
      }
      for (auto& [lid, idx] : exact_horz) idx.build();
      for (auto& [lid, idx] : exact_vert) idx.build();
      for (auto& [lid, idx] : exact_same_for_horz) idx.build();
      for (auto& [lid, idx] : exact_same_for_vert) idx.build();
    }
    const auto t_cidx_end = Clock::now();
    RCXLOG.info(Loc::current(), "PatternCapExtractor corner ", corner_idx,
                " cross_idx_s=", elapsed_s(t_cidx_begin, t_cidx_end));

    std::map<std::pair<int32_t, int32_t>, int32_t> process_margins;
    if (process_edge) {
      for (const auto& [target, _t] : routing_layers) {
        if (!cross_geom.count(target)) continue;
        for (const auto& [crossing, _c] : routing_layers) {
          if (!cross_geom.count(crossing)) continue;
          if (target == crossing || std::abs(target - crossing) > kCrossLayerDelta) continue;
          const auto& tg = cross_geom.at(target);
          const auto& cg = cross_geom.at(crossing);
          std::int64_t margin = 0;
          if (process_edge_unclamped) {
            margin = crossingMarginUnclampedDbu(tg, cg, design_to_flayer.at(crossing)->wmin, cross_fringe_factor,
                                                dbu_per_micron);
          } else if (process_gap_fringe) {
            const double gap = std::max(cg.bottom_um - tg.top_um, tg.bottom_um - cg.top_um);
            const double w_nom = design_to_flayer.at(crossing)->wmin;
            const double m_um = std::min(1.5 * w_nom, std::max(cross_fringe_factor * gap, 0.5 * w_nom));
            margin = std::llround(m_um / micron_per_dbu);
          } else if (process_edge_floor) {
            const double gap = std::max(cg.bottom_um - tg.top_um, tg.bottom_um - cg.top_um);
            const double m_um =
                std::min(cg.minimum_width_um, std::max(cross_fringe_factor * gap, 0.5 * cg.minimum_width_um));
            margin = std::llround(m_um * static_cast<double>(dbu_per_micron));
          } else {
            margin = crossingFringeDbu(tg, cg, dbu_per_micron);
          }
          process_margins[{target, crossing}] = static_cast<int32_t>(margin);
        }
      }
    }

    auto avgEr = [&](double z0, double z1) -> double {
      if (z1 <= z0) return 3.9;
      double num = 0.0, den = 0.0;
      for (const auto& d : fstack.raw_dielectrics) {
        const double lo = std::max(z0, d.z0);
        const double hi = std::min(z1, d.z1);
        if (hi > lo) {
          num += (hi - lo) * d.er;
          den += (hi - lo);
        }
      }
      return den > 0.0 ? num / den : 3.9;
    };

    std::unordered_map<int32_t, double> layer_eol_edge_ff_per_um;
    if (add_eol_cap) {
      constexpr double kEps0 = 8.854187817e-3;
      for (const auto& [lid, fl] : design_to_flayer) {
        const double t = fl->z1 - fl->z0;
        const double z0 = fl->z0;
        const double er = avgEr(std::max(0.0, z0 - t), z0 + 2.0 * t);
        const double h = std::max(0.05, z0);
        layer_eol_edge_ff_per_um[lid] =
            kEps0 * er * (0.636619772 * std::log(1.0 + t / h) + 0.77 * std::pow(t / h, 0.25));
      }
    }

    const auto& xlayer_table = *tables.xlayer_table;
    const auto& retention_curve = *tables.retention_curve;
    const auto& fallback_grid = tables.fallback_grid;

    std::vector<std::string> errors(static_cast<std::size_t>(net_num));
    const auto t_loop_begin = Clock::now();
    std::atomic<std::int64_t> ns_cross{0}, ns_pieces{0}, ns_caps{0}, ns_ret{0}, ns_xlayer{0}, ns_via{0};

#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
    for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
      std::int64_t l_cross = 0, l_pieces = 0, l_caps = 0, l_ret = 0, l_xlayer = 0, l_via = 0;
      try {
        auto net_edges = cap_pool.get_net_edge_list(net_idx);
        auto& gcaps = cap_gcap[static_cast<std::size_t>(corner_idx)][static_cast<std::size_t>(net_idx)];
        auto& lat_out = directed_lateral[static_cast<std::size_t>(net_idx)];
        auto& x_out = directed_cross[static_cast<std::size_t>(net_idx)];

        auto collect_cross_side = [&](int32_t base_lid, bool is_horz, int32_t edge_lo, int32_t edge_hi,
                                      int32_t edge_coord, int32_t target_hw, bool search_up) {
          std::vector<LayerSpans> bufs;
          const auto& indices = is_horz ? exact_vert : exact_horz;
          const auto& same_indices = is_horz ? exact_same_for_horz : exact_same_for_vert;
          for (int32_t delta = 1; delta <= kCrossLayerDelta; ++delta) {
            const int32_t cand_lid = search_up ? (base_lid + delta) : (base_lid - delta);
            if (cand_lid < min_lid || cand_lid > max_lid) break;
            if (!routing_layers.count(cand_lid)) continue;
            std::vector<ExactCrossCoverage::Span> cov;
            if (const auto it = indices.find(cand_lid); it != indices.end()) {
              int32_t margin = target_hw;
              if (process_edge) {
                if (auto mit = process_margins.find({base_lid, cand_lid}); mit != process_margins.end()) {
                  margin = mit->second;
                }
              }
              cov = process_fringe ? it->second.queryFringe(edge_lo, edge_hi, edge_coord, margin)
                                   : it->second.query(edge_lo, edge_hi, edge_coord, margin);
            }
            if (cross_same_enabled && (!cross_same_adj_only || delta == 1)) {
              if (const auto sit = same_indices.find(cand_lid); sit != same_indices.end()) {
                auto scov = sit->second.query(edge_lo, edge_hi, edge_coord, 0);
                if (!scov.empty()) {
                  if (cov.empty()) {
                    cov = std::move(scov);
                  } else {
                    cov.insert(cov.end(), scov.begin(), scov.end());
                    std::sort(cov.begin(), cov.end());
                    std::vector<ExactCrossCoverage::Span> merged;
                    merged.reserve(cov.size());
                    for (const auto& sp : cov) {
                      if (!merged.empty() && sp.first <= merged.back().second) {
                        merged.back().second = std::max(merged.back().second, sp.second);
                      } else {
                        merged.push_back(sp);
                      }
                    }
                    cov = std::move(merged);
                  }
                }
              }
            }
            if (cov.empty()) continue;
            LayerSpans ls;
            ls.layer_idx = cand_lid;
            ls.segs.reserve(cov.size());
            for (const auto& sp : cov) {
              ls.segs.emplace_back(static_cast<int32_t>(sp.first), static_cast<int32_t>(sp.second));
            }
            bufs.push_back(std::move(ls));
          }
          return bufs;
        };

        auto fold_lateral = [&](int32_t edge_local_idx, int32_t edge_global_idx, const TopoEdge* nb, double cap,
                                int32_t span_lo, int32_t span_hi) {
          if (!nb || cap < 0.0) return;
          if (nb->get_is_special_net()) {
            gcaps[static_cast<std::size_t>(edge_local_idx)] += cap;
            return;
          }
          if (nb->get_net_idx() == net_idx) return;
          lat_out.push_back({edge_global_idx, capEdgeGlobalIdx(nb), corner_idx, span_lo, span_hi, cap});
        };

        auto fold_xlayer = [&](int32_t edge_local_idx, int32_t edge_global_idx, const TopoEdge* nb, double cap) {
          if (!nb || !(cap > 0.0)) return;
          if (nb->get_is_special_net()) {
            gcaps[static_cast<std::size_t>(edge_local_idx)] += cap;
            return;
          }
          if (nb->get_net_idx() == net_idx) return;
          const int32_t other_global = capEdgeGlobalIdx(nb);
          if (!x_out.empty()) {
            auto& last = x_out.back();
            if (last.first == edge_global_idx && last.second == other_global && last.corner == corner_idx) {
              last.cap += cap;
              return;
            }
          }
          x_out.push_back({edge_global_idx, other_global, corner_idx, cap});
        };

        const int32_t edge_offset = cap_pool.get_net_edge_range(net_idx).get_offset();
        for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(net_edges.size()); ++edge_idx) {
          const TopoEdge& edge = net_edges[static_cast<std::size_t>(edge_idx)];
          if (!edge.get_is_wire()) continue;
          const auto* proc_layer_ptr = findProcessLayerName(layer_table, edge.get_layer_idx());
          if (!proc_layer_ptr) continue;
          const std::string& proc_layer = *proc_layer_ptr;
          const int32_t edge_global_idx = edge_offset + edge_idx;

          const auto& seg = edge.get_line_segment();
          const bool horz = seg.get_is_horizontal();
          const int32_t edge_lo = seg.get_lower();
          const int32_t edge_hi = seg.get_upper();
          if (edge_hi <= edge_lo) continue;
          const int32_t edge_coord = seg.get_coord();
          const auto& mr = edge.get_shape();
          const std::int64_t mx0 = horz ? gtl::yl(mr) : gtl::xl(mr);
          const std::int64_t mx1 = horz ? gtl::yh(mr) : gtl::xh(mr);
          const int32_t target_hw = half_target_width ? static_cast<int32_t>((mx1 - mx0) / 2) : 0;

          const auto tc0 = Clock::now();
          const auto dn_cross =
              collect_cross_side(edge.get_layer_idx(), horz, edge_lo, edge_hi, edge_coord, target_hw, false);
          const auto up_cross =
              collect_cross_side(edge.get_layer_idx(), horz, edge_lo, edge_hi, edge_coord, target_hw, true);
          const auto cross_spans = mergeExactCrossSpans(edge_lo, edge_hi, dn_cross, up_cross);
          l_cross += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - tc0).count();

          for (const auto& cs : cross_spans) {
            if (cs.hi <= cs.lo) continue;
            std::string below_proc = "SUBSTRATE";
            std::string above_proc;
            if (cs.below_lid > 0) {
              if (const auto* bp = findProcessLayerName(layer_table, cs.below_lid)) below_proc = *bp;
            }
            if (cs.above_lid > 0) {
              if (const auto* ap = findProcessLayerName(layer_table, cs.above_lid)) above_proc = *ap;
            }

            const auto tp0 = Clock::now();
            const auto parts = multi.pieces(edge, cs.lo, cs.hi, micron_per_dbu, proc_layer, below_proc, above_proc);
            l_pieces += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - tp0).count();
            for (const auto& part : parts) {
              if (part.key == "__ZERO") continue;
              const auto tq0 = Clock::now();
              const auto c = multi.caps(part);
              l_caps += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - tq0).count();
              const double length = micron_per_dbu * static_cast<double>(part.hi - part.lo);
              if (c.empty()) {
                multi.recordFieldFallback(part.hi - part.lo);
                if (!fallback_grid) {
                  throw std::runtime_error("missing fallback grid (grid/fallback.captab) for out-of-domain piece");
                }
                const TopoEdge* lo_nb = part.nleft ? part.neighbors[0] : nullptr;
                const TopoEdge* hi_nb = part.neighbors.size() > part.nleft ? part.neighbors[part.nleft] : nullptr;
                auto side_gap = [&](const TopoEdge* nb, bool low) -> double {
                  if (!nb) return -1.0;
                  const auto& nr = nb->get_shape();
                  const bool nh = nb->get_line_segment().get_is_horizontal();
                  const std::int64_t x0 = nh ? gtl::yl(nr) : gtl::xl(nr);
                  const std::int64_t x1 = nh ? gtl::yh(nr) : gtl::xh(nr);
                  return std::max(0.0, micron_per_dbu * static_cast<double>(low ? (mx0 - x1) : (x0 - mx1)));
                };
                const auto gcaps_fb = fallback_grid->query(proc_layer, below_proc, above_proc,
                                                           edge.get_width() * micron_per_dbu,
                                                           side_gap(lo_nb, true), side_gap(hi_nb, false));
                const int cnt = int(lo_nb != nullptr) + int(hi_nb != nullptr);
                const int same = int(lo_nb && !lo_nb->get_is_special_net() && lo_nb->get_net_idx() == net_idx) +
                                 int(hi_nb && !hi_nb->get_is_special_net() && hi_nb->get_net_idx() == net_idx);
                gcaps[static_cast<std::size_t>(edge_idx)] +=
                    length * (gcaps_fb.ground + gcaps_fb.lower + gcaps_fb.upper) * groundWeight(true, cnt, same);
                fold_lateral(edge_idx, edge_global_idx, lo_nb, length * gcaps_fb.left,
                             static_cast<int32_t>(part.lo), static_cast<int32_t>(part.hi));
                fold_lateral(edge_idx, edge_global_idx, hi_nb, length * gcaps_fb.right,
                             static_cast<int32_t>(part.lo), static_cast<int32_t>(part.hi));
                continue;
              }

              const std::size_t crossing_offset = 1 + part.neighbors.size();
              if (c.size() != crossing_offset + std::size_t(part.finite != nullptr) +
                                  (multi.separatedCrossing() ? 2 : 0)) {
                throw std::runtime_error("multi coefficient count mismatch");
              }

              double ret_lo = 1.0;
              double ret_hi = 1.0;
              if (crossing_transmission) {
                const auto tr0 = Clock::now();
                const auto* etch_ptr = etched_cross ? &etch_delta_dbu : nullptr;
                if (retention_exact_layer) {
                  if (cs.below_lid > 0) {
                    const double cov_lo = multi.layerCoverageForDesignId(edge, part.lo, part.hi, micron_per_dbu,
                                                                         cs.below_lid, etch_ptr);
                    ret_lo = evaluateExactLayerRetention(cs.below_lid, cov_lo, retention_curve);
                  }
                  if (retention_upper && cs.above_lid > 0) {
                    const double cov_hi = multi.layerCoverageForDesignId(edge, part.lo, part.hi, micron_per_dbu,
                                                                         cs.above_lid, etch_ptr);
                    ret_hi = evaluateExactLayerRetention(cs.above_lid, cov_hi, retention_curve);
                  }
                } else {
                  ret_lo = retention_curve.eval(multi.layerCoverage(edge, part.lo, part.hi, micron_per_dbu, -1, etch_ptr));
                  if (retention_upper) {
                    ret_hi =
                        retention_curve.eval(multi.layerCoverage(edge, part.lo, part.hi, micron_per_dbu, +1, etch_ptr));
                  }
                }
                l_ret += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - tr0).count();
              }
              const double c_lower = multi.separatedCrossing() ? c[crossing_offset] * ret_lo : 0.0;
              const double c_upper = multi.separatedCrossing() ? c[crossing_offset + 1] * ret_hi : 0.0;
              gcaps[static_cast<std::size_t>(edge_idx)] += length * (c[0] + c_lower + c_upper);

              for (std::size_t ni = 0; ni < part.neighbors.size(); ++ni) {
                fold_lateral(edge_idx, edge_global_idx, part.neighbors[ni], length * c[ni + 1],
                             static_cast<int32_t>(part.lo), static_cast<int32_t>(part.hi));
              }
              if (part.finite) {
                fold_lateral(edge_idx, edge_global_idx, part.finite, length * c.back(),
                             static_cast<int32_t>(part.lo), static_cast<int32_t>(part.hi));
              }
            }

            // Cross-layer lateral coupling (FDM2D xlayer table)
            if (xlayer_table.loaded && xlayer_max_span >= xlayer_min_span) {
              const auto tx0 = Clock::now();
              double eff_xlayer_max_gap = xlayer_max_gap;
              if (eff_xlayer_max_gap <= 0.0) {
                const auto fl_it = design_to_flayer.find(edge.get_layer_idx());
                const double ref_pitch = (fl_it != design_to_flayer.end() && fl_it->second->smin > 0.0)
                                             ? fl_it->second->smin
                                             : (static_cast<double>(edge.get_width()) * micron_per_dbu);
                eff_xlayer_max_gap = xlayer_max_gap_smin_ratio * ref_pitch;
              }
              const auto partners = multi.crossLayerPartners(edge, cs.lo, cs.hi, micron_per_dbu, xlayer_min_span,
                                                             xlayer_max_span, eff_xlayer_max_gap);
              for (const auto& cp : partners) {
                const double length = static_cast<double>(cp.hi - cp.lo) * micron_per_dbu;
                if (length <= 0.0) continue;
                double trans = 1.0;
                if (cp.span > 1) {
                  double bridged = 0.0;
                  const auto* etch_ptr = etched_cross ? &etch_delta_dbu : nullptr;
                  if (corridor_signed && cp.signed_span != 0) {
                    const int dir = (cp.signed_span < 0) ? -1 : 1;
                    for (int s = 1; s < cp.span; ++s) {
                      const double c1 =
                          multi.corridorCoverage(edge, *cp.edge, cp.lo, cp.hi, micron_per_dbu, dir * s, etch_ptr);
                      bridged = std::max(bridged, c1);
                    }
                  } else {
                    for (int s = 1; s < cp.span; ++s) {
                      const double c1 =
                          multi.corridorCoverage(edge, *cp.edge, cp.lo, cp.hi, micron_per_dbu, s, etch_ptr);
                      const double c2 =
                          multi.corridorCoverage(edge, *cp.edge, cp.lo, cp.hi, micron_per_dbu, -s, etch_ptr);
                      bridged = std::max(bridged, std::max(c1, c2));
                    }
                  }
                  trans = retention_curve.evalCorridorTransmission(bridged);
                }
                const double xcap_full = length * xlayer_table.query(cp.pair, cp.gap_um) * trans * cp.unshielded;
                const bool is_sp = cp.edge && cp.edge->get_is_special_net();
                const double xcap = (xlayer_special_full && is_sp) ? xcap_full : (0.5 * xcap_full);
                if (xcap > 0.0) {
                  fold_xlayer(edge_idx, edge_global_idx, cp.edge, xcap);
                  if (xlayer_gnd_sub > 0.0 && !is_sp && cp.edge && cp.edge->get_net_idx() != net_idx) {
                    double& g = gcaps[static_cast<std::size_t>(edge_idx)];
                    g = std::max(0.0, g - xlayer_gnd_sub * xcap);
                  }
                }
              }
              l_xlayer += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - tx0).count();
            }
          }
        }

        // 3D Via Barrel Capacitance (analytical ITF cylinder model)
        const auto tv0 = Clock::now();
        if (add_via_cap && !net_edges.empty()) {
          constexpr double kEps0 = 8.854187817e-3;
          constexpr double kPi = 3.14159265358979323846;
          const bool use_via_grid = net_edges.size() > 128;
          constexpr int kVCell = 2000;
          auto vKey = [](int cx, int cy) -> std::int64_t {
            return (static_cast<std::int64_t>(cx) << 32) ^ static_cast<std::uint32_t>(cy);
          };
          std::unordered_map<std::int64_t, std::vector<int32_t>> vgrid;
          int32_t first_wire = -1;
          for (int32_t ei = 0; ei < static_cast<int32_t>(net_edges.size()); ++ei) {
            if (!net_edges[static_cast<std::size_t>(ei)].get_is_wire()) continue;
            if (first_wire < 0) first_wire = ei;
            if (use_via_grid) {
              const auto& q = net_edges[static_cast<std::size_t>(ei)].get_shape();
              const int cx = ((gtl::xl(q) + gtl::xh(q)) / 2) / kVCell;
              const int cy = ((gtl::yl(q) + gtl::yh(q)) / 2) / kVCell;
              vgrid[vKey(cx, cy)].push_back(ei);
              vgrid[vKey(gtl::xl(q) / kVCell, gtl::yl(q) / kVCell)].push_back(ei);
              vgrid[vKey(gtl::xh(q) / kVCell, gtl::yh(q) / kVCell)].push_back(ei);
            }
          }
          for (auto& v : layout_data.get_net_list()[static_cast<std::size_t>(net_idx)].get_via_list()) {
            const int32_t btm_lid = v.get_bottom_layer_shape().get_layer_idx();
            const int32_t top_lid = v.get_top_layer_shape().get_layer_idx();
            auto it_b = design_to_flayer.find(btm_lid);
            auto it_t = design_to_flayer.find(top_lid);
            if (it_b == design_to_flayer.end() || it_t == design_to_flayer.end()) continue;
            const auto* cb = it_b->second;
            const auto* ct = it_t->second;
            const double zb = cb->z1;
            const double zt = ct->z0;
            const double H = zt - zb;
            if (H <= 0.0) continue;
            const auto& cut_r = v.get_cut_layer_shape().get_shape();
            const double dx = std::max(1.0, static_cast<double>(gtl::xh(cut_r) - gtl::xl(cut_r))) * micron_per_dbu;
            const double dy = std::max(1.0, static_cast<double>(gtl::yh(cut_r) - gtl::yl(cut_r))) * micron_per_dbu;
            const double r_eq = std::sqrt(dx * dy / kPi);
            const double pitch = 0.5 * (cb->wmin + cb->smin + ct->wmin + ct->smin);
            const double R_eff = std::max(r_eq * 2.718281828, pitch);
            const double er = avgEr(zb, zt);
            const double c_via = via_cap_scale * 0.5 * 2.0 * kPi * kEps0 * er * H / std::log(R_eff / r_eq);

            const int32_t vpx = gtl::x(v.get_point());
            const int32_t vpy = gtl::y(v.get_point());
            if (skip_pin_via_cap && btm_lid == min_lid) {
              bool on_stdcell_pin = false;
              for (auto& pin : layout_data.get_net_list()[static_cast<std::size_t>(net_idx)].get_pin_list()) {
                if (pin.get_is_port()) continue;
                for (const auto& ls : pin.get_layer_shape_list()) {
                  if (ls.get_layer_idx() != min_lid) continue;
                  const auto& pr = ls.get_shape();
                  if (vpx >= gtl::xl(pr) - 20 && vpx <= gtl::xh(pr) + 20 &&
                      vpy >= gtl::yl(pr) - 20 && vpy <= gtl::yh(pr) + 20) {
                    on_stdcell_pin = true;
                    break;
                  }
                }
                if (on_stdcell_pin) break;
              }
              if (on_stdcell_pin) continue;
            }
            int32_t best = -1;
            double best_d = 1e30;
            auto consider = [&](int32_t ei) {
              const auto& e = net_edges[static_cast<std::size_t>(ei)];
              if (!e.get_is_wire()) return;
              if (e.get_layer_idx() != btm_lid && e.get_layer_idx() != top_lid) return;
              const auto& q = e.get_shape();
              const double ddx =
                  std::max({0.0, static_cast<double>(vpx - gtl::xh(q)), static_cast<double>(gtl::xl(q) - vpx)});
              const double ddy =
                  std::max({0.0, static_cast<double>(vpy - gtl::yh(q)), static_cast<double>(gtl::yl(q) - vpy)});
              const double d = ddx + ddy;
              if (d < best_d) {
                best_d = d;
                best = ei;
              }
            };
            if (use_via_grid) {
              const int vx = vpx / kVCell, vy = vpy / kVCell;
              for (int dx_c = -1; dx_c <= 1; ++dx_c) {
                for (int dy_c = -1; dy_c <= 1; ++dy_c) {
                  if (auto it_g = vgrid.find(vKey(vx + dx_c, vy + dy_c)); it_g != vgrid.end()) {
                    for (int32_t ei : it_g->second) consider(ei);
                  }
                }
              }
            } else {
              for (int32_t ei = 0; ei < static_cast<int32_t>(net_edges.size()); ++ei) consider(ei);
            }
            if (best < 0) best = first_wire;
            if (best >= 0) gcaps[static_cast<std::size_t>(best)] += c_via;
          }
        }

        // Optional 3D EOL fringe cap
        if (add_eol_cap && !net_edges.empty()) {
          constexpr int kECell = 1000;
          auto eKey = [](int cx, int cy) -> std::int64_t {
            return (static_cast<std::int64_t>(cx) << 32) ^ static_cast<std::uint32_t>(cy);
          };
          std::unordered_map<std::int64_t, std::vector<int32_t>> egrid;
          const bool use_egrid = net_edges.size() > 64;
          if (use_egrid) {
            for (int32_t ej = 0; ej < static_cast<int32_t>(net_edges.size()); ++ej) {
              if (!net_edges[static_cast<std::size_t>(ej)].get_is_wire()) continue;
              const auto& q = net_edges[static_cast<std::size_t>(ej)].get_shape();
              const int x0 = gtl::xl(q) / kECell, x1 = gtl::xh(q) / kECell;
              const int y0 = gtl::yl(q) / kECell, y1 = gtl::yh(q) / kECell;
              egrid[eKey(x0, y0)].push_back(ej);
              if (x1 != x0 || y1 != y0) egrid[eKey(x1, y1)].push_back(ej);
              if (x1 != x0) egrid[eKey(x1, y0)].push_back(ej);
              if (y1 != y0) egrid[eKey(x0, y1)].push_back(ej);
            }
          }
          for (int32_t ei = 0; ei < static_cast<int32_t>(net_edges.size()); ++ei) {
            const auto& e = net_edges[static_cast<std::size_t>(ei)];
            if (!e.get_is_wire()) continue;
            auto it_ce = layer_eol_edge_ff_per_um.find(e.get_layer_idx());
            if (it_ce == layer_eol_edge_ff_per_um.end()) continue;
            const auto& r = e.get_shape();
            const bool h = e.get_line_segment().get_is_horizontal();
            const int a0 = h ? gtl::xl(r) : gtl::yl(r);
            const int a1 = h ? gtl::xh(r) : gtl::yh(r);
            const int b0 = h ? gtl::yl(r) : gtl::xl(r);
            const int b1 = h ? gtl::yh(r) : gtl::xh(r);
            bool open_lo = true, open_hi = true;
            auto test_nb = [&](int32_t ej) {
              if (ej == ei || !net_edges[static_cast<std::size_t>(ej)].get_is_wire() ||
                  net_edges[static_cast<std::size_t>(ej)].get_layer_idx() != e.get_layer_idx()) {
                return;
              }
              const auto& q = net_edges[static_cast<std::size_t>(ej)].get_shape();
              const int qa0 = h ? gtl::xl(q) : gtl::yl(q);
              const int qa1 = h ? gtl::xh(q) : gtl::yh(q);
              const int qb0 = h ? gtl::yl(q) : gtl::xl(q);
              const int qb1 = h ? gtl::yh(q) : gtl::xh(q);
              if (qb1 <= b0 || qb0 >= b1) return;
              if (qa0 <= a0 && qa1 >= a0) open_lo = false;
              if (qa0 <= a1 && qa1 >= a1) open_hi = false;
            };
            if (use_egrid) {
              const int bm = ((b0 + b1) / 2) / kECell;
              for (int a_end : {a0, a1}) {
                const int cx = h ? a_end / kECell : bm;
                const int cy = h ? bm : a_end / kECell;
                for (int dx = -1; dx <= 1; ++dx) {
                  for (int dy = -1; dy <= 1; ++dy) {
                    if (auto it_g = egrid.find(eKey(cx + dx, cy + dy)); it_g != egrid.end()) {
                      for (int32_t ej : it_g->second) test_nb(ej);
                    }
                  }
                }
              }
            } else {
              for (int32_t ej = 0; ej < static_cast<int32_t>(net_edges.size()); ++ej) test_nb(ej);
            }
            const int n_open = int(open_lo) + int(open_hi);
            if (n_open > 0) {
              gcaps[static_cast<std::size_t>(ei)] +=
                  eol_scale * n_open * static_cast<double>(b1 - b0) * micron_per_dbu * it_ce->second;
            }
          }
        }
        l_via += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - tv0).count();
      } catch (const std::exception& ex) {
        errors[static_cast<std::size_t>(net_idx)] = ex.what();
      }
      ns_cross.fetch_add(l_cross, std::memory_order_relaxed);
      ns_pieces.fetch_add(l_pieces, std::memory_order_relaxed);
      ns_caps.fetch_add(l_caps, std::memory_order_relaxed);
      ns_ret.fetch_add(l_ret, std::memory_order_relaxed);
      ns_xlayer.fetch_add(l_xlayer, std::memory_order_relaxed);
      ns_via.fetch_add(l_via, std::memory_order_relaxed);
    }

    const auto t_loop_end = Clock::now();
    RCXLOG.info(Loc::current(), "PatternCapExtractor corner ", corner_idx,
                " loop_wall_s=", elapsed_s(t_loop_begin, t_loop_end),
                " (cpu_s: cross=", ns_cross.load() * 1e-9, ", pieces=", ns_pieces.load() * 1e-9,
                ", caps=", ns_caps.load() * 1e-9, ", ret=", ns_ret.load() * 1e-9,
                ", xlayer=", ns_xlayer.load() * 1e-9, ", via_eol=", ns_via.load() * 1e-9, ")");

    for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
      if (!errors[static_cast<std::size_t>(net_idx)].empty()) {
        RCXLOG.error(Loc::current(), "PatternCapExtractor failed on net ", net_idx, ": ",
                     errors[static_cast<std::size_t>(net_idx)]);
      }
    }
  }

  // 4. Transfer ground capacitance from cap_topology -> original RCData
  const auto t_merge_begin = Clock::now();
  const auto& owners = patch_topo.owners;
  RCData& rc_data = database.get_rc_data();
  for (std::size_t cap_gid = 0; cap_gid < owners.size(); ++cap_gid) {
    const TopoEdge& cap_e = cap_pool.get_edge(static_cast<int32_t>(cap_gid));
    const TopoEdge& orig_e = orig_pool.get_edge(owners[cap_gid]);
    for (int32_t c = 0; c < corner_num; ++c) {
      const double val = cap_gcap[static_cast<std::size_t>(c)][static_cast<std::size_t>(cap_e.get_net_idx())]
                                 [static_cast<std::size_t>(cap_e.get_edge_idx())];
      if (val != 0.0) {
        rc_data.get_corner_net_ground_capacitance_list(CornerNetIdx(c, orig_e.get_net_idx()))
            [static_cast<std::size_t>(orig_e.get_edge_idx())] += val;
      }
    }
  }

  // 5 & 6. Parallel sharded flat-sort reconciliation
  const int32_t merge_threads = RCXUTIL.getThreadNum(64, RCXDM.getConfig().thread_number);
  constexpr std::size_t kShards = 64;
  auto shard_of = [](int32_t a, int32_t b) -> std::size_t {
    const std::uint64_t k = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) * 2654435761ULL) ^
                            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(b)) * 40503ULL);
    return static_cast<std::size_t>((k ^ (k >> 16) ^ (k >> 32)) & (kShards - 1));
  };
  struct MergedPairOut
  {
    int32_t orig_a;
    int32_t orig_b;
    int32_t corner;
    double cap;
  };
  std::array<std::vector<MergedPairOut>, kShards> shard_merged_lat;
  std::array<std::vector<MergedPairOut>, kShards> shard_merged_cross;

  // 5. Reconcile lateral/finite coupling pairs via ReciprocalCap
  {
    struct FlatLat
    {
      int32_t a, b;
      int32_t lo, hi;
      double cap;
      int32_t corner;
      bool forward;
    };
    const int n_chunks = std::max(1, merge_threads);
    std::vector<std::array<std::size_t, kShards>> chunk_counts(static_cast<std::size_t>(n_chunks));
    for (auto& cc : chunk_counts) cc.fill(0);
#pragma omp parallel for schedule(static) num_threads(n_chunks)
    for (int t = 0; t < n_chunks; ++t) {
      const std::size_t n0 = (static_cast<std::size_t>(t) * directed_lateral.size()) / static_cast<std::size_t>(n_chunks);
      const std::size_t n1 =
          (static_cast<std::size_t>(t + 1) * directed_lateral.size()) / static_cast<std::size_t>(n_chunks);
      auto& cc = chunk_counts[static_cast<std::size_t>(t)];
      for (std::size_t ni = n0; ni < n1; ++ni) {
        for (const auto& obs : directed_lateral[ni]) {
          const int32_t a = std::min(obs.first, obs.second);
          const int32_t b = std::max(obs.first, obs.second);
          ++cc[shard_of(a, b)];
        }
      }
    }
    std::vector<std::array<std::size_t, kShards>> chunk_offsets(static_cast<std::size_t>(n_chunks));
    std::array<std::vector<FlatLat>, kShards> shards;
    for (std::size_t s = 0; s < kShards; ++s) {
      std::size_t off = 0;
      for (int t = 0; t < n_chunks; ++t) {
        chunk_offsets[static_cast<std::size_t>(t)][s] = off;
        off += chunk_counts[static_cast<std::size_t>(t)][s];
      }
      shards[s].resize(off);
    }
#pragma omp parallel for schedule(static) num_threads(n_chunks)
    for (int t = 0; t < n_chunks; ++t) {
      const std::size_t n0 = (static_cast<std::size_t>(t) * directed_lateral.size()) / static_cast<std::size_t>(n_chunks);
      const std::size_t n1 =
          (static_cast<std::size_t>(t + 1) * directed_lateral.size()) / static_cast<std::size_t>(n_chunks);
      auto offs = chunk_offsets[static_cast<std::size_t>(t)];
      for (std::size_t ni = n0; ni < n1; ++ni) {
        for (const auto& obs : directed_lateral[ni]) {
          const bool fwd = obs.first < obs.second;
          const int32_t a = fwd ? obs.first : obs.second;
          const int32_t b = fwd ? obs.second : obs.first;
          const std::size_t s = shard_of(a, b);
          shards[s][offs[s]++] = {a, b, obs.lo, obs.hi, obs.cap, obs.corner, fwd};
        }
        std::vector<DirectedLateralObs>().swap(directed_lateral[ni]);
      }
    }

#pragma omp parallel for schedule(dynamic) num_threads(merge_threads)
    for (std::size_t s = 0; s < kShards; ++s) {
      auto& vec = shards[s];
      if (vec.empty()) continue;
      std::sort(vec.begin(), vec.end(), [](const FlatLat& x, const FlatLat& y) {
        if (x.a != y.a) return x.a < y.a;
        if (x.b != y.b) return x.b < y.b;
        return x.corner < y.corner;
      });
      auto& out = shard_merged_lat[s];
      out.reserve(vec.size() / 2 + 16);
      for (std::size_t i = 0; i < vec.size();) {
        const int32_t a = vec[i].a;
        const int32_t b = vec[i].b;
        const int32_t c = vec[i].corner;
        std::size_t j = i + 1;
        while (j < vec.size() && vec[j].a == a && vec[j].b == b && vec[j].corner == c) ++j;
        const int32_t orig_a = owners[static_cast<std::size_t>(a)];
        const int32_t orig_b = owners[static_cast<std::size_t>(b)];
        if (orig_a != orig_b) {
          double val = 0.0;
          if (j - i == 1) {
            val = vec[i].cap;
          } else {
            pattern::ReciprocalCap rc;
            for (std::size_t k = i; k < j; ++k) {
              rc.add(vec[k].forward, vec[k].lo, vec[k].hi, vec[k].cap);
            }
            val = rc.value();
          }
          if (val > 0.0) {
            out.push_back({orig_a, orig_b, c, val});
          }
        }
        i = j;
      }
      std::vector<FlatLat>().swap(vec);
    }
  }

  // 6. Reconcile cross-layer lateral coupling pairs via exact 2-direction average
  {
    struct FlatCross
    {
      int32_t a, b;
      double cap;
      int32_t corner;
      unsigned dir;
    };
    const int n_chunks = std::max(1, merge_threads);
    std::vector<std::array<std::size_t, kShards>> chunk_counts(static_cast<std::size_t>(n_chunks));
    for (auto& cc : chunk_counts) cc.fill(0);
#pragma omp parallel for schedule(static) num_threads(n_chunks)
    for (int t = 0; t < n_chunks; ++t) {
      const std::size_t n0 = (static_cast<std::size_t>(t) * directed_cross.size()) / static_cast<std::size_t>(n_chunks);
      const std::size_t n1 =
          (static_cast<std::size_t>(t + 1) * directed_cross.size()) / static_cast<std::size_t>(n_chunks);
      auto& cc = chunk_counts[static_cast<std::size_t>(t)];
      for (std::size_t ni = n0; ni < n1; ++ni) {
        for (const auto& obs : directed_cross[ni]) {
          const int32_t a = std::min(obs.first, obs.second);
          const int32_t b = std::max(obs.first, obs.second);
          ++cc[shard_of(a, b)];
        }
      }
    }
    std::vector<std::array<std::size_t, kShards>> chunk_offsets(static_cast<std::size_t>(n_chunks));
    std::array<std::vector<FlatCross>, kShards> shards;
    for (std::size_t s = 0; s < kShards; ++s) {
      std::size_t off = 0;
      for (int t = 0; t < n_chunks; ++t) {
        chunk_offsets[static_cast<std::size_t>(t)][s] = off;
        off += chunk_counts[static_cast<std::size_t>(t)][s];
      }
      shards[s].resize(off);
    }
#pragma omp parallel for schedule(static) num_threads(n_chunks)
    for (int t = 0; t < n_chunks; ++t) {
      const std::size_t n0 = (static_cast<std::size_t>(t) * directed_cross.size()) / static_cast<std::size_t>(n_chunks);
      const std::size_t n1 =
          (static_cast<std::size_t>(t + 1) * directed_cross.size()) / static_cast<std::size_t>(n_chunks);
      auto offs = chunk_offsets[static_cast<std::size_t>(t)];
      for (std::size_t ni = n0; ni < n1; ++ni) {
        for (const auto& obs : directed_cross[ni]) {
          const bool fwd = obs.first < obs.second;
          const int32_t a = fwd ? obs.first : obs.second;
          const int32_t b = fwd ? obs.second : obs.first;
          const std::size_t s = shard_of(a, b);
          shards[s][offs[s]++] = {a, b, obs.cap, obs.corner, fwd ? 0u : 1u};
        }
        std::vector<DirectedCrossObs>().swap(directed_cross[ni]);
      }
    }

#pragma omp parallel for schedule(dynamic) num_threads(merge_threads)
    for (std::size_t s = 0; s < kShards; ++s) {
      auto& vec = shards[s];
      if (vec.empty()) continue;
      std::sort(vec.begin(), vec.end(), [](const FlatCross& x, const FlatCross& y) {
        if (x.a != y.a) return x.a < y.a;
        if (x.b != y.b) return x.b < y.b;
        return x.corner < y.corner;
      });
      auto& out = shard_merged_cross[s];
      out.reserve(vec.size() / 2 + 16);
      for (std::size_t i = 0; i < vec.size();) {
        const int32_t a = vec[i].a;
        const int32_t b = vec[i].b;
        const int32_t c = vec[i].corner;
        double sum[2]{0.0, 0.0};
        unsigned mask = 0;
        std::size_t j = i;
        while (j < vec.size() && vec[j].a == a && vec[j].b == b && vec[j].corner == c) {
          sum[vec[j].dir] += vec[j].cap;
          mask |= (1u << vec[j].dir);
          ++j;
        }
        const int32_t orig_a = owners[static_cast<std::size_t>(a)];
        const int32_t orig_b = owners[static_cast<std::size_t>(b)];
        if (orig_a != orig_b) {
          const double val = (sum[0] + sum[1]) / (mask == 3u ? 2.0 : 1.0);
          if (val > 0.0) {
            out.push_back({orig_a, orig_b, c, val});
          }
        }
        i = j;
      }
      std::vector<FlatCross>().swap(vec);
    }
  }

  // Parallel deduplication on (orig_a, orig_b, corner) before unordered_map insert
  const auto t_map_prep = Clock::now();
  std::array<std::vector<MergedPairOut>, kShards> orig_shards;
  {
    auto oshard_of = [](int32_t a, int32_t b) -> std::size_t {
      const std::uint64_t k = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) * 2654435761ULL) ^
                              (static_cast<std::uint64_t>(static_cast<std::uint32_t>(b)) * 40503ULL);
      return static_cast<std::size_t>(k & (kShards - 1));
    };
    auto scatter_orig = [&](std::array<std::vector<MergedPairOut>, kShards>& src) {
      for (std::size_t s = 0; s < kShards; ++s) {
        for (const auto& m : src[s]) {
          const int32_t a = std::min(m.orig_a, m.orig_b);
          const int32_t b = std::max(m.orig_a, m.orig_b);
          orig_shards[oshard_of(a, b)].push_back({a, b, m.corner, m.cap});
        }
        std::vector<MergedPairOut>().swap(src[s]);
      }
    };
    scatter_orig(shard_merged_lat);
    scatter_orig(shard_merged_cross);

#pragma omp parallel for schedule(dynamic) num_threads(merge_threads)
    for (std::size_t s = 0; s < kShards; ++s) {
      auto& vec = orig_shards[s];
      if (vec.size() < 2) continue;
      std::sort(vec.begin(), vec.end(), [](const MergedPairOut& x, const MergedPairOut& y) {
        if (x.orig_a != y.orig_a) return x.orig_a < y.orig_a;
        if (x.orig_b != y.orig_b) return x.orig_b < y.orig_b;
        return x.corner < y.corner;
      });
      std::size_t w = 0;
      for (std::size_t i = 0; i < vec.size();) {
        auto cur = vec[i];
        std::size_t j = i + 1;
        while (j < vec.size() && vec[j].orig_a == cur.orig_a && vec[j].orig_b == cur.orig_b &&
               vec[j].corner == cur.corner) {
          cur.cap += vec[j].cap;
          ++j;
        }
        vec[w++] = cur;
        i = j;
      }
      vec.resize(w);
    }
  }

  const auto t_map_ins = Clock::now();
  std::size_t total_pairs = 0;
  for (std::size_t s = 0; s < kShards; ++s) total_pairs += orig_shards[s].size();
  auto& merged_map = rc_data.get_merged_coupling_capacitance_map();
  merged_map.reserve(total_pairs);
  if (corner_num == 1) {
    for (std::size_t s = 0; s < kShards; ++s) {
      for (const auto& m : orig_shards[s]) {
        merged_map.emplace(CouplingKey(m.orig_a, m.orig_b), std::vector<double>{m.cap});
      }
      std::vector<MergedPairOut>().swap(orig_shards[s]);
    }
  } else {
    for (std::size_t s = 0; s < kShards; ++s) {
      for (const auto& m : orig_shards[s]) {
        auto& vals = merged_map[CouplingKey(m.orig_a, m.orig_b)];
        if (vals.empty()) vals.resize(static_cast<std::size_t>(corner_num), 0.0);
        vals[static_cast<std::size_t>(m.corner)] += m.cap;
      }
      std::vector<MergedPairOut>().swap(orig_shards[s]);
    }
  }
  const auto t_merge_end = Clock::now();
  RCXLOG.info(Loc::current(), "PatternCapExtractor merge_transfer_s=", elapsed_s(t_merge_begin, t_merge_end),
              " (reconcile=", elapsed_s(t_merge_begin, t_map_prep), ", dedup=", elapsed_s(t_map_prep, t_map_ins),
              ", map_ins=", elapsed_s(t_map_ins, t_merge_end), "), total_s=", elapsed_s(t_start, t_merge_end),
              ", merged_pairs=", merged_map.size());
}

}  // namespace ircx::pattern_cap
