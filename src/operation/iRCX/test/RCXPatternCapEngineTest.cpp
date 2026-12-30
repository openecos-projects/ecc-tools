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
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "CrossingFringe.hpp"
#include "DataManager.hpp"
#include "ExactCrossCoverage.hpp"
#include "MultiNeighborCache.hpp"
#include "PatchCoverage.hpp"
#include "PatternCapBundle.hpp"
#include "PatternCapConfig.hpp"
#include "PatternCapacitanceTable.hpp"
#include "RCXInterface.hpp"
#include "RetentionAndXLayer.hpp"
#include "Utility.hpp"
#include "support/TestSupport.hpp"

namespace {

using namespace ircx;
using namespace ircx::pattern_cap;

class EmptyDesignSource final : public RCXDesignSource
{
 public:
  void wrapDatabase(Database&) override {}
};

struct ConfigFixture
{
  test::TemporaryDirectory directory{"ircx-pattern-cap"};

  ConfigFixture() { RCXI.setDesignSource(std::make_shared<EmptyDesignSource>()); }
  ~ConfigFixture()
  {
    RCXI.abortRCX();
    RCXI.setDesignSource(nullptr);
    RCXInterface::destroyInst();
    Utility::destroyInst();
  }
};

struct RawRect
{
  std::int64_t lo, hi, flo, fhi;
};

std::vector<ExactCrossCoverage::Span> bruteForceQuery(const std::vector<RawRect>& rects, std::int64_t lo,
                                                      std::int64_t hi, std::int64_t fixed, std::int64_t ext)
{
  std::vector<ExactCrossCoverage::Span> spans;
  for (const auto& r : rects) {
    if (r.hi + ext <= lo || r.lo >= hi + ext || fixed < r.flo || fixed > r.fhi) continue;
    spans.emplace_back(std::max(lo, r.lo - ext), std::min(hi, r.hi + ext));
  }
  if (spans.empty()) return {};
  std::sort(spans.begin(), spans.end());
  std::vector<ExactCrossCoverage::Span> merged;
  for (const auto& sp : spans) {
    if (merged.empty() || merged.back().second < sp.first) {
      merged.push_back(sp);
    } else {
      merged.back().second = std::max(merged.back().second, sp.second);
    }
  }
  return merged;
}

void testExactCrossCoverage()
{
  ExactCrossCoverage idx;
  std::vector<RawRect> raw;
  std::mt19937_64 rng(20261221ULL);

  // Mix of short, long (>8000), and wide (spanning >16 strips) rectangles.
  for (int i = 0; i < 600; ++i) {
    const std::int64_t lo = static_cast<std::int64_t>(rng() % 200000);
    const std::int64_t len = (i % 10 == 0) ? (9000 + static_cast<std::int64_t>(rng() % 20000))
                                           : (100 + static_cast<std::int64_t>(rng() % 3000));
    const std::int64_t flo = static_cast<std::int64_t>(rng() % 180000);
    const std::int64_t flen = (i % 25 == 0) ? (80000 + static_cast<std::int64_t>(rng() % 60000))
                                            : (200 + static_cast<std::int64_t>(rng() % 6000));
    raw.push_back({lo, lo + len, flo, flo + flen});
    idx.add(lo, lo + len, flo, flo + flen);
  }
  idx.build();

  for (int q = 0; q < 200; ++q) {
    const std::int64_t lo = static_cast<std::int64_t>(rng() % 190000);
    const std::int64_t hi = lo + 500 + static_cast<std::int64_t>(rng() % 40000);
    const std::int64_t fixed = static_cast<std::int64_t>(rng() % 200000);
    const std::int64_t ext = (q % 3 == 0) ? 0 : static_cast<std::int64_t>(rng() % 400);
    const auto got = idx.query(lo, hi, fixed, ext);
    const auto ref = bruteForceQuery(raw, lo, hi, fixed, ext);
    assert(got == ref);
  }

  // Same-orientation adjacent overlap + perpendicular crossing union
  ExactCrossCoverage perp;
  perp.add(1000, 1200, 0, 5000);
  perp.add(3000, 3200, 0, 5000);
  perp.build();

  ExactCrossCoverage same_orient_special;
  same_orient_special.add(1150, 2500, 900, 1100);
  same_orient_special.build();

  auto cov = perp.query(0, 4000, 1000, 100);
  auto scov = same_orient_special.query(0, 4000, 1000, 0);
  assert(cov.size() == 2);
  assert(scov.size() == 1 && scov[0].first == 1150 && scov[0].second == 2500);
  cov.insert(cov.end(), scov.begin(), scov.end());
  std::sort(cov.begin(), cov.end());
  std::vector<ExactCrossCoverage::Span> merged;
  for (const auto& sp : cov) {
    if (!merged.empty() && sp.first <= merged.back().second) {
      merged.back().second = std::max(merged.back().second, sp.second);
    } else {
      merged.push_back(sp);
    }
  }
  assert(merged.size() == 2);
  assert(merged[0].first == 900 && merged[0].second == 2500);
  assert(merged[1].first == 2900 && merged[1].second == 3300);
}

std::string buildSyntheticV2Table(double scalar_etch)
{
  std::ostringstream ss;
  ss << "IRCX_CAP_TABLE_V2\n";
  ss << "8.0\n";
  ss << "2\n";
  // Layer M1: width=0.1 wmin=0.1 smin=0.1 z0=0.5 z1=0.7
  ss << "M1 0.1 0.1 0.1 0.5 0.7 " << (scalar_etch != 0.0 ? 1 : 0) << "\n";
  if (scalar_etch != 0.0) {
    ss << "1 1 0.0 0.0 " << scalar_etch << "\n";
  }
  // Layer M2: width=0.1 wmin=0.1 smin=0.1 z0=0.9 z1=1.1
  ss << "M2 0.1 0.1 0.1 0.9 1.1 0\n";
  // 4 samples for M1 SUBSTRATE M2 with 1 right neighbor at various spacings/widths
  // Format: key \t c_ground c_right c_lower c_upper
  ss << "4\n";
  ss << "M1 SUBSTRATE M2 1000 100 0 1 150 250\t0.050 0.040 0.0 0.030\n";
  ss << "M1 SUBSTRATE M2 1000 100 0 1 250 350\t0.060 0.020 0.0 0.035\n";
  ss << "M1 SUBSTRATE M2 1000 200 0 1 200 300\t0.080 0.045 0.0 0.055\n";
  ss << "M1 SUBSTRATE M2 1000 200 0 1 300 400\t0.095 0.022 0.0 0.062\n";
  ss << "END\n";
  return ss.str();
}

void testPatternTableGreenAndEtch()
{
  const std::string tbl_zero = buildSyntheticV2Table(0.0);
  std::istringstream in_green(tbl_zero);
  std::istringstream in_legacy(tbl_zero);
  PatternCapLibrary lib_green(in_green, true);
  PatternCapLibrary lib_legacy(in_legacy, false);
  assert(lib_green.separatedCrossing());
  assert(lib_green.greenCoordsEnabled());
  assert(!lib_legacy.greenCoordsEnabled());

  // Exact sample hit & reflection symmetry (0 left, 1 right <-> 1 left, 0 right)
  const auto q_right = lib_green.query("M1 SUBSTRATE M2 1000 100 0 1 150 250");
  const auto q_left = lib_green.query("M1 SUBSTRATE M2 1000 100 1 0 -250 -150");
  assert(q_right.status == TableStatus::ok && q_left.status == TableStatus::ok);
  assert(q_right.caps.size() == 4 && q_left.caps.size() == 4);
  for (std::size_t i = 0; i < 4; ++i) {
    assert(std::abs(q_right.caps[i] - q_left.caps[i]) < 1e-12);
  }
  assert(q_right.caps[2] == 0.0);  // SUBSTRATE -> lower crossing cap == 0

  // Interpolated midpoint between gap=0.1 and gap=0.2 (monotone coupling decay)
  const auto q_mid_green = lib_green.query("M1 SUBSTRATE M2 1000 100 0 1 200 300");
  const auto q_mid_legacy = lib_legacy.query("M1 SUBSTRATE M2 1000 100 0 1 200 300");
  assert(q_mid_green.status == TableStatus::ok && q_mid_legacy.status == TableStatus::ok);
  assert(q_mid_green.caps[1] < 0.040 && q_mid_green.caps[1] > 0.020);
  assert(q_mid_legacy.caps[1] < 0.040 && q_mid_legacy.caps[1] > 0.020);
  // Green's function waveguide coordinates produce a distinct interpolation path from legacy log1p
  assert(std::abs(q_mid_green.caps[1] - q_mid_legacy.caps[1]) > 1e-5);

  // Positive scalar etch (narrowing): width 0.1 with etch=+0.01 -> etched width 0.08 (valid),
  // whereas etch=+0.06 collapses width 0.1 -> geometry_fallback on query!
  const std::string tbl_etch = buildSyntheticV2Table(0.01);
  std::istringstream in_etch(tbl_etch);
  PatternCapLibrary lib_etch(in_etch, true);
  const auto q_etch_ok = lib_etch.query("M1 SUBSTRATE M2 1000 100 0 1 150 250");
  assert(q_etch_ok.status == TableStatus::ok);
  // A super-narrow query width (0.05 um) with +0.01 per-side etch stays valid (0.03),
  // while a touching neighbor after negative etch is caught cleanly as geometry_fallback.
  const std::string tbl_neg_etch = buildSyntheticV2Table(-0.01);
  std::istringstream in_neg(tbl_neg_etch);
  PatternCapLibrary lib_neg(in_neg, true);
  // Master [-0.05, 0.05], neighbor [0.065, 0.165] (gap=0.015 < 0.02 negative etch sum -> shorts!)
  // Note smin=0.1 -> 0.25*smin=0.025, so test gap=0.018 with etch=-0.01 -> shorts if inDomain,
  // or gap=0.03 with etch=-0.02 -> inDomain passes, applyEtch detects short -> geometry_fallback.
  const std::string tbl_neg_strong = buildSyntheticV2Table(-0.02);
  std::istringstream in_neg_strong(tbl_neg_strong);
  PatternCapLibrary lib_neg_strong(in_neg_strong, true);
  const auto q_short = lib_neg_strong.query("M1 SUBSTRATE M2 1000 100 0 1 80 180");
  assert(q_short.status == TableStatus::geometry_fallback);
}

void testProcessEdgeUnclampedMonotonicity()
{
  const std::int64_t dbu = 2000;
  const double w_nom = 0.090;
  // Target M2 at z=[0.60, 0.78], crossing M3 at z=[0.96, 1.14] -> gap = 0.18 um (> w_nom)
  const CrossingLayerGeometry target{0.090, 0.60, 0.78};

  const double se_cbest = +0.010;   // narrows: w_eff = 0.070
  const double se_typ = 0.0;        // nominal: w_eff = 0.090
  const double se_cworst = -0.010;  // widens:  w_eff = 0.110

  const CrossingLayerGeometry c_cbest{w_nom - 2.0 * se_cbest, 0.96, 1.14};
  const CrossingLayerGeometry c_typ{w_nom - 2.0 * se_typ, 0.96, 1.14};
  const CrossingLayerGeometry c_cworst{w_nom - 2.0 * se_cworst, 0.96, 1.14};

  const auto m_cbest = crossingMarginUnclampedDbu(target, c_cbest, w_nom, 1.0, dbu);
  const auto m_typ = crossingMarginUnclampedDbu(target, c_typ, w_nom, 1.0, dbu);
  const auto m_cworst = crossingMarginUnclampedDbu(target, c_cworst, w_nom, 1.0, dbu);

  // Unclamped cap max(w_nom, w_eff) allows Cworst to expand beyond w_nom while keeping Cbest >= w_nom
  assert(m_cbest == std::llround(0.090 * dbu));
  assert(m_typ == std::llround(0.090 * dbu));
  assert(m_cworst == std::llround(0.110 * dbu));
  assert(m_cbest <= m_typ && m_typ < m_cworst);

  // Small-gap regime (gap = 0.02 um, cross_fringe_factor = 1.0 -> 0.5 * w_eff dominates):
  // strictly monotone across all three corners: Cbest < TYP < Cworst
  const CrossingLayerGeometry close_cbest{w_nom - 2.0 * se_cbest, 0.80, 0.98};
  const CrossingLayerGeometry close_typ{w_nom - 2.0 * se_typ, 0.80, 0.98};
  const CrossingLayerGeometry close_cworst{w_nom - 2.0 * se_cworst, 0.80, 0.98};
  const auto mc_cbest = crossingMarginUnclampedDbu(target, close_cbest, w_nom, 1.0, dbu);
  const auto mc_typ = crossingMarginUnclampedDbu(target, close_typ, w_nom, 1.0, dbu);
  const auto mc_cworst = crossingMarginUnclampedDbu(target, close_cworst, w_nom, 1.0, dbu);
  assert(mc_cbest < mc_typ && mc_typ < mc_cworst);
}

void testRetentionExactLayer()
{
  RetentionCurve curve;
  assert(curve.loadFromJsonText(
      "{\n  \"points\": [\n    [0.10, 0.72],\n    [0.25, 0.86],\n    [0.50, 0.95]\n  ],\n"
      "  \"corridor_transmission\": [\n    [0.10, 0.65],\n    [0.50, 0.20]\n  ]\n}\n"));
  assert(std::abs(curve.eval(0.0) - 0.72) < 1e-9);
  assert(std::abs(curve.eval(0.10) - 0.72) < 1e-9);
  assert(std::abs(curve.eval(0.25) - 0.86) < 1e-9);
  assert(std::abs(curve.evalCorridorTransmission(0.0) - 1.0) < 1e-9);
  assert(std::abs(curve.evalCorridorTransmission(0.10) - 0.65) < 1e-9);
  assert(std::abs(curve.evalCorridorTransmission(0.50) - 0.20) < 1e-9);
  assert(std::abs(curve.evalCorridorTransmission(1.0) - 0.0) < 1e-9);

  // Fail-fast on missing retention file (zero silent fallback to hardcoded process numbers)
  bool threw = false;
  try {
    RetentionCurve missing("/nonexistent/path/to/retention.json");
    (void)missing;
  } catch (const std::runtime_error&) {
    threw = true;
  }
  assert(threw);
  assert(std::abs(curve.eval(1.0) - 1.0) < 1e-9);
  assert(curve.eval(0.10) < curve.eval(0.25) && curve.eval(0.25) < curve.eval(0.50) && curve.eval(0.50) < curve.eval(1.0));

  // SUBSTRATE (below_lid == 0) MUST always return 1.0
  assert(evaluateExactLayerRetention(0, 0.0, curve) == 1.0);
  assert(evaluateExactLayerRetention(0, 0.1, curve) == 1.0);
  // Non-substrate layer evaluates curve at exact below_lid coverage
  assert(std::abs(evaluateExactLayerRetention(1, 0.25, curve) - 0.86) < 1e-9);

  // Verify MultiNeighborCache::layerCoverageForDesignId distinguishes exact below_lid=1 (M1) vs adjacent lid=2 (M2)
  LayerTable lt;
  lt.register_design_layer(1, "M1");
  lt.register_design_layer(2, "M2");
  lt.register_design_layer(3, "M3");
  lt.register_process_layer(0, "M1");
  lt.register_process_layer(1, "M2");
  lt.register_process_layer(2, "M3");
  lt.register_mapping("M1", "M1");
  lt.register_mapping("M2", "M2");
  lt.register_mapping("M3", "M3");

  auto make_wire = [](int32_t net, int32_t lid, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    TopoEdge e(net);
    e.set_layer_idx(lid);
    e.set_shape(GTLRectInt(x0, y0, x1, y1));
    return e;
  };
  TopoPool pool;
  // Net 0: horizontal master on M3 spanning x=[0, 1000], y=[450, 550]
  pool.add_net({}, {make_wire(0, 3, 0, 450, 1000, 550)});
  // Net 1: dense M1 crossing wires covering 50% of [0, 1000] (no M2 wires at all!)
  pool.add_net({}, {make_wire(1, 1, 0, 0, 500, 1000)});

  MultiNeighborCache cache(pool, &lt);
  const auto& m3_edge = pool.get_edge(0);
  const double cov_m2 = cache.layerCoverageForDesignId(m3_edge, 0, 1000, 0.001, 2, nullptr);
  const double cov_m1 = cache.layerCoverageForDesignId(m3_edge, 0, 1000, 0.001, 1, nullptr);
  assert(cov_m2 == 0.0);
  assert(std::abs(cov_m1 - 0.5) < 1e-9);
  assert(evaluateExactLayerRetention(1, cov_m1, curve) > evaluateExactLayerRetention(2, cov_m2, curve));
}

void testConfigPatternLibraryDir()
{
  ConfigFixture fixture;
  const auto& fdir = fixture.directory.path();
  const auto lib_dir = fdir / "test_lib";
  std::filesystem::create_directories(lib_dir / "base");
  std::filesystem::create_directories(lib_dir / "finite");
  std::filesystem::create_directories(lib_dir / "grid");

  // Touch dummy library files so resolveLibraryPaths() detects them
  {
    std::ofstream(lib_dir / "base" / "patterns.captab") << buildSyntheticV2Table(0.0);
    std::ofstream(lib_dir / "finite" / "finite.captab") << "dummy\n";
    std::ofstream(lib_dir / "grid" / "fallback.captab") << "dummy\n";
    std::ofstream(lib_dir / "xlayer.captab") << "M1 M3 0.1 0.01\n";
    std::ofstream(lib_dir / "retention.json") << "{\"points\": [[0.1, 0.75]]}\n";
  }

  // 1. Direct PatternCapConfig defaults & auto-resolution check
  PatternCapConfig pc;
  assert(!pc.enabled());
  pc.pattern_library_dir = lib_dir.string();
  pc.resolveLibraryPaths();
  assert(pc.enabled());
  assert(pc.pattern_table_path == (lib_dir / "base" / "patterns.captab").lexically_normal().string());
  assert(pc.finite_table_path == (lib_dir / "finite" / "finite.captab").lexically_normal().string());
  assert(pc.fallback_grid_path == (lib_dir / "grid" / "fallback.captab").lexically_normal().string());
  assert(pc.xlayer_table_path == (lib_dir / "xlayer.captab").lexically_normal().string());
  assert(pc.retention_file_path == (lib_dir / "retention.json").lexically_normal().string());

  // Verify exact mc39_win39 pure-physics defaults
  assert(pc.multi_rank == 1);
  assert(pc.green_coords == true);
  assert(pc.finite_interpolation == "kernel_coordinate");
  assert(pc.half_node_scale == true);
  assert(pc.patch_coverage == true);
  assert(pc.via_pad_union == false);
  assert(pc.cross_extension == "process_edge_unclamped");
  assert(pc.cross_fringe_factor == 1.0);
  assert(pc.cross_same_orient == "special_adj");
  assert(pc.etched_cross == true);
  assert(pc.xlayer_shielded == true);
  assert(pc.xlayer_shield_mode == "full");
  assert(pc.corridor_signed == true);
  assert(pc.xlayer_min_span == 2);
  assert(pc.xlayer_max_span == 4);
  assert(std::abs(pc.xlayer_max_gap - 0.0) < 1e-12);
  assert(std::abs(pc.xlayer_max_gap_smin_ratio - 7.5) < 1e-12);
  assert(std::abs(pc.xlayer_gnd_sub - 0.5) < 1e-12);
  assert(pc.via_3d_cap == true);
  assert(pc.via_3d_scale == 1.0);
  assert(pc.crossing_transmission == true);
  assert(pc.retention_upper == false);
  assert(pc.retention_exact_layer == true);
  assert(pc.stdcell_obs_context == "all");
  assert(pc.power_via_context == true);
  assert(pc.search_tracks == 80);

  // 2. End-to-end JSON parsing with an empty layout.
  const auto cfg_pattern = fdir / "pattern.json";
  {
    std::ofstream(cfg_pattern)
        << "{\n"
           "  \"thread_num\": 1,\n"
           "  \"output\": \"out_pattern\",\n"
           "  \"mapping_file\": \"mapping.map\",\n"
           "  \"corners\": [{\n"
           "    \"name\": \"TYP\",\n"
           "    \"temperature\": [25.0],\n"
           "    \"process_file\": \"typical.itf\",\n"
           "    \"pattern_library_dir\": \"" << lib_dir.string() << "\",\n"
           "    \"pattern_cap\": {\"xlayer_gnd_sub\": 0.35}\n"
           "  }]\n"
           "}\n";
  }

  {
    RCXI.initRCX({{"-config", cfg_pattern.string()}});
    const auto& corners = RCXDM.getConfig().corner_list;
    assert(corners.size() == 1);
    const auto& parsed_pc = corners[0].get_pattern_cap_config();
    assert(parsed_pc.enabled());
    assert(parsed_pc.pattern_table_path == (lib_dir / "base" / "patterns.captab").lexically_normal().string());
    assert(std::abs(parsed_pc.xlayer_gnd_sub - 0.35) < 1e-12);
    assert(parsed_pc.cross_extension == "process_edge_unclamped");
    // Confirm captab_file was not silently copied into fallback_grid_path
    assert(parsed_pc.fallback_grid_path == (lib_dir / "grid" / "fallback.captab").lexically_normal().string());
  }
}

void testUnifiedV2Bundle()
{
  ConfigFixture fixture;
  const auto& tmp_root = fixture.directory.path();

  const std::string base_text = buildSyntheticV2Table(0.0);
  const std::string grid_text =
      "P M1 SUBSTRATE - 0.1\n"
      "-1 -1 0.08 0 0\n"
      "-1 0.1 0.06 0 0.04\n"
      "0.1 -1 0.06 0.04 0\n"
      "0.1 0.1 0.05 0.04 0.04\n";
  const std::string xlayer_text =
      "# cross-layer coupling\n"
      "M1 M3 0.10 0.025\n"
      "M1 M3 0.30 0.010\n";
  const std::string ret_text =
      "{\n"
      "  \"points\": [[0.1, 0.75], [0.5, 0.95]],\n"
      "  \"corridor_transmission\": [[0.1, 0.50], [0.5, 0.05]]\n"
      "}\n";

  const auto bundle_path = tmp_root / "unified.captab";
  {
    std::ofstream out(bundle_path, std::ios::binary);
    out << base_text;
    writePatternCapSection(out, "GRID", grid_text);
    writePatternCapSection(out, "XLAYER", xlayer_text);
    writePatternCapSection(out, "RETENTION", ret_text);
  }
  const auto legacy_path = tmp_root / "legacy.captab";
  {
    std::ofstream(legacy_path) << grid_text;
  }
  const auto reject_v2_grid_path = tmp_root / "v2_grid.captab";
  {
    std::ofstream(reject_v2_grid_path) << "IRCX_PATTERN_GRID_V2\n" << grid_text;
  }

  // 1. Header auto-detection discriminates IRCX_CAP_TABLE_V2 from legacy and IRCX_PATTERN_GRID_V2
  assert(PatternCapConfig::isUnifiedCaptabFile(bundle_path.string()));
  assert(!PatternCapConfig::isUnifiedCaptabFile(legacy_path.string()));
  assert(!PatternCapConfig::isUnifiedCaptabFile(reject_v2_grid_path.string()));
  assert(!PatternCapConfig::isUnifiedCaptabFile((tmp_root / "missing.captab").string()));

  // 2. Round-trip bundle load verifies BASE, GRID, XLAYER, RETENTION
  const auto bundle = loadPatternCapBundleFile(bundle_path.string(), true, "kernel_coordinate");
  assert(bundle.base_lib != nullptr && bundle.base_lib->separatedCrossing());
  assert(bundle.finite_lib == nullptr);
  assert(bundle.fallback_grid != nullptr);
  assert(bundle.xlayer_table != nullptr && bundle.xlayer_table->loaded);
  assert(std::abs(bundle.xlayer_table->query("M1-M3", 0.20) - 0.0175) < 1e-9);
  assert(bundle.retention_curve != nullptr);
  assert(std::abs(bundle.retention_curve->eval(0.3) - 0.85) < 1e-9);
  assert(std::abs(bundle.retention_curve->evalCorridorTransmission(0.1) - 0.50) < 1e-9);
  assert(std::abs(bundle.retention_curve->evalCorridorTransmission(0.5) - 0.05) < 1e-9);

  // 3. Reject unknown or duplicate sections
  {
    std::ostringstream bad;
    bad << base_text;
    writePatternCapSection(bad, "UNKNOWN_SEC", "abc\n");
    bool threw = false;
    try {
      std::istringstream in(bad.str());
      (void) loadPatternCapBundleFromStream(in, true, "kernel_coordinate");
    } catch (const std::runtime_error&) {
      threw = true;
    }
    assert(threw);
  }
  {
    std::ostringstream dup;
    dup << base_text;
    writePatternCapSection(dup, "XLAYER", xlayer_text);
    writePatternCapSection(dup, "XLAYER", xlayer_text);
    bool threw = false;
    try {
      std::istringstream in(dup.str());
      (void) loadPatternCapBundleFromStream(in, true, "kernel_coordinate");
    } catch (const std::runtime_error&) {
      threw = true;
    }
    assert(threw);
  }

  // 4. Legacy "captab_file" JSON config auto-enables PatternCap engine for single-file V2 bundle
  const auto cfg_v2 = tmp_root / "unified_v2.json";
  std::ofstream(cfg_v2)
      << "{\n"
         "  \"thread_num\": 1,\n"
         "  \"output\": \"out_v2\",\n"
         "  \"mapping_file\": \"mapping.map\",\n"
         "  \"corners\": [{\n"
         "    \"name\": \"TYP\",\n"
         "    \"temperature\": [25.0],\n"
         "    \"process_file\": \"typical.itf\",\n"
         "    \"captab_file\": \"" << bundle_path.string() << "\"\n"
         "  }]\n"
         "}\n";
  RCXI.initRCX({{"-config", cfg_v2.string()}});
  const auto& corners = RCXDM.getConfig().corner_list;
  assert(corners.size() == 1);
  assert(corners[0].get_pattern_cap_config().enabled());
  assert(corners[0].get_pattern_cap_config().pattern_table_path == bundle_path.string());
}

void testDirect25DEngine()
{
  // A 1 um wire has an obstruction beside one half and a grounded pin beside the other.
  LayoutData layout;
  layout.get_routing_layer_map().try_emplace(1);
  layout.get_net_list().emplace_back();
  layout.get_obs_context_shapes().emplace_back(1, GTLRectInt(0, 200, 500, 300));
  layout.get_grounded_pin_context_shapes().emplace_back(1, GTLRectInt(500, 300, 1000, 400));
  TopoEdge wire(0);
  wire.set_layer_idx(1);
  wire.set_shape(GTLRectInt(0, 0, 1000, 100));
  TopoPool original;
  original.add_net({}, {wire});

  PatternCapConfig cfg;
  cfg.stdcell_pg_pin_context = true;
  auto projection = buildCapTopology(layout, original, cfg);
  assert(projection.topology.get_special_edge_pool().size() == 2);
  std::istringstream table(buildSyntheticV2Table(0.0));
  MultiNeighborCache cache(projection.topology, nullptr);
  cache.bindCorner(cfg, std::make_shared<PatternCapLibrary>(table), nullptr);
  const auto pieces = cache.pieces(projection.topology.get_edge(0), 0, 1000, 0.001, "M1", "SUBSTRATE", "M2");
  assert(pieces.size() == 2 && pieces[0].hi == 500 && pieces[1].lo == 500);
  const auto first = cache.caps(pieces[0]);
  const auto second = cache.caps(pieces[1]);
  assert(first.size() == 4 && second.size() == 4);
  test::requireNear(first[1], 0.040);
  test::requireNear(second[1], 0.020);
  test::requireNear(first[3], 0.030);
  test::requireNear(second[3], 0.035);
}

void testGridLookupMatchesEngine()
{
  std::istringstream table(buildSyntheticV2Table(0.0));
  PatternCapLibrary engine(table);
  std::istringstream grid_text(
      "IRCX_PATTERN_GRID_V2\nP M1 SUBSTRATE M2 0.1\n"
      "-1 -1 0.08 0 0 0 0.03\n-1 0.1 0.05 0 0.04 0 0.03\n"
      "0.1 -1 0.05 0.04 0 0 0.03\n0.1 0.1 0.04 0.04 0.04 0 0.03\n");
  FallbackPatternGrid grid;
  grid.read(grid_text);
  const auto hit = grid.query("M1", "SUBSTRATE", "M2", 0.1, -1, 0.1);
  const auto direct = engine.query("M1 SUBSTRATE M2 1000 100 0 1 150 250");
  assert(direct.status == TableStatus::ok && direct.caps.size() == 4);
  test::requireNear(hit.ground, direct.caps[0]);
  test::requireNear(hit.right, direct.caps[1]);
  test::requireNear(hit.lower, direct.caps[2]);
  test::requireNear(hit.upper, direct.caps[3]);
}

void testBinaryIORoundtrip()
{
  test::TemporaryDirectory directory("ircx-captab");
  const auto path = directory.path() / "roundtrip.captab";
  const auto base = buildSyntheticV2Table(0.0);
  {
    std::ofstream out(path, std::ios::binary);
    out << base;
    writePatternCapSection(out, "XLAYER", "M1 M3 0.10 0.025\r\nM1 M3 0.30 0.010");
  }
  const auto bundle = loadPatternCapBundleFile(path.string(), true, "kernel_coordinate");
  assert(bundle.base_lib && bundle.xlayer_table);
  std::istringstream original(base);
  const std::string key = "M1 SUBSTRATE M2 1000 100 0 1 150 250";
  const auto result = bundle.base_lib->query(key);
  assert(result.status == TableStatus::ok && result.caps == PatternCapLibrary(original).query(key).caps);
  test::requireNear(bundle.xlayer_table->query("M1-M3", 0.20), 0.0175);
}

void testV1FallbackCompatibility()
{
  ConfigFixture fixture;
  const auto& dir = fixture.directory.path();
  const auto v1 = dir / "patterns.captab";
  std::ofstream(v1) << "IRCX_CAP_TABLE_V1\n8.0\n1\nM1 0.1 0.1 0.1 0.5 0.7 0\n1\n"
                       "M1 SUBSTRATE - 1000 100 0 1 150 250\t0.06 0.04\nEND\n";
  assert(PatternCapConfig::isUnifiedCaptabFile(v1.string()));
  PatternCapLibrary library(v1.string());
  assert(!library.separatedCrossing());
  const auto direct = library.query("M1 SUBSTRATE - 1000 100 0 1 150 250");
  assert(direct.status == TableStatus::ok && direct.caps.size() == 2);

  const auto legacy = dir / "typical.captab";
  std::ofstream(legacy) << "P M1 SUBSTRATE - 0.1\n-1 -1 0.08 0 0\n-1 0.1 0.06 0 0.04\n"
                           "0.1 -1 0.06 0.04 0\n0.1 0.1 0.05 0.04 0.04\n";
  const auto cfg = dir / "legacy.json";
  std::ofstream(cfg) << R"({
    "thread_num": 1, "output": "out", "mapping_file": "mapping.map",
    "corners": [{"name": "TYP", "process_file": "typical.itf", "captab_file": "typical.captab"}]
  })";
  RCXI.initRCX({{"-config", cfg.string()}});
  const auto& corners = RCXDM.getConfig().corner_list;
  assert(corners.size() == 1 && !corners[0].get_pattern_cap_config().enabled());
  assert(corners[0].get_captab_file_path() == legacy.string());
  FallbackPatternGrid grid(legacy.string());
  assert(!grid.separatedCrossing());
  const auto hit = grid.query("M1", "SUBSTRATE", "-", 0.1, -1, 0.1);
  test::requireNear(hit.ground_low + hit.ground_high, direct.caps[0]);
  test::requireNear(hit.right, direct.caps[1]);
}

