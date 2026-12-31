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
#include <any>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "CapExtractor.hpp"
#include "CapResponseEvaluator.hpp"
#include "CrossingFringe.hpp"
#include "DataManager.hpp"
#include "ExactCrossCoverage.hpp"
#include "MultiNeighborCache.hpp"
#include "PatchCoverage.hpp"
#include "RCXInterface.hpp"
#include "ReciprocalCap.hpp"
#include "SpefParser.hh"
#include "json.hpp"
#include "signoff/CapLibraryIO.hpp"
#include "Utility.hpp"
#include "support/SignoffFixture.hpp"
#include "support/TestSupport.hpp"

namespace {

using namespace ircx;
using namespace ircx::pattern_cap;

struct RawRect
{
  std::int64_t lo, hi, flo, fhi;
};

std::vector<ExactCrossCoverage::Span> bruteForceQuery(const std::vector<RawRect>& rects, std::int64_t lo, std::int64_t hi,
                                                      std::int64_t fixed, std::int64_t ext)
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

void setParallelWires(int layer_count = 1)
{
  struct ParallelWires final : ircx::RCXDesignSource
  {
    int layer_count = 1;
    void wrapDatabase(ircx::Database& db) override
    {
      db.get_layer_table().register_design_layer(0, "SUBSTRATE");
      auto& layout = db.get_layout_data();
      layout.set_design_name("interface_test");
      layout.set_dbu_per_micron(1000);
      layout.set_die_shape(GTLRectInt(0, 0, 4000, 4000));
      TrackInfo tracks;
      tracks.set_x_origin(0);
      tracks.set_y_origin(0);
      tracks.set_x_step(200);
      tracks.set_y_step(200);
      tracks.set_x_count(21);
      tracks.set_y_count(21);
      for (int lid = 1; lid <= layer_count; ++lid) {
        const auto name = "M" + std::to_string(lid);
        db.get_layer_table().register_design_layer(lid, name);
        auto& layer = layout.get_routing_layer_map()[lid];
        layer.set_layer_idx(lid);
        layer.set_layer_name(name);
        layer.set_layer_width(200);
        layer.set_is_prefer_horizontal(lid == 1);
        layer.set_track_info(tracks);
      }

      // Two 200 nm wires with a 200 nm gap.
      for (int32_t index : {0, 1}) {
        const std::string name = "n" + std::to_string(index);
        db.get_spef_name_data().get_net_name_list().push_back(name);
        auto& net = layout.get_net_list().emplace_back();
        net.set_net_idx(index);
        net.set_net_name(name);
        const int32_t y = 1000 + 400 * index;
        auto& segment = net.get_segment_list().emplace_back();
        segment.set_layer_idx(1);
        segment.set_start_point(GTLPointInt(1000, y));
        segment.set_end_point(GTLPointInt(2000, y));
        segment.set_shape(GTLRectInt(900, y - 100, 2100, y + 100));
      }
    }
  };
  auto source = std::make_shared<ParallelWires>();
  source->layer_count = layer_count;
  RCXI.setDesignSource(source);
}

void expectRejection(const auto& operation, const std::string& diagnostic)
{
  std::string caught;
  try {
    operation();
  } catch (const std::exception& error) {
    caught = error.what();
  }
  RCXI.abortRCX();
  test::require(caught.find(diagnostic) != std::string::npos, "expected " + diagnostic + ", got: " + caught);
}

void testSignoffEndToEnd()
{
  setParallelWires();
  const test::TemporaryDirectory temp("ircx-signoff");
  const auto& fdir = temp.path();
  std::ofstream(fdir / "mapping.map") << "conducting_layers\nM1 metal1\nvia_layers\nmarker_layers\nremove_layers\nPO\nCT\n";

  const auto itf_path = fdir / "signoff_1m.itf";
  std::ofstream(itf_path) << "TECHNOLOGY = SIGNOFF_E2E_1M\n"
                             "GLOBAL_TEMPERATURE = 25\n"
                             "DIELECTRIC PASS { THICKNESS=0.80 ER=4.0 }\n"
                             "CONDUCTOR metal1 { THICKNESS=0.20 WMIN=0.10 SMIN=0.10 RPSQ=0.12 CAPACITIVE_ONLY_ETCH=0.005 }\n"
                             "DIELECTRIC ILD0 { THICKNESS=0.50 ER=4.0 }\n";

  // Default captab_gen mode generates unified binary IRCX_CAPTAB directly from ITF.
  const auto signoff_path = fdir / "signoff_1m.captab.gz";
  RCXI.captabGen(std::map<std::string, std::any>{
      {"-itf", itf_path.string()},
      {"-out", signoff_path.string()},
      {"-preset", std::string("fast")},
      {"-domain", std::string("4.0")},
      {"-threads", std::string("8")},
  });
  const auto cfg_signoff = fdir / "unified_signoff.json";
  nlohmann::json config = {{"thread_num", 2}, {"output", "out_signoff"}, {"mapping_file", "mapping.map"}};
  config["corners"] = {{{"name", "TYP"}, {"temperature", {25.0}}, {"process_file", "signoff_1m.itf"},
                        {"captab_file", signoff_path.string()}}};
  std::ofstream(cfg_signoff) << config;

  RCXI.initRCX({{"-config", cfg_signoff.string()}});
  const auto& corners = RCXDM.getDatabase().get_corner_data_list();
  assert(corners.size() == 1 && corners[0].get_cap_library());

  RCXI.runRCX();
  const auto spef_path = fdir / "out_signoff" / "spef_writer" / "interface_test_TYP_25C.spef";
  assert(std::filesystem::is_regular_file(spef_path));
  std::ifstream spef_in(spef_path);
  std::string spef_text((std::istreambuf_iterator<char>(spef_in)), std::istreambuf_iterator<char>());
  assert(spef_text.find("n0") != std::string::npos);
  assert(spef_text.find("n1") != std::string::npos);
  assert(spef_text.find("*D_NET ") != std::string::npos);
  assert(spef_text.find("*CAP") != std::string::npos);
  assert(spef_text.find("nan") == std::string::npos && spef_text.find("inf") == std::string::npos);

  // Expect both ground and explicit lateral coupling between n0 and n1.
  const auto& pairs = RCXDM.getDatabase().get_rc_data().get_merged_coupling_capacitance_map();
  assert(pairs.size() == 1 && pairs.at(CouplingKey(0, 1)).at(0) > 1e-4);

  // Process mismatch check: pairing the signoff library against a different thickness ITF must throw.
  const auto bad_itf = fdir / "signoff_mismatch.itf";
  std::ofstream(bad_itf) << "TECHNOLOGY = SIGNOFF_E2E_1M\n"
                            "GLOBAL_TEMPERATURE = 25\n"
                            "DIELECTRIC PASS { THICKNESS=0.80 ER=4.0 }\n"
                            "CONDUCTOR metal1 { THICKNESS=0.45 WMIN=0.10 SMIN=0.10 RPSQ=0.12 }\n"
                            "DIELECTRIC ILD0 { THICKNESS=0.50 ER=4.0 }\n";
  const auto cfg_bad = fdir / "unified_signoff_bad.json";
  config["thread_num"] = 1;
  config["output"] = "out_bad";
  config["corners"][0]["process_file"] = bad_itf.filename().string();
  std::ofstream(cfg_bad) << config;
  RCXI.destroyRCX();
  expectRejection([&] { RCXI.initRCX({{"-config", cfg_bad.string()}}); }, "fingerprint mismatch");
  RCXInterface::destroyInst();
  Utility::destroyInst();
}

void writeLegacyGrid(const std::filesystem::path& path, const std::string& master)
{
  std::ofstream table(path);
  table << "\n  # Layout microns and fF/um\n";
  // Both width and each present gap require interpolation at the drawn .2 um.
  const auto side = [](double gap) { return gap < 0 ? 0.0 : 7.0 - 10.0 * gap; };
  for (double width : {.1, .3}) {
    table << "P\t" << master << " SUBSTRATE - " << width << '\n';
    for (double left : {-1., .1, .3}) {
      for (double right : {-1., .1, .3}) {
        table << left << ' ' << right << ' ' << 20.0 * width << ' ' << side(left) << ' ' << side(right) << '\n';
      }
    }
  }
}

void testCaptabCompatibility(const std::string& scenario)
{
  using nlohmann::json;
  const bool scaled = scenario == "legacy_text_scaled";
  const bool partial = scenario == "legacy_missing_layer";
  const bool mixed = scenario == "mixed_corners";
  setParallelWires(partial ? 2 : 1);
  const test::TemporaryDirectory temp("ircx-captab");
  const auto& dir = temp.path();
  std::ofstream(dir / "mapping.map") << "M1 metal1\nM2 metal2\n";
  std::string process = scaled ? "HALF_NODE_SCALE_FACTOR=.9\n" : "";
  process += "CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 }\n";
  if (partial) process += "CONDUCTOR metal2 { THICKNESS=.1 RPSQ=.12 }\n";
  test::writeSignoffFixture(dir / "process.itf", dir / "binary.captab", process);
  const auto table = dir / "legacy.captab";
  writeLegacyGrid(table, partial ? "M2" : scaled ? "M1" : "metal1");

  const json legacy = {{"name", "LEGACY"}, {"temperature", {25}}, {"process_file", "process.itf"},
                       {"captab_file", "legacy.captab"}, {"spef_file", json::array({{{"25", "./TYP.spef"}}})}};
  json corners = json::array({legacy});
  const auto init = [&] {
    const auto config = dir / "rcx.json";
    std::ofstream(config) << json{{"thread_num", 2}, {"output", "output"}, {"mapping_file", "mapping.map"}, {"corners", corners}};
    RCXI.initRCX({{"-config", config.string()}});
  };

  if (scenario == "reject_spef_file") {
    auto& spef = corners[0]["spef_file"];
    spef = 42;
    expectRejection(init, "spef_file must be a string, array or object");
    for (const auto& entry : json::array({false, {{"25", 42}}, {{"25", "a"}, {"125", "b"}}})) {
      spef = json::array({entry});
      expectRejection(init, "spef_file array entries");
    }
    spef = json::array({{{"25C", "a"}}});
    expectRejection(init, "spef_file temperature must be numeric and finite");
  } else if (scenario == "reject_text") {
    std::ofstream(table) << "arbitrary non-captab text\n";
    expectRejection(init, "magic");
    std::ofstream(table) << "P M1 SUBSTRATE - .2\n-1 -1 0 0 0\n";
    expectRejection(init, "incomplete Cartesian grid");
  } else if (partial) {
    init();
    expectRejection([] { RCXI.runRCX(); }, "invalid signoff wire context");
  } else {
    if (mixed) {
      corners[0] = {{"name", "BINARY"}, {"temperature", {25}}, {"process_file", "process.itf"}, {"captab_file", "binary.captab"}};
      auto alias = corners[0];
      alias["name"] = "BINARY_ALIAS";
      alias["captab_file"] = "./binary.captab";
      corners.push_back(alias);
      corners.push_back(legacy);
    } else if (!scaled) {
      const json variants = {{"STRING", "a.spef"}, {"ARRAY", {"b.spef"}}, {"MAP", {{"25", "c.spef"}}}};
      for (const auto& [name, value] : variants.items()) {
        auto alias = legacy;
        alias["name"] = name;
        alias["spef_file"] = value;
        alias["captab_file"] = "./legacy.captab";
        corners.push_back(alias);
      }
    }
    init();
    auto& db = RCXDM.getDatabase();
    const auto& loaded = db.get_corner_data_list();
    assert(loaded.size() == corners.size());
    RCXI.runRCX();
    auto& rc = db.get_rc_data();
    const auto& pairs = rc.get_merged_coupling_capacitance_map();
    assert(pairs.size() == 1);
    for (std::size_t c = 0; c < loaded.size(); ++c) {
      const bool grid = !mixed || c == loaded.size() - 1;
      if (grid) {
        assert(!loaded[c].get_cap_library() && loaded[c].get_legacy_pattern_grid());
        assert(loaded[c].get_legacy_pattern_grid() == loaded.back().get_legacy_pattern_grid());
      } else {
        assert(loaded[c].get_cap_library() && !loaded[c].get_legacy_pattern_grid());
        assert(loaded[c].get_cap_library() == loaded.front().get_cap_library());
      }
      // Interpolated legacy capacitances use the full 1.2 layout microns, even at scale .9.
      for (int net : {0, 1}) {
        const auto& ground = rc.get_corner_net_ground_capacitance_list({static_cast<int>(c), net});
        assert(ground.size() == 1);
        test::requireNear(ground.front(), grid ? 4.8 : 3.3);
      }
      test::requireNear(pairs.at(CouplingKey(0, 1)).at(c), grid ? 6.0 : 3.6);
      spef::SpefReader reader;
      const auto path = dir / "output/spef_writer" / ("interface_test_" + corners[c]["name"].get<std::string>() + "_25C.spef");
      test::require(reader.read(path.string()) && reader.getSpefFile()->nets.size() == 2, "unreadable " + path.string());
    }
    RCXI.destroyRCX();
  }
  RCXInterface::destroyInst();
  Utility::destroyInst();
}

void testCrossLayerGroundDebit()
{
  Logger::initInst();
  Utility::initInst();
  CapExtractor::initInst();
  DataManager::initInst();
  RCXDM.getConfig().thread_number = 2;
  auto& db = RCXDM.getDatabase();
  auto& layout = db.get_layout_data();
  auto& layers = db.get_layer_table();
  layout.set_dbu_per_micron(1000);
  layout.get_net_list().resize(2);
  for (int id = 1; id <= 3; ++id) {
    const auto name = "M" + std::to_string(id);
    layers.register_design_layer(id, name);
    layers.register_process_layer(id, name);
    layers.register_mapping(name, name);
    layout.get_routing_layer_map()[id].set_layer_idx(id);
  }
  auto& pool = db.get_topo_pool();
  auto wire = [](int net, int lid, int y) {
    TopoEdge edge(net);
    edge.set_layer_idx(lid);
    edge.set_shape(GTLRectInt(0, y, 1000, y + 100));
    return edge;
  };
  pool.add_net({}, {wire(0, 1, 0)});
  pool.add_net({}, {wire(1, 3, 400)});
  auto& corner = db.get_corner_data_list().emplace_back();
  struct Expected
  {
    double coupling, lower_ground, upper_ground;
  };
  auto run = [&](double upper_spacing, Expected expected, float multiplier = 1.f, float transmission = 1.f) {
    const auto parsed = itf::parse(
        "DIELECTRIC ILD { HEIGHT=0 THICKNESS=3 ER=4 }\n"
        "CONDUCTOR M1 { HEIGHT=.4 THICKNESS=.1 WMIN=.1 SMIN=.1 RPSQ=.1 }\n"
        "CONDUCTOR M2 { HEIGHT=.8 THICKNESS=.1 WMIN=.1 SMIN=.1 RPSQ=.1 }\n"
        "CONDUCTOR M3 { HEIGHT=1.2 THICKNESS=.1 WMIN=.1 SMIN="
            + std::to_string(upper_spacing) + " RPSQ=.1 }\n",
        "cross_layer.itf");
    assert(parsed);
    auto process = std::make_shared<const itf::Technology>(*parsed.technology);
    corner.set_process_technology(process);
    auto library = test::fixtureLibrary(field_solver::FieldStackAdapter::build(*process));
    for (auto& tensor : library.tensors) {
      if (tensor.kind == signoff::ResponseKind::kLayerPair) {
        for (auto& value : tensor.payload) value *= multiplier;
      } else if (tensor.kind == signoff::ResponseKind::kTransmission) {
        std::ranges::fill(tensor.payload, transmission);
      }
    }
    corner.set_cap_library(std::make_shared<const signoff::CapLibrary>(std::move(library)));
    RCXCE.extract();
    auto& rc = db.get_rc_data();
    const auto& pairs = rc.get_merged_coupling_capacitance_map();
    assert(pairs.size() == 1);
    test::requireNear(pairs.at(CouplingKey(0, 1)).front(), expected.coupling);
    test::requireNear(rc.get_corner_net_ground_capacitance_list({0, 0}).front(), expected.lower_ground);
    test::requireNear(rc.get_corner_net_ground_capacitance_list({0, 1}).front(), expected.upper_ground);
  };
  // Each wire starts at 2 fF. Their directed estimates are 1 and 2 fF, respectively.
  run(.1, {1.5, 1.5, 1.0});
  run(.01, {1.0, 1.5, 2.0});      // Only the lower wire sees its partner.
  run(.1, {6.0, 0.0, 0.0}, 4.f);  // Clamping ground leaves the emitted coupling intact.
  // The screen intersects the corridor but neither wire centerline. Only transmission changes.
  TopoEdge screen;
  screen.set_layer_idx(2);
  screen.set_shape(GTLRectInt(375, 100, 625, 400), false);
  pool.add_special_edge_list({screen});
  run(.1, {1.5 * .25, 1.875, 1.75}, 1.f, .25f);
  run(.1, {1.5 * .75, 1.625, 1.25}, 1.f, .75f);

  // A same-net neighbor outside M1's search window shields only M3. M1's debit stays at 0.5 fF.
  pool = TopoPool{};
  pool.add_net({}, {wire(0, 1, 0)});
  pool.add_net({}, {wire(1, 3, 400), wire(1, 3, 2400)});
  constexpr double upper_shield = 1.75 / 2.0;
  run(.1, {1.5 * upper_shield, 1.5, 1.75 - upper_shield});

  // An unmapped routing layer covers half of M3 with no fringe extension.
  // That half uses the fallback response and a unit shield.
  layers.register_design_layer(4, "M4");
  layout.get_routing_layer_map()[4].set_layer_idx(4);
  TopoEdge crossing;
  crossing.set_layer_idx(4);
  crossing.set_shape(GTLRectInt(0, 300, 500, 900), false);
  pool.add_special_edge_list({crossing});
  constexpr double partial_shield = (1.0 + upper_shield) * 0.5;
  run(.1, {1.5 * partial_shield, 1.5, 1.75 - partial_shield});

  DataManager::destroyInst();
  CapExtractor::destroyInst();
  Utility::destroyInst();
  Logger::destroyInst();
}

void testReciprocityAndLayerMapping()
{
  ReciprocalCap reciprocal;
  reciprocal.add(true, 0, 10, 20);
  reciprocal.add(false, 5, 15, 40);
  assert(reciprocal.value() == 45);  // 5*2 + 5*(2+4)/2 + 5*4
  ReciprocalCap zero;
  zero.add(true, 0, 10, 20);
  zero.add(false, 0, 10, 0);
  assert(zero.value() == 10);

  LayerTable layers;
  std::string itf = "DIELECTRIC ILD { HEIGHT=0 THICKNESS=3 ER=4 }\n";
  for (const auto& [id, design, name] : {std::tuple{7, "MET1", "M1"}, std::tuple{14, "MET2", "M2"},
                                         std::tuple{21, "T4M2", "TM"}, std::tuple{28, "RDL", "RDL"}}) {
    layers.register_design_layer(id, design);
    layers.register_process_layer(id, name);
    layers.register_mapping(design, name);
    itf += "CONDUCTOR " + std::string(name) + " { HEIGHT=" + std::to_string(.05 * id)
           + " THICKNESS=.1 WMIN=.1 SMIN=.1 RPSQ=.1 SIDE_TANGENT=.1 }\n";
  }
  const auto parsed = itf::parse(itf, "mapping.itf");
  assert(parsed);
  auto process = *parsed.technology;
  for (auto& layer : process.conductors) layer.thickness_polynomial.emplace();
  const auto stack = field_solver::FieldStackAdapter::build(process);

  // Distinct coefficients catch a swapped plane even when both contexts are present.
  struct MappingCase
  {
    int32_t master, below, above;
    signoff::ContextId context;
  };
  const std::vector<MappingCase> cases{{7, 0, -1, {0}},        {7, 0, 14, {0, signoff::ContextId::kSubstrate, 1}},
                                       {14, 7, -1, {1, 0}},    {14, 0, 21, {1, signoff::ContextId::kSubstrate, 2}},
                                       {14, 7, 21, {1, 0, 2}}, {21, 14, -1, {2, 1}},
                                       {28, 21, -1, {3, 2}},   {28, 0, -1, {3}}};
  auto library = test::fixtureLibrary(stack);
  for (std::size_t i = 0; i < cases.size(); ++i) {
    auto area = std::ranges::find(library.area_coeffs, cases[i].context, &signoff::ContextAreaCoeff::context);
    assert(area != library.area_coeffs.end());
    area->area_ref_ff_per_um2 = 10. * i;
  }
  auto lib = std::make_shared<const signoff::CapLibrary>(std::move(library));
  CapResponseEvaluator evaluator(lib, process, layers);
  for (int i = 0; i < 4; ++i) assert(evaluator.toProcessLayer(7 * (i + 1)) == i);
  assert(!evaluator.toProcessLayer(1));
  for (std::size_t i = 0; i < cases.size(); ++i) {
    const auto& item = cases[i];
    CapResponseEvaluator::PieceGeometry geometry;
    geometry.master_lid = item.master;
    geometry.below_lid = item.below;
    geometry.above_lid = item.above;
    geometry.master_width_um = .1;
    const auto response = evaluator.evaluatePiece(geometry);
    assert(response);
    test::requireNear(response->base.c_ref, i + 1.);
    test::requireNear(evaluator.evaluateIsolatedVerticalFlux(item.master, item.below, item.above, .1), i + 1.);
  }
  const auto adjacent = evaluator.adjacentFiniteLayers(14, 7, 28);
  assert(adjacent.size() == 1 && adjacent.front().first == 21);
  test::requireNear(evaluator.evaluateCorridorTransmission(28, 7, {{21, .5}, {14, .5}}), .25 * .25 * 1.5);
}

void testTopologyAndShielding()
{
  namespace gtl = boost::polygon;

  // 1. Verify route deduplication and standard-cell pin overlap exclusion (preserving IO ports and pin-only nets).
  LayoutData layout;
  RoutingLayer m1;
  m1.set_layer_idx(1);
  m1.set_layer_name("MET1");
  m1.set_is_prefer_horizontal(true);
  layout.get_routing_layer_map()[1] = m1;
  RoutingLayer m2;
  m2.set_layer_idx(2);
  m2.set_layer_name("MET2");
  m2.set_is_prefer_horizontal(false);
  layout.get_routing_layer_map()[2] = m2;
  RoutingLayer m3;
  m3.set_layer_idx(3);
  m3.set_layer_name("MET3");
  m3.set_is_prefer_horizontal(true);
  layout.get_routing_layer_map()[3] = m3;

  // Net 0: overlapping routes [0,1000] and [400,1400], stdcell pin [0,200], IO port [1200,1400].
  Net net0;
  net0.set_net_name("n_routed");
  Segment seg_placeholder;
  net0.get_segment_list().push_back(seg_placeholder);
  Pin std_pin;
  std_pin.set_pin_name("u0:A");
  LayerShape std_ls;
  std_ls.set_layer_idx(1);
  std_ls.set_shape(GTLRectInt(0, 0, 200, 100));
  std_pin.set_layer_shape_list({std_ls});
  net0.get_pin_list().push_back(std_pin);
  Pin io_port;
  io_port.set_pin_name("io_in");
  LayerShape io_ls;
  io_ls.set_layer_idx(1);
  io_ls.set_shape(GTLRectInt(1200, 0, 1400, 100));
  io_port.set_layer_shape_list({io_ls});
  net0.get_pin_list().push_back(io_port);
  layout.get_net_list().push_back(net0);

  // Net 1: pin-only net (empty segments and vias) must NOT be clipped empty.
  Net net1;
  net1.set_net_name("n_pin_only");
  Pin po_pin;
  po_pin.set_pin_name("u1:Y");
  LayerShape po_ls;
  po_ls.set_layer_idx(1);
  po_ls.set_shape(GTLRectInt(2000, 0, 2300, 100));
  po_pin.set_layer_shape_list({po_ls});
  net1.get_pin_list().push_back(po_pin);
  layout.get_net_list().push_back(net1);

  TopoPool orig;
  orig.reserve(2, 0, 3);
  auto make_wire = [](int32_t net_idx, int32_t lid, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    TopoEdge e(net_idx);
    e.set_layer_idx(lid);
    e.set_shape(GTLRectInt(x0, y0, x1, y1));
    e.set_start_node_idx(0);
    e.set_end_node_idx(1);
    return e;
  };
  orig.add_net({}, {make_wire(0, 1, 0, 0, 1000, 100), make_wire(0, 1, 400, 0, 1400, 100)});
  orig.add_net({}, {make_wire(1, 1, 2000, 0, 2300, 100)});

  PatchTopology pt = buildCapTopology(layout, orig, 1);
  std::int64_t area0 = 0;
  for (const auto& e : pt.topology.get_net_edge_list(0)) {
    const auto& r = e.get_shape();
    area0 += static_cast<std::int64_t>(gtl::xh(r) - gtl::xl(r)) * (gtl::yh(r) - gtl::yl(r));
  }
  // Union [0,1400] minus stdcell pin [0,200] leaves [200,1400] (IO port [1200,1400] preserved).
  assert(area0 == 1200LL * 100LL);
  std::int64_t area1 = 0;
  for (const auto& e : pt.topology.get_net_edge_list(1)) {
    const auto& r = e.get_shape();
    area1 += static_cast<std::int64_t>(gtl::xh(r) - gtl::xl(r)) * (gtl::yh(r) - gtl::yl(r));
  }
  assert(area1 == 300LL * 100LL);

  // 2. Verify span >= 2 direct vertical overlap (gap == 0, abs_offset_um == 0) and aligned corridor coverage.
  TopoPool xpool;
  xpool.reserve(3, 0, 3);
  xpool.add_net({}, {make_wire(0, 1, 0, 100, 2000, 200)});   // M1 horizontal
  xpool.add_net({}, {make_wire(1, 3, 0, 100, 2000, 200)});   // M3 horizontal directly aligned above M1
  xpool.add_net({}, {make_wire(2, 2, 500, 0, 1000, 1000)});  // M2 vertical crossing 25% of span
  MultiNeighborCache cache(xpool);
  cache.setLayerOrder({1, 2, 3});

  const TopoEdge& m1_edge = xpool.get_net_edge_list(0)[0];
  const TopoEdge& m3_edge = xpool.get_net_edge_list(1)[0];
  const auto partners = cache.crossLayerPartners(m1_edge, 0, 2000, 0.001, 2, 4, 1.5);
  assert(partners.size() == 1);
  assert(partners[0].edge == &m3_edge);
  assert(partners[0].span == 2);
  assert(std::abs(partners[0].gap_um) < 1e-9);
  assert(std::abs(partners[0].abs_offset_um) < 1e-9);

  const double cov = cache.corridorCoverage(m1_edge, m3_edge, 0, 2000, 0.001, +1);
  assert(std::abs(cov - 0.25) < 1e-6);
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
  if (scenario == "all" || scenario == "end_to_end") {
    testSignoffEndToEnd();
  }
  for (const auto* name : {"legacy_text", "legacy_text_scaled", "mixed_corners", "legacy_missing_layer", "reject_spef_file", "reject_text"}) {
    if (scenario == "all" || scenario == name) testCaptabCompatibility(name);
  }
  if (scenario == "all" || scenario == "cross_layer_debit") testCrossLayerGroundDebit();
  if (scenario == "all" || scenario == "topology_and_shielding") {
    testReciprocityAndLayerMapping();
    testTopologyAndShielding();
  }
  return EXIT_SUCCESS;
}
