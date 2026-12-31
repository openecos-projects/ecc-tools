// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <any>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "DRCInterface.hpp"
#include "DataManager.hpp"
#include "RuleValidator.hpp"
#include "Utility.hpp"
#include "idm.h"
#include "json.hpp"

namespace {

int g_failures = 0;

void check(bool condition, const std::string& label, const std::string& detail = "")
{
  if (condition) {
    std::cout << "[PASS] " << label << "\n";
  } else {
    ++g_failures;
    std::cerr << "[FAIL] " << label;
    if (!detail.empty()) {
      std::cerr << " (" << detail << ")";
    }
    std::cerr << "\n";
  }
}

void writeTextFile(const std::filesystem::path& path, const std::string& content)
{
  std::ofstream out(path);
  if (!out.is_open()) {
    throw std::runtime_error("Failed to write " + path.string());
  }
  out << content;
}

const char* kHonestyLef = R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  MINWIDTH 0.1 ;
  SPACING 0.1 ;
END M1

LAYER V1
  TYPE CUT ;
  SPACING 0.11 ;
END V1

LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  MINWIDTH 0.1 ;
  SPACING 0.1 ;
END M2

VIA VIA1_STD DEFAULT
  LAYER M1 ;
    RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ;
    RECT -0.05 -0.05 0.05 0.05 ;
  LAYER M2 ;
    RECT -0.05 -0.05 0.05 0.05 ;
END VIA1_STD

SITE CORE
  CLASS CORE ;
  SIZE 0.2 BY 2.0 ;
END CORE

MACRO STD_BUF
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 0.8 BY 2.0 ;
  SYMMETRY X Y ;
  SITE CORE ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
        RECT 0.1 0.2 0.3 0.4 ;
    END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
        RECT 0.5 0.2 0.7 0.4 ;
    END
  END Y
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
        RECT 0.0 1.8 0.8 2.0 ;
    END
  END VDD
END STD_BUF

MACRO BLK_ABUT
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 10.0 BY 8.0 ;
  SYMMETRY X Y R90 ;
  PIN PA
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ;
        RECT 2.0 0.0 2.41 0.2 ;
    END
  END PA
  PIN PB
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ;
        RECT 6.0 0.0 6.41 0.2 ;
    END
  END PB
  PIN P_SIDE
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ;
        RECT 9.6 3.0 10.0 3.2 ;
    END
  END P_SIDE
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M2 ;
        RECT 8.0 0.0 8.5 8.0 ;
    END
  END VDD
  OBS
    LAYER M2 SPACING 0.125 ;
      RECT 0.0 0.0 2.0 8.0 ;
      RECT 2.0 0.2 2.41 8.0 ;
      RECT 2.41 0.0 6.0 8.0 ;
      RECT 6.0 0.2 6.41 8.0 ;
      RECT 6.41 0.0 8.0 8.0 ;
      RECT 8.5 0.0 9.6 8.0 ;
      RECT 9.6 0.0 10.0 2.98 ;
      RECT 9.6 3.22 10.0 8.0 ;
    LAYER V1 SPACING 0.110 ;
      RECT 0.0 0.0 10.0 8.0 ;
  END
END BLK_ABUT

MACRO BLK_GAP
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 6.0 BY 4.0 ;
  SYMMETRY X Y R90 ;
  PIN PGAP
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ;
        RECT 2.04 0.0 2.46 0.2 ;
    END
  END PGAP
  OBS
    LAYER M2 SPACING 0.125 ;
      RECT 0.0 0.0 2.0 4.0 ;
      RECT 2.0 0.24 2.5 4.0 ;
      RECT 2.5 0.0 6.0 4.0 ;
  END
END BLK_GAP

END LIBRARY
)";

const char* kHonestyDef = R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN drc_honesty_case ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 30000 ) ;
TRACKS X 100 DO 200 STEP 200 LAYER M1 ;
TRACKS Y 100 DO 150 STEP 200 LAYER M1 ;
TRACKS X 100 DO 200 STEP 200 LAYER M2 ;
TRACKS Y 100 DO 150 STEP 200 LAYER M2 ;

COMPONENTS 4 ;
  - u_m1 BLK_ABUT + FIXED ( 5000 10000 ) N ;
  - u_m2 BLK_GAP + FIXED ( 22000 10000 ) N ;
  - u_b1 STD_BUF + PLACED ( 2000 2000 ) N ;
  - u_b2 STD_BUF + PLACED ( 4000 2000 ) N ;
END COMPONENTS

SPECIALNETS 1 ;
  - VDD ( * VDD )
    + USE POWER ;
END SPECIALNETS

