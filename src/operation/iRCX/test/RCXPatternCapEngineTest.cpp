// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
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
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "CrossingFringe.hpp"
#include "DataManager.hpp"
#include "ExactCrossCoverage.hpp"
#include "MultiNeighborCache.hpp"
#include "PatternCapConfig.hpp"
#include "RCXInterface.hpp"
#include "support/InterfaceFixture.hpp"

namespace {

using namespace ircx;
using namespace ircx::pattern_cap;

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

void testProcessEdgeUnclampedMonotonicity()
{
  const std::int64_t dbu = 2000;
  const double w_nom = 0.090;
  const CrossingLayerGeometry target{0.090, 0.60, 0.78};

  const double se_cbest = +0.010;
  const double se_typ = 0.0;
  const double se_cworst = -0.010;

  const CrossingLayerGeometry c_cbest{w_nom - 2.0 * se_cbest, 0.96, 1.14};
  const CrossingLayerGeometry c_typ{w_nom - 2.0 * se_typ, 0.96, 1.14};
  const CrossingLayerGeometry c_cworst{w_nom - 2.0 * se_cworst, 0.96, 1.14};

  const auto m_cbest = crossingMarginUnclampedDbu(target, c_cbest, w_nom, 1.0, dbu);
  const auto m_typ = crossingMarginUnclampedDbu(target, c_typ, w_nom, 1.0, dbu);
  const auto m_cworst = crossingMarginUnclampedDbu(target, c_cworst, w_nom, 1.0, dbu);

  assert(m_cbest == std::llround(0.090 * dbu));
  assert(m_typ == std::llround(0.090 * dbu));
  assert(m_cworst == std::llround(0.110 * dbu));
  assert(m_cbest <= m_typ && m_typ < m_cworst);

  const CrossingLayerGeometry close_cbest{w_nom - 2.0 * se_cbest, 0.80, 0.98};
  const CrossingLayerGeometry close_typ{w_nom - 2.0 * se_typ, 0.80, 0.98};
  const CrossingLayerGeometry close_cworst{w_nom - 2.0 * se_cworst, 0.80, 0.98};
  const auto mc_cbest = crossingMarginUnclampedDbu(target, close_cbest, w_nom, 1.0, dbu);
  const auto mc_typ = crossingMarginUnclampedDbu(target, close_typ, w_nom, 1.0, dbu);
  const auto mc_cworst = crossingMarginUnclampedDbu(target, close_cworst, w_nom, 1.0, dbu);
  assert(mc_cbest < mc_typ && mc_typ < mc_cworst);
}

void testUnifiedV2EndToEnd()
{
  ircx::test::InterfaceFixture fixture;
  fixture.prepare();
  fixture.addNet("n1", 1400);  // parallel neighbor at gap = 0.2 um (width = 0.2 um)
  const auto fdir = fixture.directory();

  const auto itf_path = fdir / "v2_1m.itf";
  std::ofstream(itf_path)
      << "TECHNOLOGY = V2_E2E_1M\n"
         "GLOBAL_TEMPERATURE = 25\n"
         "DIELECTRIC PASS { THICKNESS=0.80 ER=4.0 }\n"
         "CONDUCTOR metal1 { THICKNESS=0.20 WMIN=0.10 SMIN=0.10 RPSQ=0.12 CAPACITIVE_ONLY_ETCH=0.005 }\n"
         "DIELECTRIC ILD0 { THICKNESS=0.50 ER=4.0 }\n";

  // Default captab_gen mode generates unified binary IRCX_CAPTAB_V2 directly from ITF.
  const auto v2_path = fdir / "v2_1m.captab.gz";
  RCXI.captabGen(std::map<std::string, std::any>{
      {"-itf", itf_path.string()},
      {"-out", v2_path.string()},
      {"-preset", std::string("fast")},
      {"-domain", std::string("4.0")},
      {"-threads", std::string("8")},
  });
  assert(PatternCapConfig::isUnifiedCaptabFile(v2_path.string()));
  assert(!PatternCapConfig::isUnifiedCaptabFile((fdir / "typical.captab").string()));
  assert(!PatternCapConfig::isUnifiedCaptabFile((fdir / "missing.captab").string()));

  const auto cfg_v2 = fdir / "unified_v2.json";
  std::ofstream(cfg_v2)
      << "{\n"
         "  \"thread_num\": 2,\n"
         "  \"output\": \"out_v2\",\n"
         "  \"mapping_file\": \"mapping.map\",\n"
         "  \"corners\": [{\n"
         "    \"name\": \"TYP\",\n"
         "    \"temperature\": [25.0],\n"
         "    \"process_file\": \"v2_1m.itf\",\n"
         "    \"captab_file\": \"" << v2_path.string() << "\"\n"
         "  }]\n"
         "}\n";

  RCXI.initRCX({{"-config", cfg_v2.string()}});
  const auto& corners = RCXDM.getConfig().corner_list;
  assert(corners.size() == 1 && corners[0].get_pattern_cap_config().enabled());

  RCXI.runRCX();
  const auto spef_path = fdir / "out_v2" / "spef_writer" / "interface_test_TYP_25C.spef";
  assert(std::filesystem::is_regular_file(spef_path));
  std::ifstream spef_in(spef_path);
  std::string spef_text((std::istreambuf_iterator<char>(spef_in)), std::istreambuf_iterator<char>());
  assert(spef_text.find("n0") != std::string::npos);
  assert(spef_text.find("n1") != std::string::npos);
  assert(spef_text.find("*D_NET ") != std::string::npos);
  assert(spef_text.find("*CAP") != std::string::npos);
  assert(spef_text.find("nan") == std::string::npos && spef_text.find("inf") == std::string::npos);

  // Expect both ground and explicit lateral coupling between n0 and n1.
  auto& rc_data = RCXDM.getDatabase().get_rc_data();
  assert(!rc_data.get_merged_coupling_capacitance_map().empty());
  bool found_pos_cpl = false;
  for (const auto& [k, vals] : rc_data.get_merged_coupling_capacitance_map()) {
    (void) k;
    for (double c : vals) {
      if (c > 1e-4) found_pos_cpl = true;
    }
  }
  assert(found_pos_cpl);

  // Process mismatch check: pairing the V2 library against a different thickness ITF must throw.
  const auto bad_itf = fdir / "v2_mismatch.itf";
  std::ofstream(bad_itf)
      << "TECHNOLOGY = V2_E2E_1M\n"
         "GLOBAL_TEMPERATURE = 25\n"
         "DIELECTRIC PASS { THICKNESS=0.80 ER=4.0 }\n"
         "CONDUCTOR metal1 { THICKNESS=0.45 WMIN=0.10 SMIN=0.10 RPSQ=0.12 }\n"
         "DIELECTRIC ILD0 { THICKNESS=0.50 ER=4.0 }\n";
  const auto cfg_bad = fdir / "unified_v2_bad.json";
  std::ofstream(cfg_bad)
      << "{\n"
         "  \"thread_num\": 1,\n"
         "  \"output\": \"out_bad\",\n"
         "  \"mapping_file\": \"mapping.map\",\n"
         "  \"corners\": [{\n"
         "    \"name\": \"TYP\",\n"
         "    \"temperature\": [25.0],\n"
         "    \"process_file\": \"v2_mismatch.itf\",\n"
         "    \"captab_file\": \"" << v2_path.string() << "\"\n"
         "  }]\n"
         "}\n";
  RCXI.destroyRCX();
  RCXI.initRCX({{"-config", cfg_bad.string()}});
  bool threw = false;
  try {
    RCXI.runRCX();
  } catch (const std::exception&) {
    threw = true;
  }
  assert(threw);
}

}  // namespace

int main(int argc, char** argv)
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  const std::string scenario = (argc > 1) ? std::string(argv[1]) : std::string("all");
  if (scenario == "all" || scenario == "exact_cross_coverage") {
    testExactCrossCoverage();
  }
  if (scenario == "all" || scenario == "process_edge_unclamped") {
    testProcessEdgeUnclampedMonotonicity();
  }
  if (scenario == "all" || scenario == "unified_v2_bundle") {
    testUnifiedV2EndToEnd();
  }
  return EXIT_SUCCESS;
}