void testEmptyMappingFile()
{
  ConfigFixture fixture;
  const auto cfg = fixture.directory.path() / "empty_mapping.json";
  std::ofstream(cfg) << R"({
    "thread_num": 1, "output": "out", "mapping_file": "",
    "corners": [{"name": "TYP", "process_file": "typical.itf", "captab_file": "typical.captab"}]
  })";
  try {
    RCXI.initRCX({{"-config", cfg.string()}});
  } catch (const std::runtime_error& error) {
    test::require(std::string(error.what()) == "mapping_file must not be empty", error.what());
    return;
  }
  throw std::runtime_error("accepted an empty mapping_file");
}

}  // namespace

int main(int argc, char** argv)
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  const std::vector<ircx::test::TestCase> tests{
      {"exact_cross_coverage", testExactCrossCoverage},
      {"pattern_table_green_etch", testPatternTableGreenAndEtch},
      {"process_edge_unclamped", testProcessEdgeUnclampedMonotonicity},
      {"retention_exact_layer", testRetentionExactLayer},
      {"config_pattern_library_dir", testConfigPatternLibraryDir},
      {"unified_v2_bundle", testUnifiedV2Bundle},
      {"direct_25d_engine", testDirect25DEngine},
      {"grid_lookup_matches_engine", testGridLookupMatchesEngine},
      {"binary_io_roundtrip", testBinaryIORoundtrip},
      {"v1_fallback_compatibility", testV1FallbackCompatibility},
      {"empty_mapping_file", testEmptyMappingFile},
  };
  const std::string scenario = argc > 1 ? argv[1] : "all";
  if (scenario == "all") return ircx::test::runTests(tests);
  for (const auto& test : tests) {
    if (test.first == scenario) return ircx::test::runTests({test});
  }
  std::cerr << "Unknown scenario " << scenario << '\n';
  return EXIT_FAILURE;
}