NETS 4 ;
  - net_a ( u_m1 PA ) ( u_m2 PGAP ) ( u_b1 A ) ;
  - net_b ( u_m1 PB ) ( u_b2 A ) ;
  - net_c ( u_m1 P_SIDE ) ( u_b1 Y ) ;
  - net_d ( u_b2 Y ) ;
END NETS

END DESIGN
)";

size_t countType(const std::vector<ids::Violation>& list, const std::string& type)
{
  size_t count = 0;
  for (const auto& v : list) {
    if (v.violation_type == type) {
      ++count;
    }
  }
  return count;
}

bool hasViolation(const std::vector<ids::Violation>& list, const std::string& type, const std::set<int32_t>& nets)
{
  for (const auto& v : list) {
    if (v.violation_type == type && v.violation_net_set == nets) {
      return true;
    }
  }
  return false;
}

ids::Shape makeCut(int32_t net_idx, int32_t lx, int32_t ly, int32_t ux, int32_t uy, int32_t layer_idx = 0)
{
  return {net_idx, lx, ly, ux, uy, layer_idx, false, ids::Shape::SourceType::kRegularWire, 0, false};
}

ids::Shape makeMetal(int32_t net_idx, int32_t lx, int32_t ly, int32_t ux, int32_t uy, int32_t layer_idx = 1)
{
  return {net_idx, lx, ly, ux, uy, layer_idx, true, ids::Shape::SourceType::kRegularWire, 0, false};
}

void runCutShortAndMacroTests(const std::filesystem::path& workdir)
{
  const auto lef_path = workdir / "honesty.lef";
  const auto def_path = workdir / "honesty.def";
  writeTextFile(lef_path, kHonestyLef);
  writeTextFile(def_path, kHonestyDef);

  dmInst->readLef({lef_path.string()}, true);
  dmInst->readDef(def_path.string());

  auto* design = dmInst->get_idb_def_service()->get_design();
  const int32_t regular_net_num = static_cast<int32_t>(design->get_net_list()->get_net_list().size());
  auto get_net_id = [&](const std::string& name) -> int32_t {
    auto* net = design->get_net_list()->find_net(name);
    if (!net) {
      throw std::runtime_error("Missing net " + name);
    }
    return static_cast<int32_t>(net->get_id());
  };
  const int32_t net_a = get_net_id("net_a");
  const int32_t net_b = get_net_id("net_b");
  const int32_t net_c = get_net_id("net_c");
  const int32_t net_d = get_net_id("net_d");
  const int32_t net_vdd = regular_net_num;

  std::map<std::string, std::any> cfg = {
      {"-temp_directory_path", (workdir / "drc_inc").string()},
      {"-thread_number", 1},
  };
  DRCI.initDRC(cfg, true);

  // =========================================================================
  // DRC-01: CutShort positive & negative control oracles
  // =========================================================================
  {
    // 1. Signal-to-PG pin via short (net_pg = regular_net_num > net_a)
    std::vector<ids::Shape> env = {makeCut(net_vdd, 1000, 1000, 1100, 1100, 0)};
    env[0].source_type = ids::Shape::SourceType::kInstancePin;
    std::vector<ids::Shape> res = {makeCut(net_a, 1000, 1000, 1100, 1100, 0)};
    const auto v = DRCI.getViolationList(env, res, {"cut_short"}, {});
    check(hasViolation(v, "cut_short", {net_a, net_vdd}), "DRC-01 signal-to-PG pin via short caught",
          "got " + std::to_string(countType(v, "cut_short")));
  }
  {
    // 2a. Signal-to-Signal pin via short with env_net > sig_net
    const int32_t lo = std::min(net_a, net_b);
    const int32_t hi = std::max(net_a, net_b);
    std::vector<ids::Shape> env = {makeCut(hi, 1000, 1000, 1100, 1100, 0)};
    env[0].source_type = ids::Shape::SourceType::kInstancePin;
    std::vector<ids::Shape> res = {makeCut(lo, 1020, 1020, 1120, 1120, 0)};
    const auto v = DRCI.getViolationList(env, res, {"cut_short"}, {});
    check(hasViolation(v, "cut_short", {lo, hi}), "DRC-01 signal-to-signal pin via short (env_net > sig_net) caught",
          "got " + std::to_string(countType(v, "cut_short")));
  }
  {
    // 2b. Signal-to-Signal pin via short with env_net < sig_net
    const int32_t lo = std::min(net_a, net_b);
    const int32_t hi = std::max(net_a, net_b);
    std::vector<ids::Shape> env = {makeCut(lo, 1000, 1000, 1100, 1100, 0)};
    env[0].source_type = ids::Shape::SourceType::kInstancePin;
    std::vector<ids::Shape> res = {makeCut(hi, 1020, 1020, 1120, 1120, 0)};
    const auto v = DRCI.getViolationList(env, res, {"cut_short"}, {});
    check(hasViolation(v, "cut_short", {lo, hi}), "DRC-01 signal-to-signal pin via short (env_net < sig_net) caught",
          "got " + std::to_string(countType(v, "cut_short")));
  }
  {
    // 2c. Signal-to-OBS (-1) cut short
    std::vector<ids::Shape> env = {makeCut(-1, 1000, 1000, 1100, 1100, 0)};
    env[0].source_type = ids::Shape::SourceType::kInstanceObs;
    std::vector<ids::Shape> res = {makeCut(net_a, 1020, 1020, 1120, 1120, 0)};
    const auto v = DRCI.getViolationList(env, res, {"cut_short"}, {});
    check(hasViolation(v, "cut_short", {-1, net_a}), "DRC-01 signal-to-OBS cut short caught",
          "got " + std::to_string(countType(v, "cut_short")));
  }
  {
    // 2d. Result-vs-Result symmetric cut short reported exactly once
    std::vector<ids::Shape> res = {
        makeCut(net_a, 1000, 1000, 1100, 1100, 0),
        makeCut(net_b, 1040, 1000, 1140, 1100, 0),
    };
    const auto v = DRCI.getViolationList({}, res, {"cut_short"}, {});
    check(countType(v, "cut_short") == 1 && hasViolation(v, "cut_short", {net_a, net_b}),
          "DRC-01 result-vs-result cut short deduplicated to 1", "got " + std::to_string(countType(v, "cut_short")));
  }
  {
    // 3a. Legal same-net offset overlapping pin via -> CLEAN
    std::vector<ids::Shape> env = {makeCut(net_a, 1000, 1000, 1100, 1100, 0)};
    env[0].source_type = ids::Shape::SourceType::kInstancePin;
    std::vector<ids::Shape> res = {makeCut(net_a, 1040, 1000, 1140, 1100, 0)};
    const auto v = DRCI.getViolationList(env, res, {"cut_short"}, {});
    check(countType(v, "cut_short") == 0, "DRC-01 same-net offset pin via overlap clean (0 FP)",
          "got " + std::to_string(countType(v, "cut_short")));
  }
  {
    // 3b. Legal same-net offset overlapping result vias -> CLEAN
    std::vector<ids::Shape> res = {
        makeCut(net_a, 1000, 1000, 1100, 1100, 0),
        makeCut(net_a, 1040, 1000, 1140, 1100, 0),
    };
    const auto v = DRCI.getViolationList({}, res, {"cut_short"}, {});
    check(countType(v, "cut_short") == 0, "DRC-01 same-net offset result vias clean (0 FP)",
          "got " + std::to_string(countType(v, "cut_short")));
  }

  // =========================================================================
  // DRC-04: MacroObsSpacing positive & negative control oracles
  // u_m1 (BLK_ABUT) at (5000, 10000):
  //   PA (net_a):     [7000, 7410] x [10000, 10200]
  //   PB (net_b):     [11000, 11410] x [10000, 10200]
  //   P_SIDE (net_c): [14600, 15000] x [13000, 13200] (OBS at y=[10000,12980] & [13220,18000])
  //   VDD (net_vdd):  [13000, 13500] x [10000, 18000]
  //   OBS M2 spacing=125 abuts PA/PB/VDD and leaves 20 DBU top/bottom gap around P_SIDE
  // u_m2 (BLK_GAP) at (22000, 10000):
  //   PGAP (net_a):   [24040, 24460] x [10000, 10200] (40 DBU gap to OBS at x=24000, 24500, y=10240)
  // =========================================================================
  {
    // 4a. Wire touching OWN pin PA AND extending north into macro OBS body -> CAUGHT
    std::vector<ids::Shape> res = {makeMetal(net_a, 7050, 9000, 7150, 12000, 1)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    check(hasViolation(v, "macro_obs_spacing", {net_a}), "DRC-04 own-pin wire penetrating OBS caught",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // 4b. Wire touching OWN pin PA AND violating OBS spacing elsewhere along same maximal wire -> CAUGHT
    // Horizontal wire [7050, 9500] x [9920, 10020] overlaps PA at [7050,7410]x[10000,10020] and runs 0..80 DBU from OBS [7410,11000]
    std::vector<ids::Shape> res = {makeMetal(net_a, 7050, 9920, 9500, 10020, 1)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    check(hasViolation(v, "macro_obs_spacing", {net_a}), "DRC-04 own-pin maximal wire violating OBS elsewhere caught",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // 4c. Wire on own net squeezed inside 40 DBU cutout gap closer to OBS than PGAP (10 DBU < 40 DBU) -> CAUGHT
    std::vector<ids::Shape> res = {makeMetal(net_a, 24010, 10000, 24040, 10200, 1)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    check(hasViolation(v, "macro_obs_spacing", {net_a}), "DRC-04 wire squeezed closer to OBS than pin caught",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // 5a. Foreign-net wire (net_d) touching PA (net_a) AND violating OBS spacing -> CAUGHT
    std::vector<ids::Shape> res = {makeMetal(net_d, 7050, 9000, 7150, 10150, 1)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    check(hasViolation(v, "macro_obs_spacing", {net_d}), "DRC-04 foreign-net wire touching PA caught",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // 5b. Foreign-net wire (net_b) crossing PA (net_a) and macro OBS -> CAUGHT
    std::vector<ids::Shape> res = {makeMetal(net_b, 7050, 9000, 7150, 13000, 1)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    check(hasViolation(v, "macro_obs_spacing", {net_b}), "DRC-04 foreign-net wire crossing PA into OBS caught",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // 6a. Legal straight escape from PA (net_a) through abutting OBS cutout (50 DBU from left OBS wall) -> CLEAN
    std::vector<ids::Shape> res = {makeMetal(net_a, 7050, 8000, 7150, 10120, 1)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    check(countType(v, "macro_obs_spacing") == 0, "DRC-04 legal straight escape through abutting cutout clean (0 FP)",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // 6b. Legal straight escape from PGAP (net_a) through 40 DBU cutout gap (80 DBU from left OBS wall) -> CLEAN
    std::vector<ids::Shape> res = {makeMetal(net_a, 24080, 8000, 24180, 10120, 1)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    check(countType(v, "macro_obs_spacing") == 0, "DRC-04 legal straight escape through narrow cutout gap clean (0 FP)",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // 6c. Legal orthogonal pin-escape jog abutting P_SIDE (net_c) along shared edge x=15000 (60 DBU < 125 from OBS) -> CLEAN
    std::vector<ids::Shape> res = {makeMetal(net_c, 15000, 13040, 16500, 13160, 1)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    check(countType(v, "macro_obs_spacing") == 0, "DRC-04 legal orthogonal abutting pin-escape jog clean (0 FP)",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // 6d. Legal same-net PG shape inside VDD pin surrounded by abutting OBS -> CLEAN
    std::vector<ids::Shape> res = {makeMetal(net_vdd, 13050, 10000, 13450, 18000, 1)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    check(countType(v, "macro_obs_spacing") == 0, "DRC-04 legal PG shape inside macro VDD pin clean (0 FP)",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // 7a. Cut-layer MacroObsSpacing emits is_routing == false (not hardcoded true)
    // V1 cut at [7050, 7150] x [9920, 10020] is inside/within 110 DBU of u_m1 V1 OBS [5000, 15000] x [10000, 18000]
    std::vector<ids::Shape> res = {makeCut(net_a, 7050, 9920, 7150, 10020, 0)};
    const auto v = DRCI.getViolationList({}, res, {"metal_short"}, {}, nullptr, true);
    size_t macro_cnt = countType(v, "macro_obs_spacing");
    bool cut_ok = (macro_cnt > 0);
    for (const auto& viol : v) {
      if (viol.violation_type == "macro_obs_spacing" && (viol.is_routing || viol.layer_idx != 0)) {
        cut_ok = false;
      }
    }
    check(cut_ok, "DRC-04 cut-layer MacroObsSpacing preserves is_routing=false and cut layer_idx=0",
          macro_cnt == 0 ? "0 macro_obs_spacing violations"
                         : ("is_routing=" + std::to_string(v[0].is_routing) + " layer=" + std::to_string(v[0].layer_idx)));

    // 7b. Verify outputViolationJson handles cut-layer MacroObsSpacing cleanly
    if (cut_ok) {
      std::map<std::string, std::vector<ids::Violation>> vmap;
      for (const auto& viol : v) {
        if (viol.violation_type == "macro_obs_spacing") {
          vmap["macro_obs_spacing"].push_back(viol);
        }
      }
      DRCI.outputViolationJson(vmap);
      std::ifstream in(workdir / "drc_inc" / "violation_map.json");
      const auto j = nlohmann::json::parse(in);
      check(!j.empty() && j[0].at("is_routing") == false && j[0].at("original_layer") == "V1",
            "DRC-04 violation_map.json records is_routing=false and original_layer=V1");
    } else {
      check(false, "DRC-04 violation_map.json records is_routing=false and original_layer=V1", "skipped due to 7a failure");
    }
  }

  DRCI.destroyDRC();
}

void runLayerRemappingTest(const std::filesystem::path& workdir)
{
  // Test 7c: Non-0-based layer IDs remapped in DataManager::transLayerList() via inputDatabase()
  idrc::Database db;
  db.set_design_name("remap_test");
  db.set_micron_dbu(1000);
  db.set_manufacture_grid(5);
  db.get_die().set_ll(0, 0);
  db.get_die().set_ur(10000, 10000);

  idrc::RoutingLayer m1;
  m1.set_layer_idx(10);
  m1.set_layer_order(1);
  m1.set_layer_name("M1");
  m1.set_prefer_direction(idrc::Direction::kHorizontal);
  m1.set_pitch(200);
  db.get_routing_layer_list().push_back(m1);

  idrc::RoutingLayer m2;
  m2.set_layer_idx(12);
  m2.set_layer_order(3);
  m2.set_layer_name("M2");
  m2.set_prefer_direction(idrc::Direction::kVertical);
  m2.set_pitch(200);
  db.get_routing_layer_list().push_back(m2);

  idrc::CutLayer v1;
  v1.set_layer_idx(20);
  v1.set_layer_order(2);
  v1.set_layer_name("V1");
  db.get_cut_layer_list().push_back(v1);

  idrc::MacroObs macro_obs;
  idrc::MacroObsLayer obs_cut;
  obs_cut.layer_idx = 20;  // non-0-based cut layer ID -> must remap to 0
  obs_cut.is_routing = false;
  obs_cut.min_spacing = 120;
  obs_cut.bounding_box = idrc::PlanarRect(1000, 1000, 3000, 3000);
  obs_cut.obs_rect_list.emplace_back(1000, 1000, 3000, 3000);
  macro_obs.obs_layer_list.push_back(obs_cut);
  db.get_macro_obs_list().push_back(macro_obs);

  idrc::Logger::initInst();
  DRCLOG.setQuiet(true);
  idrc::DataManager::initInst();
  std::map<std::string, std::any> cfg = {
      {"-temp_directory_path", (workdir / "drc_remap").string()},
      {"-thread_number", 1},
  };
  DRCDM.inputDatabase(cfg, std::move(db));

  const auto& remapped_obs = DRCDM.getDatabase().get_macro_obs_list();
  const int32_t mapped_layer_idx = remapped_obs[0].obs_layer_list[0].layer_idx;
  const auto& indexes = DRCDM.getMacroObsLayerIndexes();
  check(mapped_layer_idx == 0 && indexes.contains({false, 0}),
        "DRC-04 DataManager::transLayerList remaps non-0-based macro_obs_layer.layer_idx and rebuilds R-tree",
        "mapped_layer_idx=" + std::to_string(mapped_layer_idx) + " has_index=" + std::to_string(indexes.contains({false, 0})));

  idrc::DataManager::destroyInst();
  idrc::Logger::destroyInst();
}

void runEndToEndRunDRCTest(const std::filesystem::path& workdir)
{
  const char* kE2ELef = R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  MINWIDTH 0.1 ;
  SPACING 0.1 ;
END M1

LAYER V1
  TYPE CUT ;
  SPACING 0.11 ;
END V1

LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  MINWIDTH 0.1 ;
  SPACING 0.1 ;
END M2

VIA VIA1_STD DEFAULT
  LAYER M1 ;
    RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ;
    RECT -0.05 -0.05 0.05 0.05 ;
  LAYER M2 ;
    RECT -0.05 -0.05 0.05 0.05 ;
END VIA1_STD

SITE CORE
  CLASS CORE ;
  SIZE 0.2 BY 2.0 ;
END CORE

MACRO STD_PIN_VIA
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 2.0 BY 2.0 ;
  SYMMETRY X Y ;
  SITE CORE ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
        RECT 0.1 0.2 0.3 0.4 ;
      LAYER V1 ;
        RECT 0.15 0.25 0.25 0.35 ;
    END
  END A
  PIN B
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
        RECT 0.8 0.2 1.0 0.4 ;
      LAYER V1 ;
        RECT 0.85 0.25 0.95 0.35 ;
    END
  END B
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
        RECT 0.0 1.6 2.0 2.0 ;
      LAYER V1 ;
        RECT 1.50 1.70 1.60 1.80 ;
    END
  END VDD
END STD_PIN_VIA

MACRO BLK_E2E
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 10.0 BY 8.0 ;
  SYMMETRY X Y R90 ;
  PIN PA
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ;
        RECT 2.0 0.0 2.41 0.2 ;
    END
  END PA
  PIN PB
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ;
        RECT 6.0 0.0 6.41 0.2 ;
    END
  END PB
  OBS
    LAYER M2 SPACING 0.125 ;
      RECT 0.0 0.0 2.0 8.0 ;
      RECT 2.0 0.2 2.41 8.0 ;
      RECT 2.41 0.0 6.0 8.0 ;
      RECT 6.0 0.2 6.41 8.0 ;
      RECT 6.41 0.0 10.0 8.0 ;
  END
END BLK_E2E

END LIBRARY
)";

  const char* kE2EDef = R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN drc_honesty_e2e ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 30000 25000 ) ;
TRACKS X 100 DO 150 STEP 200 LAYER M1 ;
TRACKS Y 100 DO 125 STEP 200 LAYER M1 ;
TRACKS X 100 DO 150 STEP 200 LAYER M2 ;
TRACKS Y 100 DO 125 STEP 200 LAYER M2 ;

COMPONENTS 3 ;
  - u_m1 BLK_E2E + FIXED ( 5000 10000 ) N ;
  - u_c1 STD_PIN_VIA + PLACED ( 2000 2000 ) N ;
  - u_c2 STD_PIN_VIA + PLACED ( 10000 2000 ) N ;
END COMPONENTS

SPECIALNETS 1 ;
  - VDD ( * VDD )
    + USE POWER ;
END SPECIALNETS

NETS 2 ;
  - net_a ( u_m1 PA ) ( u_c1 A ) ( u_c2 A )
    + ROUTED M2 ( 7100 8000 ) ( * 12000 )
      NEW M1 ( 3550 3750 ) VIA1_STD
      NEW M1 ( 2220 2300 ) VIA1_STD
      NEW M1 ( 2900 2300 ) VIA1_STD ;
  - net_b ( u_m1 PB ) ( u_c1 B ) ( u_c2 B )
    + ROUTED M2 ( 11100 8000 ) ( * 10120 ) ;
END NETS

END DESIGN
)";

  // In kE2EDef:
  // - u_c1 at (2000, 2000):
  //     A   V1 cut pin = [2150, 2250] x [2250, 2350] (net_a)
  //     B   V1 cut pin = [2850, 2950] x [2250, 2350] (net_b > net_a)
  //     VDD V1 cut pin = [3500, 3600] x [3700, 3800] (VDD, net_idx = regular_net_num > net_a)
  // - net_a places:
  //     (1) VIA1_STD at (3550, 3750) -> cut [3500,3600]x[3700,3800] shorts VDD pin V1 (DRC-01 signal-to-PG!)
  //     (2) VIA1_STD at (2220, 2300) -> cut [2170,2270]x[2250,2350] offset-overlaps own pin A V1 (DRC-01 same-net, CLEAN!)
  //     (3) VIA1_STD at (2900, 2300) -> cut [2850,2950]x[2250,2350] shorts net_b pin B V1 (DRC-01 env_net > sig_net!)
  //     (4) M2 wire (7100 8000) -> (7100 12000) overlaps own pin PA [7000,7410]x[10000,10200] AND penetrates OBS M2 (DRC-04!)
  // - net_b places:
  //     (5) M2 wire (11100 8000) -> (11100 10120) legal straight escape from PB [11000,11410]x[10000,10200] (0 MacroObsSpacing FP!)
  const auto e2e_dir = workdir / "e2e";
  std::filesystem::create_directories(e2e_dir);
  const auto lef_path = e2e_dir / "e2e.lef";
  const auto def_path = e2e_dir / "e2e.def";
  writeTextFile(lef_path, kE2ELef);
  writeTextFile(def_path, kE2EDef);

  dmInst->readLef({lef_path.string()}, true);
  dmInst->readDef(def_path.string());

  const auto out_dir = e2e_dir / "drc_out";
  std::map<std::string, std::any> cfg = {
      {"-temp_directory_path", out_dir.string()},
      {"-thread_number", 1},
  };
  DRCI.initDRC(cfg, true);
  DRCI.runDRC();
  DRCI.destroyDRC();

  std::ifstream in(out_dir / "violation_map.json");
  const auto viols = nlohmann::json::parse(in);
  bool found_pg_cut_short = false;
  bool found_sig_cut_short = false;
  bool found_same_net_cut_short = false;
  bool found_net_a_macro_obs = false;
  bool found_net_b_macro_obs = false;
  for (const auto& v : viols) {
    const std::string type = v.at("type");
    std::set<std::string> nets;
    for (const auto& n : v.at("net")) {
      nets.insert(n.get<std::string>());
    }
    if (type == "cut_short") {
      if (nets == std::set<std::string>{"net_a", "VDD"}) {
        found_pg_cut_short = true;
      } else if (nets == std::set<std::string>{"net_a", "net_b"}) {
        found_sig_cut_short = true;
      } else if (nets == std::set<std::string>{"net_a"}) {
        found_same_net_cut_short = true;
      }
    } else if (type == "macro_obs_spacing") {
      if (nets == std::set<std::string>{"net_a"}) {
        found_net_a_macro_obs = true;
      } else if (nets == std::set<std::string>{"net_b"}) {
        found_net_b_macro_obs = true;
      }
    }
  }
  check(found_pg_cut_short, "E2E runDRC catches signal-to-PG pin via CutShort (net_a vs VDD)");
  check(found_sig_cut_short, "E2E runDRC catches signal-to-signal pin via CutShort (net_a vs net_b, env > sig)");
  check(!found_same_net_cut_short, "E2E runDRC has 0 FP on same-net offset pin via overlap");
  check(found_net_a_macro_obs, "E2E runDRC catches MacroObsSpacing on net_a penetrating OBS past own pin PA");
  check(!found_net_b_macro_obs, "E2E runDRC has 0 MacroObsSpacing FP on net_b legal straight pin escape");
}

void runCallerNamespaceTests(const std::filesystem::path& workdir)
{
  // Reproduces iRT / API-mode net_idx namespace mismatch where caller net_idx != idb_net->get_id().
  const auto ns_dir = workdir / "caller_ns";
  std::filesystem::create_directories(ns_dir);
  const auto lef_path = ns_dir / "honesty.lef";
  const auto def_path = ns_dir / "honesty.def";
  writeTextFile(lef_path, kHonestyLef);
  writeTextFile(def_path, kHonestyDef);

  dmInst->readLef({lef_path.string()}, true);
  dmInst->readDef(def_path.string());

  auto* design = dmInst->get_idb_def_service()->get_design();
  auto get_net_id = [&](const std::string& name) -> int32_t {
    auto* net = design->get_net_list()->find_net(name);
    if (!net) {
      throw std::runtime_error("Missing net " + name);
    }
    return static_cast<int32_t>(net->get_id());
  };
  const int32_t idb_net_a = get_net_id("net_a");
  const int32_t idb_net_c = get_net_id("net_c");
  // Re-indexed caller net IDs disjoint from iDB net IDs (and deliberately colliding foreign_net == idb_net_a).
  const int32_t caller_net_a = idb_net_a + 100;
  const int32_t caller_net_c = idb_net_c + 100;
  const int32_t caller_foreign_colliding = idb_net_a;  // equals PA's iDB net_id, but owns PB (not PA) in caller namespace!
  const int32_t caller_pg = 500;

  std::map<std::string, std::any> cfg = {
      {"-temp_directory_path", (ns_dir / "drc_ns").string()},
      {"-thread_number", 1},
  };
  DRCI.initDRC(cfg, true);

  // Caller supplies macro pins in caller namespace (matching RTInterface::flattenDRCEnvironment, default SourceType).
  // u_m1 (BLK_ABUT) at (5000, 10000):
  //   PA:     [7000, 7410] x [10000, 10200] -> owned by caller_net_a
  //   PB:     [11000, 11410] x [10000, 10200] -> owned by caller_foreign_colliding
  //   P_SIDE: [14600, 15000] x [13000, 13200] -> owned by caller_net_c
  const std::vector<ids::Shape> caller_env = {
      makeMetal(caller_net_a, 7000, 10000, 7410, 10200, 1),
      makeMetal(caller_foreign_colliding, 11000, 10000, 11410, 10200, 1),
      makeMetal(caller_net_c, 14600, 13000, 15000, 13200, 1),
  };

  {
    // NS-1: Re-indexed legal straight escape from PA -> MUST BE CLEAN (0 FP)
    const std::vector<ids::Shape> res = {makeMetal(caller_net_a, 7050, 8000, 7150, 10120, 1)};
    const auto v = DRCI.getViolationList(caller_env, res, {"metal_short"}, {}, nullptr, true);
    check(countType(v, "macro_obs_spacing") == 0, "DRC-04 caller-ns legal straight escape clean (0 FP)",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // NS-2: Re-indexed legal orthogonal abutting pin-escape jog from P_SIDE -> MUST BE CLEAN (0 FP)
    const std::vector<ids::Shape> res = {makeMetal(caller_net_c, 15000, 13040, 16500, 13160, 1)};
    const auto v = DRCI.getViolationList(caller_env, res, {"metal_short"}, {}, nullptr, true);
    check(countType(v, "macro_obs_spacing") == 0, "DRC-04 caller-ns legal orthogonal abutting jog clean (0 FP)",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // NS-3: Re-indexed own-pin wire penetrating macro OBS -> MUST BE CAUGHT
    const std::vector<ids::Shape> res = {makeMetal(caller_net_a, 7050, 9000, 7150, 12000, 1)};
    const auto v = DRCI.getViolationList(caller_env, res, {"metal_short"}, {}, nullptr, true);
    check(hasViolation(v, "macro_obs_spacing", {caller_net_a}), "DRC-04 caller-ns own-pin OBS penetration caught",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // NS-4: Re-indexed own-pin maximal wire violating OBS elsewhere -> MUST BE CAUGHT
    const std::vector<ids::Shape> res = {makeMetal(caller_net_a, 7050, 9920, 9500, 10020, 1)};
    const auto v = DRCI.getViolationList(caller_env, res, {"metal_short"}, {}, nullptr, true);
    check(hasViolation(v, "macro_obs_spacing", {caller_net_a}), "DRC-04 caller-ns own-pin maximal wire OBS spacing caught",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // NS-5: Foreign wire whose caller_net_idx collides with PA's iDB net_id touching PA -> MUST BE CAUGHT (0 FN)
    const std::vector<ids::Shape> res = {makeMetal(caller_foreign_colliding, 7050, 8000, 7150, 10120, 1)};
    const auto v = DRCI.getViolationList(caller_env, res, {"metal_short"}, {}, nullptr, true);
    check(hasViolation(v, "macro_obs_spacing", {caller_foreign_colliding}),
          "DRC-04 caller-ns foreign wire colliding with PA iDB net_id caught (no iDB fallback leak)",
          "got " + std::to_string(countType(v, "macro_obs_spacing")));
  }
  {
    // NS-6: Cached shared_env_shapes path (2nd call hits env cache so drc_env_shape_list is empty) -> still 0 FP & 0 FN!
    ids::RVClusterCache cluster_cache;
    ids::VerificationOptions opts;
    opts.env_cache_key = 42;
    opts.cluster_cache = &cluster_cache;
    opts.max_threads = 1;
    const std::vector<ids::Shape> legal_res = {makeMetal(caller_net_a, 7050, 8000, 7150, 10120, 1)};
    const auto v1 = DRCI.getViolationList(caller_env, legal_res, {"metal_short"}, {}, &opts, true);
    // Second call with empty ids_env_shape_list (simulating shared_env_shapes cache hit)
    const auto v2 = DRCI.getViolationList({}, legal_res, {"metal_short"}, {}, &opts, true);
    const std::vector<ids::Shape> bad_res = {makeMetal(caller_foreign_colliding, 7050, 8000, 7150, 10120, 1)};
    const auto v3 = DRCI.getViolationList({}, bad_res, {"metal_short"}, {}, &opts, true);
    check(countType(v1, "macro_obs_spacing") == 0 && countType(v2, "macro_obs_spacing") == 0
              && hasViolation(v3, "macro_obs_spacing", {caller_foreign_colliding}),
          "DRC-04 caller-ns shared_env_shapes cache path preserves 0 FP and 0 FN",
          "v1=" + std::to_string(countType(v1, "macro_obs_spacing")) + " v2=" + std::to_string(countType(v2, "macro_obs_spacing"))
              + " v3=" + std::to_string(countType(v3, "macro_obs_spacing")));
  }
  {
    // NS-7: DRC-01 CutShort under arbitrary re-indexed caller net IDs -> 0 FN & 0 FP
    std::vector<ids::Shape> cut_env = {
        makeCut(caller_pg, 1000, 1000, 1100, 1100, 0),
        makeCut(caller_net_a, 2000, 1000, 2100, 1100, 0),
    };
    std::vector<ids::Shape> cut_res = {
        makeCut(caller_net_a, 1000, 1000, 1100, 1100, 0),  // shorts caller_pg (> caller_net_a)
        makeCut(caller_net_a, 2040, 1000, 2140, 1100, 0),  // offset same-net overlap (clean)
    };
    const auto v = DRCI.getViolationList(cut_env, cut_res, {"cut_short"}, {});
    check(countType(v, "cut_short") == 1 && hasViolation(v, "cut_short", {caller_net_a, caller_pg}),
          "DRC-01 caller-ns cut_short catches env short and exempts offset same-net overlap",
          "got " + std::to_string(countType(v, "cut_short")));
  }

  DRCI.destroyDRC();
}

}  // namespace

int main()
{
  const auto workdir = std::filesystem::temp_directory_path() / ("idrc-honesty-" + std::to_string(getpid()));
  std::filesystem::create_directories(workdir);
  try {
    runCutShortAndMacroTests(workdir);
    runLayerRemappingTest(workdir);
    runEndToEndRunDRCTest(workdir);
    runCallerNamespaceTests(workdir);
  } catch (const std::exception& e) {
    std::cerr << "[ERROR] Exception: " << e.what() << "\n";
    ++g_failures;
  }
  idrc::DRCInterface::destroyInst();
  idrc::Utility::destroyInst();
  std::filesystem::remove_all(workdir);

  if (g_failures != 0) {
    std::cerr << "idrc_honesty_test FAILED with " << g_failures << " failure(s)\n";
    return 1;
  }
  std::cout << "idrc_honesty_test PASSED (all checks passed)\n";
  return 0;
}
