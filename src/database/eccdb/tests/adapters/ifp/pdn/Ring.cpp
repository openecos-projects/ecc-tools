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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Fixtures.hpp"
#include "Logger.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"
#include "adapters/ifp/FPInterfaceEccdb.h"
#include "context/DatabaseContext.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "design/DesignStore.h"
#include "lef/LefCombinedImporter.h"
#include "library/LibraryStore.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/routing/RoutingService.h"
#include "tech/TechStore.h"

namespace ifp {

namespace {

struct RingFixture
{
  eccdb::TechStore technology;
  eccdb::LibraryStore library{technology.techRegistry()};
  eccdb::DesignStore design{technology.techRegistry(), library.libraryRegistry()};
  eccdb::DatabaseContext context{technology, library, design};

  RingFixture(const std::string& lef, const std::string& def)
  {
    eccdb::LefCombinedImporter(technology, library).import(lef);
    eccdb::DefDesignImporter(design).import(def);
    eccdb::adapters::bindFpSource(FPI, context);
  }
};

bool expectGenerateThrows(const std::string& label)
{
  bool threw = false;
  try {
    FPPG.generate();
  } catch (const std::runtime_error&) {
    threw = true;
  }
  return check(threw, "Expected PDNGenerator::generate() to fail: " + label);
}

void writeRingTechLef(const std::string& lef_path)
{
  std::ofstream lef(lef_path);
  lef << R"(VERSION 5.8 ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M1
LAYER V12
  TYPE CUT ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END V12
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M2
LAYER V23
  TYPE CUT ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END V23
LAYER M3
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.4 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M3
LAYER V34
  TYPE CUT ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END V34
LAYER M4
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.4 ;
  WIDTH 0.2 ;
  SPACING 0.2 ;
END M4
LAYER V45
  TYPE CUT ;
  WIDTH 0.2 ;
  SPACING 0.2 ;
END V45
LAYER M5
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.4 ;
  WIDTH 0.2 ;
  SPACING 0.2 ;
END M5
LAYER V56
  TYPE CUT ;
  WIDTH 0.4 ;
  SPACING 0.4 ;
END V56
LAYER M6
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.8 ;
  WIDTH 0.4 ;
  SPACING 0.4 ;
END M6

VIARULE V12_RULE GENERATE
  LAYER M1 ; ENCLOSURE 0.05 0.05 ;
  LAYER M2 ; ENCLOSURE 0.05 0.05 ;
  LAYER V12 ; RECT -0.05 -0.05 0.05 0.05 ; SPACING 0.2 BY 0.2 ;
END V12_RULE
VIARULE V23_RULE GENERATE
  LAYER M2 ; ENCLOSURE 0.05 0.05 ;
  LAYER M3 ; ENCLOSURE 0.05 0.05 ;
  LAYER V23 ; RECT -0.05 -0.05 0.05 0.05 ; SPACING 0.2 BY 0.2 ;
END V23_RULE
VIARULE V34_RULE GENERATE
  LAYER M3 ; ENCLOSURE 0.05 0.05 ;
  LAYER M4 ; ENCLOSURE 0.05 0.05 ;
  LAYER V34 ; RECT -0.05 -0.05 0.05 0.05 ; SPACING 0.2 BY 0.2 ;
END V34_RULE
VIARULE V45_RULE GENERATE
  LAYER M4 ; ENCLOSURE 0.1 0.1 ;
  LAYER M5 ; ENCLOSURE 0.1 0.1 ;
  LAYER V45 ; RECT -0.1 -0.1 0.1 0.1 ; SPACING 0.4 BY 0.4 ;
END V45_RULE
VIARULE V56_RULE GENERATE
  LAYER M5 ; ENCLOSURE 0.15 0.15 ;
  LAYER M6 ; ENCLOSURE 0.15 0.15 ;
  LAYER V56 ; RECT -0.2 -0.2 0.2 0.2 ; SPACING 0.8 BY 0.8 ;
END V56_RULE

SITE CORE_SITE
  CLASS CORE ;
  SIZE 1.0 BY 2.0 ;
END CORE_SITE

MACRO STDCELL
  CLASS CORE ;
  SIZE 2.0 BY 2.0 ;
  SITE CORE_SITE ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    SHAPE ABUTMENT ;
    PORT
      LAYER M1 ;
        RECT 0.0 1.85 2.0 2.0 ;
    END
  END VDD
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    SHAPE ABUTMENT ;
    PORT
      LAYER M1 ;
        RECT 0.0 0.0 2.0 0.15 ;
    END
  END VSS
END STDCELL

MACRO PAD_VDD
  CLASS PAD ;
  SIZE 10.0 BY 10.0 ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M4 ;
        RECT 3.5 0.0 6.5 10.0 ;
      LAYER M5 ;
        RECT 3.5 0.0 6.5 10.0 ;
    END
  END VDD
END PAD_VDD

MACRO PAD_VSS
  CLASS PAD ;
  SIZE 10.0 BY 10.0 ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M4 ;
        RECT 3.5 0.0 6.5 10.0 ;
      LAYER M5 ;
        RECT 3.5 0.0 6.5 10.0 ;
    END
  END VSS
END PAD_VSS

MACRO PAD_M4_ONLY_VDD
  CLASS PAD ;
  SIZE 10.0 BY 10.0 ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M4 ;
        RECT 3.5 0.0 6.5 10.0 ;
    END
  END VDD
END PAD_M4_ONLY_VDD

END LIBRARY
)";
}

void initRingBaseFixture(const std::string& directory, int32_t die_w = 100000, int32_t die_h = 100000, int32_t margin = 20000)
{
  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  FPDM.getConfig().pg_temp_directory_path = directory + "/";
  FPDM.getDatabase().set_micron_dbu(1000);
  FPDM.getDatabase().set_manufacture_grid(5);
  FPDM.getDatabase().get_die().set_rect(0, 0, die_w, die_h);
  FPDM.getDatabase().get_core().set_rect(margin, margin, die_w - margin, die_h - margin);

  auto add_tech_layer = [](const std::string& name, int32_t order, Direction dir, int32_t min_w, int32_t sp) {
    RoutingLayer layer;
    layer.set_name(name);
    layer.set_order(order);
    layer.set_prefer_direction(dir);
    layer.set_min_width(min_w);
    layer.set_spacing(sp);
    layer.set_io_spacing(sp);
    FPDM.getDatabase().get_routing_layer_name_to_idx_map()[name] = static_cast<int32_t>(FPDM.getDatabase().get_routing_layer_list().size());
    FPDM.getDatabase().get_routing_layer_list().push_back(layer);
  };
  add_tech_layer("M1", 1, Direction::kHorizontal, 100, 100);
  add_tech_layer("M4", 4, Direction::kVertical, 200, 200);
  add_tech_layer("M5", 5, Direction::kHorizontal, 200, 200);
  add_tech_layer("M6", 6, Direction::kVertical, 400, 400);

  PGGlobalConnect vdd;
  vdd.set_net_name("VDD");
  vdd.set_pin_name("VDD");
  vdd.set_net_type(PGNetType::kPower);
  FPDM.getConfig().pg_connect_list.push_back(vdd);
  PGGlobalConnect vss;
  vss.set_net_name("VSS");
  vss.set_pin_name("VSS");
  vss.set_net_type(PGNetType::kGround);
  FPDM.getConfig().pg_connect_list.push_back(vss);

  const int32_t core_lx = margin;
  const int32_t core_ly = margin;
  const int32_t core_ux = die_w - margin;
  const int32_t core_uy = die_h - margin;
  for (int32_t y = core_ly, idx = 0; y + 2000 <= core_uy; y += 2000, ++idx) {
    Row row;
    row.set_name("row_" + std::to_string(idx));
    row.set_rect(core_lx, y, core_ux, y + 2000);
    row.set_y(y);
    row.set_site_origin_x(core_lx);
    row.set_orient(idx % 2 == 0 ? PlacementOrientation::kN : PlacementOrientation::kFS);
    FPDM.getDatabase().get_row_list().push_back(row);
  }
}

PGRing makeDualRing(const std::string& name, const std::string& l0, double w0, double s0, const std::string& l1, double w1, double s1,
                    PGRingOffsetMode mode, std::array<double, 4> offsets, std::vector<std::string> nets = {})
{
  PGRing ring;
  ring.set_name(name, !name.empty());
  ring.set_layers({{l0, w0, s0, true}, {l1, w1, s1, true}});
  ring.set_offset_mode(mode);
  ring.set_offsets_micron(offsets);
  ring.set_nets(std::move(nets));
  return ring;
}

bool testDualLayerRingGeometryAndDEFExport(const std::string& directory)
{
  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  const std::string sub = directory + "/ring_def";
  FPUTIL.createDir(sub);
  const std::string lef_path = sub + "/tech.lef";
  const std::string def_path = sub + "/design.def";
  const std::string cfg_path = sub + "/fp.json";
  const std::string out_def = sub + "/out.def";
  writeRingTechLef(lef_path);

  std::ofstream def(def_path);
  def << R"(VERSION 5.8 ;
DESIGN ring_case ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100000 100000 ) ;
)";
  for (int row = 0; row < 30; ++row) {
    def << "ROW row_" << row << " CORE_SITE 20000 " << 20000 + row * 2000 << " " << (row % 2 == 0 ? "N" : "FS") << " DO 60 BY 1 STEP 1000 0 ;\n";
  }
  def << R"(COMPONENTS 1 ;
- u0 STDCELL + PLACED ( 22000 20000 ) N ;
END COMPONENTS
END DESIGN
)";
  def.close();

  RingFixture fixture(lef_path, def_path);
  bool passed = true;

  std::ofstream cfg(cfg_path);
  cfg << R"({
    "ifp": {"temp_directory_path": "out", "thread_number": 1},
    "macro_placer": {"file_path": "", "macro_placement_halo": 2.0, "macro_routing_halo": 2.0},
    "die_builder": {"mode": "die_size", "site_name": "CORE_SITE",
      "die_size": {"width_micron": 100.0, "height_micron": 100.0},
      "margin": {"left_micron": 20.0, "right_micron": 20.0, "top_micron": 20.0, "bottom_micron": 20.0}},
    "io_placer": {},
    "phy_placer": {
      "well_tap": {"cell_name": "", "distance_micron": 0.0},
      "side_endcap": {"left_cell_name": "", "right_cell_name": ""},
      "edge_endcap": {"top_cell_name_list": [], "bottom_cell_name_list": []},
      "boundary_tap": {"top_cell_name_list": [], "bottom_cell_name_list": [], "rule_micron": 0.0}
    },
    "pdn_generator": {
      "global_connect": [
        {"net_name": "VDD", "instance_pin_name": "VDD", "is_power": true},
        {"net_name": "VSS", "instance_pin_name": "VSS", "is_power": false}
      ],
      "ring": [{
        "layers": [
          {"routing_layer_name": "M4", "width_micron": 2.002, "spacing_micron": 1.002},
          {"routing_layer_name": "M5", "width_micron": 1.502, "spacing_micron": 1.202}
        ],
        "core_offset_micron": [2.002, 3.002, 4.002, 5.002],
        "nets": ["VDD", "VSS"]
      }],
      "rail": [{"routing_layer_name": "M1", "width_micron": 0.3}],
      "stripe": [
        {"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 2.0, "extend_to_ring": true},
        {"routing_layer_name": "M5", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 2.0, "extend_to_ring": true}
      ],
      "connect_layers": [
        {"bottom_routing_layer_name": "M1", "top_routing_layer_name": "M4"},
        {"bottom_routing_layer_name": "M4", "top_routing_layer_name": "M5"}
      ]
    }
  })";
  cfg.close();

  FPI.initFP({{"-config", cfg_path}});
  FPI.runFP();

  // Verify snapped ring dimensions (grid=5, 2*grid=10):
  // wv = ceil(2002, 10)=2010, sv = ceil(1002, 5)=1005 -> pv=3015
  // wh = ceil(1502, 10)=1510, sh = ceil(1202, 5)=1205 -> ph=2715
  // core=[20000,20000,80000,80000], offsets=[2005,3005,4005,5005]
  // inner=[17995,16995,84005,85005]
  int32_t ring_count = 0;
  int32_t mandatory_vias = 0;
  bool found_vdd_bottom = false;
  bool found_vss_right = false;
  bool extended_m4_stripe = false;
  bool extended_m5_stripe = false;
  for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kRing) {
      ++ring_count;
      const PlanarRect r = wireRect(seg);
      if (seg.get_net_name() == "VDD" && seg.get_layer_name() == "M5" && r.get_ur_y() == 16995) {
        found_vdd_bottom = (r.get_ll_x() == 17995 - 2010 && r.get_ur_x() == 84005 + 2010 && r.get_ll_y() == 16995 - 1510);
      }
      if (seg.get_net_name() == "VSS" && seg.get_layer_name() == "M4" && r.get_ll_x() == 84005 + 3015) {
        found_vss_right = (r.get_ur_x() == 84005 + 3015 + 2010 && r.get_ll_y() == 16995 - 2715 - 1510 && r.get_ur_y() == 85005 + 2715 + 1510);
      }
    } else if (seg.get_type() == PGSegmentType::kVia && seg.is_mandatory_ring_via()) {
      ++mandatory_vias;
    } else if (seg.get_type() == PGSegmentType::kStripe) {
      if (seg.get_layer_name() == "M4" && seg.get_ll_y() < 17000 && seg.get_ur_y() > 85000) {
        extended_m4_stripe = true;
      }
      if (seg.get_layer_name() == "M5" && seg.get_ll_x() < 18000 && seg.get_ur_x() > 84000) {
        extended_m5_stripe = true;
      }
    }
  }
  passed = check(ring_count == 8, "Expected 8 dual-layer ring segments (4 per net)") && passed;
  passed = check(mandatory_vias >= 8, "Expected at least 8 mandatory corner/ring vias") && passed;
  passed = check(found_vdd_bottom, "Unexpected snapped VDD bottom ring coordinates") && passed;
  passed = check(found_vss_right, "Unexpected snapped VSS right ring coordinates") && passed;
  passed = check(extended_m4_stripe && extended_m5_stripe, "Expected M4 and M5 stripes to extend to rings and survive trim") && passed;

  // Flush iFP results back to ECCDB, then verify DEF export contains + SHAPE RING.
  FPI.destroyFP();
  std::ofstream(out_def) << eccdb::DefDesignExporter(fixture.design).exportText();
  std::ifstream stream(out_def);
  const std::string def_text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
  passed = check(def_text.find("+ SHAPE RING") != std::string::npos, "Exported DEF missing + SHAPE RING") && passed;

  FPInterface::destroyInst();
  DataManager::initInst();
  PDNGenerator::initInst();
  return passed;
}

bool testRingOnlyPowerPloc(const std::string& directory)
{
  const std::string sub = directory + "/ring_only";
  FPUTIL.createDir(sub);
  initRingBaseFixture(sub);

  PGRail rail;
  rail.set_layer_name("M1");
  rail.set_width_micron(0.3);
  rail.set_extend_to_ring(true);
  FPDM.getConfig().pg_rail_list.push_back(rail);

  FPDM.getConfig().pg_ring_list.push_back(makeDualRing("core_ring", "M4", 2.0, 1.0, "M5", 2.0, 1.0, PGRingOffsetMode::kCore, {2.0, 2.0, 2.0, 2.0}));
  addConnect("M1", "M4");
  addConnect("M4", "M5");

  FPPG.generate();

  std::ifstream ploc(sub + "/power.ploc");
  std::string line;
  int32_t vdd_pts = 0;
  int32_t vss_pts = 0;
  while (std::getline(ploc, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    if (line.find(" M5 VDD") != std::string::npos) {
      ++vdd_pts;
    }
    if (line.find(" M5 VSS") != std::string::npos) {
      ++vss_pts;
    }
  }
  return check(vdd_pts == 4 && vss_pts == 4, "Ring-only mesh power.ploc must emit 4 corner source points per net on M5");
}

bool testSingleLayerRingAndViaFreeReject(const std::string& directory)
{
  bool passed = true;

  // 1. Single-layer M5 ring connected to M4 stripes + M1 rails succeeds with 0 corner vias.
  {
    const std::string sub = directory + "/single_layer_ok";
    FPUTIL.createDir(sub);
    initRingBaseFixture(sub);

    PGRing ring;
    ring.set_name("m5_ring", true);
    ring.set_layers({{"M5", 2.0, 1.0, true}});
    ring.set_offset_mode(PGRingOffsetMode::kCore);
    ring.set_offsets_micron({2.0, 2.0, 2.0, 2.0});
    FPDM.getConfig().pg_ring_list.push_back(ring);

    PGRail rail;
    rail.set_layer_name("M1");
    rail.set_width_micron(0.3);
    FPDM.getConfig().pg_rail_list.push_back(rail);

    PGStripe m4;
    m4.set_layer_name("M4");
    m4.set_width_micron(1.0);
    m4.set_pitch_micron(16.0);
    m4.set_offset_micron(2.0);
    m4.set_extend_to_ring(true);
    FPDM.getConfig().pg_stripe_list.push_back(m4);

    addConnect("M1", "M4");
    addConnect("M4", "M5");

    FPPG.generate();
    int32_t ring_bars = 0;
    for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.get_type() == PGSegmentType::kRing) {
        ++ring_bars;
      }
    }
    passed = check(ring_bars == 8, "Single-layer M5 ring should emit 8 ring segments") && passed;
  }

  // 2. Completely via-free single-layer ring PDN must fail iLVS reference validation.
  {
    const std::string sub = directory + "/single_layer_via_free";
    FPUTIL.createDir(sub);
    initRingBaseFixture(sub);
    FPDM.getDatabase().get_row_list().clear();

    PGRing ring;
    ring.set_name("m5_only", true);
    ring.set_layers({{"M5", 2.0, 1.0, true}});
    ring.set_offset_mode(PGRingOffsetMode::kCore);
    ring.set_offsets_micron({2.0, 2.0, 2.0, 2.0});
    FPDM.getConfig().pg_ring_list.push_back(ring);

    passed = expectGenerateThrows("via-free single-layer core ring") && passed;
  }

  return passed;
}

bool testSameLayerForeignRingCrossingRejected(const std::string& directory)
{
  const std::string sub = directory + "/same_layer_short";
  FPUTIL.createDir(sub);
  initRingBaseFixture(sub);

  // Single-layer M5 ring has vertical M5 VDD (inner) and VSS (outer) bars on Left/Right.
  // Extending horizontal M5 VSS stripes through inner M5 VDD vertical bar would short!
  PGRing ring;
  ring.set_name("m5_ring", true);
  ring.set_layers({{"M5", 2.0, 1.0, true}});
  ring.set_offset_mode(PGRingOffsetMode::kCore);
  ring.set_offsets_micron({2.0, 2.0, 2.0, 2.0});
  FPDM.getConfig().pg_ring_list.push_back(ring);

  PGStripe m5;
  m5.set_layer_name("M5");
  m5.set_width_micron(1.0);
  m5.set_pitch_micron(16.0);
  m5.set_offset_micron(2.0);
  m5.set_extend_to_ring(true);
  FPDM.getConfig().pg_stripe_list.push_back(m5);

  return expectGenerateThrows("same-layer M5 stripe crossing foreign-net M5 ring bar");
}

bool testPadOffsetAndIOCoreRingConnect(const std::string& directory)
{
  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  const std::string sub = directory + "/pad_offset_io";
  FPUTIL.createDir(sub);
  const std::string lef_path = sub + "/tech.lef";
  const std::string def_path = sub + "/design.def";
  const std::string cfg_path = sub + "/fp.json";
  writeRingTechLef(lef_path);

  // Die 120x120 um, Core 30..90 um, Pads 0..10 (W/S) and 110..120 (E/N) -> 20 um channel.
  // Outer VSS M4/M5 ring blocks direct M4-only VDD pad on West, exercising step-up + return-down via!
  std::ofstream def(def_path);
  def << R"(VERSION 5.8 ;
DESIGN io_ring_case ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 120000 120000 ) ;
)";
  for (int row = 0; row < 30; ++row) {
    def << "ROW row_" << row << " CORE_SITE 30000 " << 30000 + row * 2000 << " " << (row % 2 == 0 ? "N" : "FS") << " DO 60 BY 1 STEP 1000 0 ;\n";
  }
  def << R"(COMPONENTS 6 ;
- u0 STDCELL + PLACED ( 32000 30000 ) N ;
- pad_w_vdd PAD_M4_ONLY_VDD + FIXED ( 0 40000 ) W ;
- pad_w_vss PAD_VSS + FIXED ( 0 60000 ) W ;
- pad_e_vdd PAD_VDD + FIXED ( 110000 50000 ) E ;
- pad_s_vdd PAD_VDD + FIXED ( 50000 0 ) N ;
- pad_n_vss PAD_VSS + FIXED ( 50000 110000 ) S ;
END COMPONENTS
END DESIGN
)";
  def.close();

  RingFixture fixture(lef_path, def_path);
  bool passed = true;

  std::ofstream cfg(cfg_path);
  cfg << R"({
    "ifp": {"temp_directory_path": "out", "thread_number": 1},
    "macro_placer": {"file_path": "", "macro_placement_halo": 2.0, "macro_routing_halo": 2.0},
    "die_builder": {"mode": "die_size", "site_name": "CORE_SITE",
      "die_size": {"width_micron": 120.0, "height_micron": 120.0},
      "margin": {"left_micron": 30.0, "right_micron": 30.0, "top_micron": 30.0, "bottom_micron": 30.0}},
    "io_placer": {},
    "phy_placer": {
      "well_tap": {"cell_name": "", "distance_micron": 0.0},
      "side_endcap": {"left_cell_name": "", "right_cell_name": ""},
      "edge_endcap": {"top_cell_name_list": [], "bottom_cell_name_list": []},
      "boundary_tap": {"top_cell_name_list": [], "bottom_cell_name_list": [], "rule_micron": 0.0}
    },
    "pdn_generator": {
      "core_power_net": "VDD",
      "core_ground_net": "VSS",
      "io_core_connect": {
        "enable": true,
        "min_contacts_per_port": 1,
        "fail_on_unresolved": true
      },
      "global_connect": [
        {"net_name": "VDD", "instance_pin_name": "VDD", "is_power": true},
        {"net_name": "VSS", "instance_pin_name": "VSS", "is_power": false}
      ],
      "ring": [{
        "layers": [
          {"routing_layer_name": "M4", "width_micron": 4.0, "spacing_micron": 2.0},
          {"routing_layer_name": "M5", "width_micron": 4.0, "spacing_micron": 2.0}
        ],
        "pad_offset_micron": 3.0,
        "nets": ["VDD", "VSS"]
      }],
      "rail": [{"routing_layer_name": "M1", "width_micron": 0.3}],
      "stripe": [
        {"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 2.0, "extend_to_ring": true},
        {"routing_layer_name": "M5", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 2.0, "extend_to_ring": true}
      ],
      "connect_layers": [
        {"bottom_routing_layer_name": "M1", "top_routing_layer_name": "M4"},
        {"bottom_routing_layer_name": "M4", "top_routing_layer_name": "M5"}
      ]
    }
  })";
  cfg.close();

  FPI.initFP({{"-config", cfg_path}});
  for (auto& inst : FPDM.getDatabase().get_instance_list()) {
    if (inst.get_name().starts_with("pad_")) {
      const bool is_vdd = inst.get_name().find("vdd") != std::string::npos;
      inst.set_io_cell_net_name(is_vdd ? "VDD" : "VSS");
      inst.set_io_cell_pin_name(is_vdd ? "VDD" : "VSS");
    }
  }
  FPPG.generate();

  // Outer VSS ring edge should sit at pad_inner (10000) + pad_offset (3000) = 13000.
  bool outer_vss_at_13000 = false;
  int32_t io_wires = 0;
  for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kRing && seg.get_net_name() == "VSS" && seg.get_layer_name() == "M4" && wireRect(seg).get_ll_x() == 13000) {
      outer_vss_at_13000 = true;
    }
    if (seg.get_type() == PGSegmentType::kIoWire) {
      ++io_wires;
    }
  }
  passed = check(outer_vss_at_13000, "pad_offset_micron did not place outer VSS ring at expected 13000 DBU") && passed;
  passed = check(io_wires >= 5, "Expected IO wires connecting all 5 power pads (including wide ring & return-via over outer VSS ring)") && passed;

  // Oversized pad_offset intruding into core must fail fast.
  FPDM.getConfig().pg_ring_list[0].set_offsets_micron({15.0, 15.0, 15.0, 15.0});
  passed = expectGenerateThrows("pad_offset intruding into core") && passed;

  FPI.destroyFP();
  FPInterface::destroyInst();
  DataManager::initInst();
  PDNGenerator::initInst();
  return passed;
}

bool testRingFailFastGuards(const std::string& directory)
{
  bool passed = true;

  // 1. Out of die bounds -> fatal.
  {
    const std::string sub = directory + "/guard_oob";
    FPUTIL.createDir(sub);
    initRingBaseFixture(sub, 60000, 60000, 5000);
    FPDM.getConfig().pg_ring_list.push_back(makeDualRing("r", "M4", 3.0, 1.0, "M5", 3.0, 1.0, PGRingOffsetMode::kCore, {2.0, 2.0, 2.0, 2.0}));
    addConnect("M4", "M5");
    passed = expectGenerateThrows("ring outside die bounds") && passed;
  }

  // 2. Missing connect_layers pair for dual-layer ring -> fatal.
  {
    const std::string sub = directory + "/guard_no_connect";
    FPUTIL.createDir(sub);
    initRingBaseFixture(sub);
    FPDM.getConfig().pg_ring_list.push_back(makeDualRing("r", "M4", 2.0, 1.0, "M5", 2.0, 1.0, PGRingOffsetMode::kCore, {2.0, 2.0, 2.0, 2.0}));
    passed = expectGenerateThrows("dual-layer ring missing connect_layers") && passed;
  }

  // 3. Ring colliding with placed obstacle (retained signal IO port on M5) -> fatal.
  {
    const std::string sub = directory + "/guard_obstacle";
    FPUTIL.createDir(sub);
    initRingBaseFixture(sub);
    FPDM.getConfig().pg_ring_list.push_back(makeDualRing("r", "M4", 2.0, 1.0, "M5", 2.0, 1.0, PGRingOffsetMode::kCore, {2.0, 2.0, 2.0, 2.0}));
    addConnect("M4", "M5");

    IOPin blocker;
    blocker.set_name("sig_block");
    blocker.set_placed(true);
    IOPort port;
    port.set_layer_name("M5");
    port.set_rect(45000, 16000, 46000, 18000);  // collides with VDD bottom M5 ring [16000..18000]
    blocker.get_port_list().push_back(port);
    FPDM.getDatabase().get_io_pin_list().push_back(blocker);

    passed = expectGenerateThrows("ring colliding with signal IO port") && passed;
  }

  // 4. Dual-layer ring with equal preferred-direction layers -> fatal.
  {
    const std::string sub = directory + "/guard_parallel_layers";
    FPUTIL.createDir(sub);
    initRingBaseFixture(sub);
    FPDM.getConfig().pg_ring_list.push_back(makeDualRing("r", "M4", 2.0, 1.0, "M6", 2.0, 1.0, PGRingOffsetMode::kCore, {2.0, 2.0, 2.0, 2.0}));
    addConnect("M4", "M6");
    passed = expectGenerateThrows("dual-layer ring with parallel preferred directions") && passed;
  }

  return passed;
}

bool testMultiRingAndExtendToBoundary(const std::string& directory)
{
  bool passed = true;

  // 1. Two concentric named rings ("inner" on M4/M5 and "outer" on M4/M5) with named stripe extend_to_ring.
  {
    const std::string sub = directory + "/multi_ring";
    FPUTIL.createDir(sub);
    initRingBaseFixture(sub, 140000, 140000, 30000);

    FPDM.getConfig().pg_ring_list.push_back(makeDualRing("inner", "M4", 2.0, 1.0, "M5", 2.0, 1.0, PGRingOffsetMode::kCore, {2.0, 2.0, 2.0, 2.0}));
    FPDM.getConfig().pg_ring_list.push_back(makeDualRing("outer", "M4", 2.0, 1.0, "M5", 2.0, 1.0, PGRingOffsetMode::kCore, {10.0, 10.0, 10.0, 10.0}));

    PGRail rail;
    rail.set_layer_name("M1");
    rail.set_width_micron(0.3);
    FPDM.getConfig().pg_rail_list.push_back(rail);

    PGStripe m4;
    m4.set_layer_name("M4");
    m4.set_width_micron(1.0);
    m4.set_pitch_micron(16.0);
    m4.set_offset_micron(2.0);
    m4.set_extend_to_ring_name("outer");
    FPDM.getConfig().pg_stripe_list.push_back(m4);

    PGStripe m5;
    m5.set_layer_name("M5");
    m5.set_width_micron(1.0);
    m5.set_pitch_micron(16.0);
    m5.set_offset_micron(2.0);
    m5.set_extend_to_ring_name("inner");
    FPDM.getConfig().pg_stripe_list.push_back(m5);

    addConnect("M1", "M4");
    addConnect("M4", "M5");

    FPPG.generate();
    int32_t ring_bars = 0;
    int32_t mandatory_vias = 0;
    bool m4_reached_outer = false;
    bool m5_stopped_at_inner = false;
    for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.get_type() == PGSegmentType::kRing) {
        ++ring_bars;
      } else if (seg.get_type() == PGSegmentType::kVia && seg.is_mandatory_ring_via()) {
        ++mandatory_vias;
      } else if (seg.get_type() == PGSegmentType::kStripe && seg.get_layer_name() == "M4") {
        // Outer ring bottom VDD is at 30000 - 10000 - 2000 = 18000; VSS is at 15000.
        if (seg.get_ll_y() <= 18000 && seg.get_ur_y() >= 122000) {
          m4_reached_outer = true;
        }
      } else if (seg.get_type() == PGSegmentType::kStripe && seg.get_layer_name() == "M5") {
        // Inner ring left VDD is at 26000..28000, VSS is at 23000..25000.
        if (seg.get_ll_x() >= 23000 && seg.get_ll_x() <= 26000 && seg.get_ur_x() >= 114000 && seg.get_ur_x() <= 117000) {
          m5_stopped_at_inner = true;
        }
      }
    }
    passed = check(ring_bars == 16, "Expected 16 ring bars across inner + outer concentric rings") && passed;
    passed = check(mandatory_vias >= 16, "Expected >=16 mandatory corner vias across two rings") && passed;
    passed = check(m4_reached_outer, "Expected M4 stripes extended to outer ring") && passed;
    passed = check(m5_stopped_at_inner, "Expected M5 stripes extended only to inner ring") && passed;
  }

  // 2. Dual-layer ring with extend_to_boundary: true extends bars all the way to die edges cleanly.
  {
    const std::string sub = directory + "/extend_to_boundary";
    FPUTIL.createDir(sub);
    initRingBaseFixture(sub, 100000, 100000, 20000);

    PGRing ring = makeDualRing("edge_ring", "M4", 2.0, 1.0, "M5", 2.0, 1.0, PGRingOffsetMode::kCore, {2.0, 2.0, 2.0, 2.0});
    ring.set_extend_to_boundary(true);
    FPDM.getConfig().pg_ring_list.push_back(ring);

    PGRail rail;
    rail.set_layer_name("M1");
    rail.set_width_micron(0.3);
    FPDM.getConfig().pg_rail_list.push_back(rail);

    PGStripe m4;
    m4.set_layer_name("M4");
    m4.set_width_micron(1.0);
    m4.set_pitch_micron(16.0);
    m4.set_offset_micron(2.0);
    m4.set_extend_to_ring(true);
    FPDM.getConfig().pg_stripe_list.push_back(m4);

    addConnect("M1", "M4");
    addConnect("M4", "M5");

    FPPG.generate();
    bool touched_die_x = false;
    bool touched_die_y = false;
    for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.get_type() == PGSegmentType::kRing) {
        const PlanarRect r = wireRect(seg);
        if (seg.is_horizontal() && r.get_ll_x() == 0 && r.get_ur_x() == 100000) {
          touched_die_x = true;
        }
        if (seg.is_vertical() && r.get_ll_y() == 0 && r.get_ur_y() == 100000) {
          touched_die_y = true;
        }
      }
    }
    passed = check(touched_die_x && touched_die_y, "extend_to_boundary should stretch ring bars to die edges") && passed;
  }

  return passed;
}

namespace io_ring_tests {

enum class M5ObsMode
{
  kNone,
  kPartialBackHalf,
  kFullPin
};

struct TechStackSpec
{
  bool flipped_hv = false;
  M5ObsMode m5_obs = M5ObsMode::kNone;
  double m2_max_width = 10.0;
  double m3_min_width = 0.1;
  bool add_spaced_obs_blocker = false;
};

void writeIORingTechLef(const std::string& lef_path, const TechStackSpec& spec = {})
{
  const char* d_odd = spec.flipped_hv ? "VERTICAL" : "HORIZONTAL";
  const char* d_even = spec.flipped_hv ? "HORIZONTAL" : "VERTICAL";
  std::ofstream lef(lef_path);
  lef << "VERSION 5.8 ;\nUNITS\n  DATABASE MICRONS 1000 ;\nEND UNITS\nMANUFACTURINGGRID 0.005 ;\n\n"
      << "LAYER M1\n  TYPE ROUTING ;\n  DIRECTION HORIZONTAL ;\n  PITCH 0.2 ;\n  WIDTH 0.1 ;\n  SPACING 0.1 ;\n  MAXWIDTH 10 ;\nEND M1\n"
      << "LAYER V12\n  TYPE CUT ;\n  WIDTH 0.1 ;\n  SPACING 0.1 ;\nEND V12\n"
      << "LAYER M2\n  TYPE ROUTING ;\n  DIRECTION " << d_even << " ;\n  PITCH 0.2 ;\n  WIDTH 0.1 ;\n  SPACING 0.1 ;\n  MAXWIDTH " << spec.m2_max_width << " ;\nEND M2\n"
      << "LAYER V23\n  TYPE CUT ;\n  WIDTH 0.1 ;\n  SPACING 0.1 ;\nEND V23\n"
      << "LAYER M3\n  TYPE ROUTING ;\n  DIRECTION " << d_odd << " ;\n  PITCH 0.2 ;\n  WIDTH " << spec.m3_min_width << " ;\n  SPACING 0.1 ;\n  MAXWIDTH 10 ;\nEND M3\n"
      << "LAYER V34\n  TYPE CUT ;\n  WIDTH 0.1 ;\n  SPACING 0.1 ;\nEND V34\n"
      << "LAYER M4\n  TYPE ROUTING ;\n  DIRECTION " << d_even << " ;\n  PITCH 0.2 ;\n  WIDTH 0.1 ;\n  SPACING 0.1 ;\n  MAXWIDTH 10 ;\n  MINENCLOSEDAREA 0.18 ;\nEND M4\n"
      << "LAYER V45\n  TYPE CUT ;\n  WIDTH 0.09 ;\n  SPACING 0.11 ;\nEND V45\n"
      << "LAYER M5\n  TYPE ROUTING ;\n  DIRECTION " << d_odd << " ;\n  PITCH 0.2 ;\n  WIDTH 0.1 ;\n  SPACING 0.1 ;\n  MAXWIDTH 10 ;\n  MINENCLOSEDAREA 0.18 ;\nEND M5\n\n"
      << R"(VIARULE V12_RULE GENERATE
  LAYER M1 ; ENCLOSURE 0.04 0.01 ;
  LAYER M2 ; ENCLOSURE 0.04 0.01 ;
  LAYER V12 ; RECT -0.05 -0.05 0.05 0.05 ; SPACING 0.2 BY 0.2 ;
END V12_RULE
VIARULE V23_RULE GENERATE
  LAYER M2 ; ENCLOSURE 0.04 0.01 ;
  LAYER M3 ; ENCLOSURE 0.04 0.01 ;
  LAYER V23 ; RECT -0.05 -0.05 0.05 0.05 ; SPACING 0.2 BY 0.2 ;
END V23_RULE
VIARULE V34_RULE GENERATE
  LAYER M3 ; ENCLOSURE 0.04 0.01 ;
  LAYER M4 ; ENCLOSURE 0.04 0.01 ;
  LAYER V34 ; RECT -0.05 -0.05 0.05 0.05 ; SPACING 0.2 BY 0.2 ;
END V34_RULE
VIARULE V45_RULE GENERATE
  LAYER M4 ; ENCLOSURE 0.04 0.005 ;
  LAYER M5 ; ENCLOSURE 0.04 0.005 ;
  LAYER V45 ; RECT -0.045 -0.045 0.045 0.045 ; SPACING 0.13 BY 0.13 ;
END V45_RULE

SITE CORE_SITE
  CLASS CORE ;
  SIZE 1.0 BY 2.0 ;
END CORE_SITE

MACRO STDCELL
  CLASS CORE ;
  SIZE 2.0 BY 2.0 ;
  SITE CORE_SITE ;
  PIN VDD
    DIRECTION INOUT ; USE POWER ; SHAPE ABUTMENT ;
    PORT LAYER M1 ; RECT 0.0 1.85 2.0 2.0 ; END
  END VDD
  PIN VSS
    DIRECTION INOUT ; USE GROUND ; SHAPE ABUTMENT ;
    PORT LAYER M1 ; RECT 0.0 0.0 2.0 0.15 ; END
  END VSS
END STDCELL

MACRO PAD_PWR_WIDE
  CLASS PAD ; SIZE 30.0 BY 20.0 ;
  PIN VDD
    DIRECTION INOUT ; USE POWER ;
    PORT CLASS CORE ;
      LAYER M2 ; RECT 2.6 18.3 27.4 20.0 ;
      LAYER M3 ; RECT 2.6 18.3 27.4 20.0 ;
      LAYER M4 ; RECT 2.6 18.3 27.4 20.0 ;
    END
  END VDD
  OBS
    LAYER M2 ; RECT 0.0 0.0 30.0 20.0 ;
    LAYER M3 ; RECT 0.0 0.0 30.0 20.0 ;
    LAYER M4 ; RECT 0.0 0.0 30.0 20.0 ;
  END
END PAD_PWR_WIDE

MACRO PAD_GND_WIDE
  CLASS PAD ; SIZE 30.0 BY 20.0 ;
  PIN VSS
    DIRECTION INOUT ; USE GROUND ;
    PORT CLASS CORE ;
      LAYER M2 ; RECT 3.76 18.3 26.24 20.0 ;
      LAYER M3 ; RECT 3.76 18.3 26.24 20.0 ;
      LAYER M4 ; RECT 3.76 18.3 26.24 20.0 ;
    END
  END VSS
  OBS
    LAYER M2 ; RECT 0.0 0.0 30.0 20.0 ;
    LAYER M3 ; RECT 0.0 0.0 30.0 20.0 ;
    LAYER M4 ; RECT 0.0 0.0 30.0 20.0 ;
  END
END PAD_GND_WIDE

MACRO PAD_M4_ONLY_PWR
  CLASS PAD ; SIZE 30.0 BY 20.0 ;
  PIN VDD
    DIRECTION INOUT ; USE POWER ;
    PORT CLASS CORE ; LAYER M4 ; RECT 2.6 16.0 27.4 20.0 ; END
  END VDD
  OBS
    LAYER M2 ; RECT 0.0 0.0 30.0 20.0 ;
    LAYER M3 ; RECT 0.0 0.0 30.0 20.0 ;
    LAYER M4 ; RECT 0.0 0.0 30.0 20.0 ;
)";
  if (spec.m5_obs == M5ObsMode::kPartialBackHalf) {
    lef << "    LAYER M5 ; RECT 0.0 0.0 30.0 17.5 ;\n";
  } else if (spec.m5_obs == M5ObsMode::kFullPin) {
    lef << "    LAYER M5 ; RECT 0.0 0.0 30.0 20.0 ;\n";
  }
  lef << R"(  END
END PAD_M4_ONLY_PWR

MACRO PAD_M4_ONLY_GND
  CLASS PAD ; SIZE 30.0 BY 20.0 ;
  PIN VSS
    DIRECTION INOUT ; USE GROUND ;
    PORT CLASS CORE ; LAYER M4 ; RECT 3.76 16.0 26.24 20.0 ; END
  END VSS
  OBS
    LAYER M2 ; RECT 0.0 0.0 30.0 20.0 ;
    LAYER M3 ; RECT 0.0 0.0 30.0 20.0 ;
    LAYER M4 ; RECT 0.0 0.0 30.0 20.0 ;
  END
END PAD_M4_ONLY_GND

MACRO PAD_UPPER_M5_PWR
  CLASS PAD ; SIZE 30.0 BY 20.0 ;
  PIN VDD
    DIRECTION INOUT ; USE POWER ;
    PORT CLASS CORE ; LAYER M5 ; RECT 2.6 18.0 27.4 20.0 ; END
  END VDD
  OBS LAYER M5 ; RECT 0.0 0.0 30.0 20.0 ; END
END PAD_UPPER_M5_PWR

MACRO PAD_M3_ONLY_PWR
  CLASS PAD ; SIZE 30.0 BY 20.0 ;
  PIN VDD
    DIRECTION INOUT ; USE POWER ;
    PORT CLASS CORE ; LAYER M3 ; RECT 2.6 18.0 27.4 20.0 ; END
  END VDD
  OBS LAYER M3 ; RECT 0.0 0.0 30.0 20.0 ; END
END PAD_M3_ONLY_PWR

MACRO PAD_NARROW_4UM
  CLASS PAD ; SIZE 30.0 BY 20.0 ;
  PIN VDD
    DIRECTION INOUT ; USE POWER ;
    PORT CLASS CORE ; LAYER M3 ; RECT 13.0 18.3 17.0 20.0 ; END
  END VDD
  OBS LAYER M3 ; RECT 0.0 0.0 30.0 20.0 ; END
END PAD_NARROW_4UM

MACRO PAD_DISJOINT_RECTS
  CLASS PAD ; SIZE 30.0 BY 20.0 ;
  PIN VDD
    DIRECTION INOUT ; USE POWER ;
    PORT CLASS CORE ;
      LAYER M3 ; RECT 6.0 18.3 10.0 20.0 ;
      LAYER M3 ; RECT 20.0 18.3 24.0 20.0 ;
    END
  END VDD
  OBS LAYER M3 ; RECT 0.0 0.0 30.0 20.0 ; END
END PAD_DISJOINT_RECTS
)";
  if (spec.add_spaced_obs_blocker) {
    lef << R"(
MACRO SPACED_BLOCKER
  CLASS BLOCK ; SIZE 2.0 BY 4.0 ;
  OBS LAYER M3 SPACING 2.0 ; RECT 0.0 0.0 2.0 4.0 ; END
END SPACED_BLOCKER

MACRO PERIM_MEM_BLOCK
  CLASS BLOCK ; SIZE 80.0 BY 30.145 ;
  PIN VDD
    DIRECTION INOUT ; USE POWER ;
    PORT LAYER M4 ; RECT 10.0 2.0 12.0 29.5 ; END
  END VDD
  PIN VSS
    DIRECTION INOUT ; USE GROUND ;
    PORT LAYER M4 ; RECT 26.0 2.0 28.0 29.5 ; END
  END VSS
  OBS
    LAYER M4 SPACING 0.150 ;
      POLYGON 0.0 0.0 80.0 0.0 80.0 30.145 0.0 30.145 ;
  END
END PERIM_MEM_BLOCK
)";
  }
  lef << "END LIBRARY\n";
}

std::unique_ptr<RingFixture> fixture;

void cleanupFixture()
{
  FPI.abortFP();
  FPInterface::destroyInst();
  fixture.reset();
  DataManager::initInst();
  PDNGenerator::initInst();
}

struct PadInst { std::string name, master; int32_t x = 0, y = 0; std::string orient; };

void writePadDef(const std::string& def_path, const std::vector<PadInst>& pads, const std::vector<PadInst>& extra_blocks = {})
{
  std::ofstream def(def_path);
  def << "VERSION 5.8 ;\nDESIGN io_ring_case ;\nUNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 240000 240000 ) ;\n";
  for (int row = 0; row < 75; ++row) {
    def << "ROW row_" << row << " CORE_SITE 45000 " << 45000 + row * 2000 << " " << (row % 2 == 0 ? "N" : "FS") << " DO 150 BY 1 STEP 1000 0 ;\n";
  }
  def << "COMPONENTS " << (1 + pads.size() + extra_blocks.size()) << " ;\n";
  def << "- u0 STDCELL + PLACED ( 47000 45000 ) N ;\n";
  for (const auto& p : pads) {
    def << "- " << p.name << " " << p.master << " + FIXED ( " << p.x << " " << p.y << " ) " << p.orient << " ;\n";
  }
  for (const auto& b : extra_blocks) {
    def << "- " << b.name << " " << b.master << " + FIXED ( " << b.x << " " << b.y << " ) " << b.orient << " ;\n";
  }
  def << "END COMPONENTS\nEND DESIGN\n";
}

std::vector<PadInst> defaultEightPads(const std::string& pwr = "PAD_PWR_WIDE", const std::string& gnd = "PAD_GND_WIDE")
{
  return {
      {"pad_b_vdd", pwr, 70000, 0, "N"},        {"pad_b_vss", gnd, 120000, 0, "N"},      {"pad_t_vdd", pwr, 70000, 220000, "S"},
      {"pad_t_vss", gnd, 120000, 220000, "S"},  {"pad_l_vdd", pwr, 0, 70000, "E"},       {"pad_l_vss", gnd, 0, 120000, "E"},
      {"pad_r_vdd", pwr, 220000, 70000, "W"},   {"pad_r_vss", gnd, 220000, 120000, "W"},
  };
}

void writeIORingConfig(const std::string& cfg_path, const std::string& sub, const std::string& ring_json, const std::string& stripe_json,
                       const std::string& connect_json, const std::string& io_connect_extra = "")
{
  std::ofstream cfg(cfg_path);
  cfg << R"({
    "ifp": {"temp_directory_path": ")"
      << sub << R"(", "thread_number": 1},
    "macro_placer": {"file_path": "", "macro_placement_halo": 2.0, "macro_routing_halo": 2.0},
    "die_builder": {"mode": "die_size", "site_name": "CORE_SITE",
      "die_size": {"width_micron": 240.0, "height_micron": 240.0},
      "margin": {"left_micron": 45.0, "right_micron": 45.0, "top_micron": 45.0, "bottom_micron": 45.0}},
    "io_placer": {},
    "phy_placer": {
      "well_tap": {"cell_name": "", "distance_micron": 0.0},
      "side_endcap": {"left_cell_name": "", "right_cell_name": ""},
      "edge_endcap": {"top_cell_name_list": [], "bottom_cell_name_list": []},
      "boundary_tap": {"top_cell_name_list": [], "bottom_cell_name_list": [], "rule_micron": 0.0}
    },
    "pdn_generator": {
      "core_power_net": "VDD",
      "core_ground_net": "VSS",
      "io_core_connect": {"enable": true, "min_contacts_per_port": 1, "fail_on_unresolved": true)"
      << io_connect_extra << R"(},
      "global_connect": [
        {"net_name": "VDD", "instance_pin_name": "VDD", "is_power": true},
        {"net_name": "VSS", "instance_pin_name": "VSS", "is_power": false}
      ],
      "ring": )"
      << ring_json << R"(,
      "rail": [{"routing_layer_name": "M1", "width_micron": 0.3}],
      "stripe": )"
      << stripe_json << R"(,
      "connect_layers": )"
      << connect_json << R"(
    }
  })";
}

void bindPads()
{
  for (auto& inst : FPDM.getDatabase().get_instance_list()) {
    if (inst.get_name().starts_with("pad_") || inst.get_name().starts_with("IO_FILL_VSS_")) {
      const bool is_vdd = inst.get_name().find("vdd") != std::string::npos;
      inst.set_io_cell_net_name(is_vdd ? "VDD" : "VSS");
      inst.set_io_cell_pin_name(is_vdd ? "VDD" : "VSS");
    }
  }
}

struct PortIoSummary
{
  std::map<std::string, int32_t> count;
  std::map<std::string, int32_t> total_w;
  int32_t cnt(const std::string& layer) const { auto it = count.find(layer); return it == count.end() ? 0 : it->second; }
  int32_t wid(const std::string& layer) const { auto it = total_w.find(layer); return it == total_w.end() ? 0 : it->second; }
  int32_t totalCount() const
  {
    int32_t s = 0;
    for (const auto& [k, v] : count)
      s += v;
    return s;
  }
};

std::map<std::string, PortIoSummary> summarizePadIoWires()
{
  std::map<std::string, PortIoSummary> out;
  const auto& db = FPDM.getDatabase();
  for (const auto& inst : db.get_instance_list()) {
    if (!inst.get_name().starts_with("pad_") && !inst.get_name().starts_with("IO_FILL_VSS_")) {
      continue;
    }
    const PlanarRect box = inst.get_bounding_rect();
    const bool is_lr = box.get_ll_x() == 0 || box.get_ur_x() == db.get_die().get_ur_x();
    const int32_t t_lo = is_lr ? box.get_ll_y() : box.get_ll_x();
    const int32_t t_hi = is_lr ? box.get_ur_y() : box.get_ur_x();
    auto& sum = out[inst.get_name()];
    for (const auto& seg : db.get_pg_segment_list()) {
      if (seg.get_type() != PGSegmentType::kIoWire || seg.get_net_name() != inst.get_io_cell_net_name()) {
        continue;
      }
      const PlanarRect r = wireRect(seg);
      const bool near_side = (box.get_ll_x() == 0 && r.get_ll_x() < 50000) || (box.get_ur_x() == db.get_die().get_ur_x() && r.get_ur_x() > 190000)
                             || (box.get_ll_y() == 0 && r.get_ll_y() < 50000) || (box.get_ur_y() == db.get_die().get_ur_y() && r.get_ur_y() > 190000);
      if (!near_side) {
        continue;
      }
      const int32_t seg_t = is_lr ? (r.get_ll_y() + r.get_ur_y()) / 2 : (r.get_ll_x() + r.get_ur_x()) / 2;
      if (seg_t >= t_lo && seg_t <= t_hi) {
        ++sum.count[seg.get_layer_name()];
        sum.total_w[seg.get_layer_name()] += seg.get_width();
      }
    }
  }
  return out;
}

std::string readReportText()
{
  std::ifstream rpt(FPDM.getConfig().pg_temp_directory_path + "/io_core_connect.rpt");
  return std::string((std::istreambuf_iterator<char>(rpt)), std::istreambuf_iterator<char>());
}

bool verifyAllIoWiresHaveContainedRingVias()
{
  const auto& db = FPDM.getDatabase();
  std::vector<PGSegment> vias;
  std::vector<PGSegment> rings;
  for (const auto& seg : db.get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kVia) {
      vias.push_back(seg);
    } else if (seg.get_type() == PGSegmentType::kRing) {
      rings.push_back(seg);
    }
  }
  int32_t io_wires = 0;
  for (const auto& seg : db.get_pg_segment_list()) {
    if (seg.get_type() != PGSegmentType::kIoWire) {
      continue;
    }
    ++io_wires;
    const PlanarRect wbox = wireRect(seg);
    bool connected = false;
    for (const auto& ring : rings) {
      if (ring.get_net_name() == seg.get_net_name() && ring.get_layer_name() == seg.get_layer_name()) {
        const PlanarRect rbox = wireRect(ring);
        if (std::max(wbox.get_ll_x(), rbox.get_ll_x()) < std::min(wbox.get_ur_x(), rbox.get_ur_x())
            && std::max(wbox.get_ll_y(), rbox.get_ll_y()) < std::min(wbox.get_ur_y(), rbox.get_ur_y())) {
          connected = true;
          break;
        }
      }
    }
    for (auto via : vias) {
      if (connected) {
        break;
      }
      if (via.get_net_name() != seg.get_net_name()) {
        continue;
      }
      if (via.get_bottom_layer_name() != seg.get_layer_name() && via.get_top_layer_name() != seg.get_layer_name()) {
        continue;
      }
      if (FPI.getPGViaCutCount(via) <= 0) {
        continue;
      }
      for (const auto& sh : viaLayerShapes(via, true)) {
        if (sh.get_layer_name() == seg.get_layer_name() && sh.get_ll_x() >= wbox.get_ll_x() && sh.get_ll_y() >= wbox.get_ll_y()
            && sh.get_ur_x() <= wbox.get_ur_x() && sh.get_ur_y() <= wbox.get_ur_y()) {
          connected = true;
          break;
        }
      }
    }
    if (!connected) {
      return false;
    }
  }
  return io_wires > 0;
}

const std::string kStdRing4um = R"([{
  "layers": [
    {"routing_layer_name": "M4", "width_micron": 4.0, "spacing_micron": 2.0},
    {"routing_layer_name": "M5", "width_micron": 4.0, "spacing_micron": 2.0}
  ], "pad_offset_micron": 4.0, "nets": ["VDD", "VSS"]
}])";

const std::string kStdStripes = R"([
  {"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 0.5, "extend_to_ring": true},
  {"routing_layer_name": "M5", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 0.5, "extend_to_ring": true}
])";

const std::string kStdConnect = R"([
  {"bottom_routing_layer_name": "M1", "top_routing_layer_name": "M4"},
  {"bottom_routing_layer_name": "M4", "top_routing_layer_name": "M5"}
])";

bool runCase(const std::string& sub, const TechStackSpec& tech, const std::vector<PadInst>& pads, const std::string& ring_json,
             const std::string& stripe_json, const std::string& connect_json, const std::string& io_extra = "",
             const std::vector<PadInst>& extra_blocks = {}, const std::function<void(PGIOCoreConnectConfig&)>& cfg_mut = nullptr)
{
  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  FPUTIL.createDir(sub);
  const std::string lef = sub + "/tech.lef", def = sub + "/design.def", cfg = sub + "/fp.json";
  writeIORingTechLef(lef, tech);
  writePadDef(def, pads, extra_blocks);
  fixture = std::make_unique<RingFixture>(lef, def);
  writeIORingConfig(cfg, sub, ring_json, stripe_json, connect_json, io_extra);
  FPI.initFP({{"-config", cfg}});
  if (cfg_mut) {
    cfg_mut(FPDM.getConfig().pg_io_core_connect);
  }
  bindPads();
  FPPG.generate();
  return true;
}

bool testStandardStackUnifiedSingleLayer(const std::string& directory)
{
  bool passed = check(runCase(directory + "/std_single_layer", {}, defaultEightPads(), kStdRing4um, kStdStripes, kStdConnect), "Run std single-layer case");
  const auto summary = summarizePadIoWires();
  for (const char* pad : {"pad_b_vdd", "pad_b_vss", "pad_t_vdd", "pad_t_vss"}) {
    const auto& s = summary.at(pad);
    passed = check(s.cnt("M3") == 0 && s.cnt("M5") == 0 && s.cnt("M4") >= 4 && s.wid("M4") >= 16000,
                   std::string("Bottom/Top pad ") + pad + " unified M4->M5")
             && passed;
  }
  for (const char* pad : {"pad_l_vss", "pad_r_vss"}) {
    const auto& s = summary.at(pad);
    passed = check(s.cnt("M3") == 0 && s.cnt("M5") == 0 && s.cnt("M4") >= 4 && s.wid("M4") >= 16000,
                   std::string("Left/Right outer VSS pad ") + pad + " 0-via direct M4->M4")
             && passed;
  }
  for (const char* pad : {"pad_l_vdd", "pad_r_vdd"}) {
    const auto& s = summary.at(pad);
    passed = check(s.cnt("M3") == 0 && s.cnt("M4") >= 4 && s.cnt("M5") >= 4 && s.wid("M4") >= 16000,
                   std::string("Left/Right inner VDD pad ") + pad + " exits on M4 with M5 crossover (0 M3)")
             && passed;
  }
  passed = check(verifyAllIoWiresHaveContainedRingVias(), "All IO-to-ring wires must connect cleanly to ring bars") && passed;
  const std::string rpt = readReportText();
  passed = check(rpt.find("[ring_ports: DBU]") != std::string::npos && rpt.find("Unresolved ports: 0") != std::string::npos,
                 "Report includes [ring_ports: DBU] and 0 unresolved")
           && passed;
  cleanupFixture();
  return passed;
}

bool testFlippedStackAndUpperPinDownward(const std::string& directory)
{
  // Flipped H/V: M1 V, M2 H, M3 V, M4 H, M5 V. Ring M4 H / M5 V.
  // Bottom/Top PAD_UPPER_M5_PWR has only M5 (V) pin -> lands DOWNWARD onto M4 (H) ring (single-layer M5->V45->M4)!
  // Left/Right PAD_PWR_WIDE/PAD_GND_WIDE have M2, M3, M4 (H) -> single-layer M4 (H) onto M5 (V) ring!
  // Bottom/Top outer VSS has M4 (H) pin -> 0-via direct M4->M4 onto M4 (H) ring!
  TechStackSpec tech;
  tech.flipped_hv = true;
  auto pads = defaultEightPads();
  pads[0].master = "PAD_UPPER_M5_PWR";  // pad_b_vdd
  pads[2].master = "PAD_UPPER_M5_PWR";  // pad_t_vdd
  const std::string flipped_connect = R"([
    {"bottom_routing_layer_name": "M1", "top_routing_layer_name": "M5"},
    {"bottom_routing_layer_name": "M4", "top_routing_layer_name": "M5"}
  ])";
  bool passed = check(runCase(directory + "/flipped_hv_downward", tech, pads, kStdRing4um, kStdStripes, flipped_connect), "Run flipped H/V downward case");
  const auto summary = summarizePadIoWires();
  passed = check(summary.at("pad_b_vdd").cnt("M5") >= 4 && summary.at("pad_b_vdd").cnt("M4") == 0 && summary.at("pad_t_vdd").cnt("M5") >= 4,
                 "Flipped H/V upper-pin M5 pads land downward onto M4 ring with single-layer M5")
           && passed;
  passed = check(summary.at("pad_l_vdd").cnt("M4") >= 4 && summary.at("pad_l_vdd").cnt("M3") == 0 && summary.at("pad_r_vss").cnt("M4") >= 4,
                 "Flipped H/V Left/Right pads stay in ring stack M4->M5")
           && passed;
  passed = check(summary.at("pad_b_vss").cnt("M4") >= 4 && summary.at("pad_b_vss").cnt("M3") == 0,
                 "Flipped H/V Bottom VSS uses 0-via direct M4->M4")
           && passed;
  passed = check(verifyAllIoWiresHaveContainedRingVias(), "Flipped H/V vias/merges strictly valid") && passed;
  cleanupFixture();
  return passed;
}

bool testNonAdjacentNarrowIntermediateMaxWidth(const std::string& directory)
{
  // M1 (H), M2 (V, MAXWIDTH=1.0), M3 (H, MINWIDTH=2.0). Ring on M2 (V) / M1 (H) -> test M3->M1 across narrow M2!
  TechStackSpec tech;
  tech.m2_max_width = 1.0;
  tech.m3_min_width = 2.0;
  std::vector<PadInst> pads = {
      {"pad_b_vdd", "PAD_M3_ONLY_PWR", 70000, 0, "N"},   {"pad_b_vss", "PAD_GND_WIDE", 120000, 0, "N"},
      {"pad_t_vss", "PAD_GND_WIDE", 120000, 220000, "S"}, {"pad_l_vss", "PAD_GND_WIDE", 0, 120000, "E"},
      {"pad_r_vss", "PAD_GND_WIDE", 220000, 120000, "W"},
  };
  const std::string ring_m1_m2 = R"([{
    "layers": [
      {"routing_layer_name": "M1", "width_micron": 4.0, "spacing_micron": 2.0},
      {"routing_layer_name": "M2", "width_micron": 1.0, "spacing_micron": 1.0}
    ], "pad_offset_micron": 4.0, "nets": ["VDD", "VSS"]
  }])";
  const std::string stripe_m2 = R"([{"routing_layer_name": "M2", "width_micron": 0.8, "pitch_micron": 16.0, "offset_micron": 0.5, "extend_to_ring": true}])";
  const std::string conn_m12 = R"([{"bottom_routing_layer_name": "M1", "top_routing_layer_name": "M2"}])";
  bool passed = check(runCase(directory + "/non_adj_narrow_mid", tech, pads, ring_m1_m2, stripe_m2, conn_m12), "Run non-adjacent narrow-M2 case");
  const auto summary = summarizePadIoWires();
  passed = check(summary.at("pad_b_vdd").cnt("M4") >= 4 && summary.at("pad_b_vdd").wid("M4") >= 16000,
                 "M3(MINWIDTH 2um) connects to M1 ring across narrow M2(MAXWIDTH 1um) via wide M4->M1 stacked via")
           && passed;
  int32_t checked_vias = 0;
  for (auto seg : FPDM.getDatabase().get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kVia && seg.get_bottom_layer_name() == "M1" && seg.get_top_layer_name() == "M4") {
      ++checked_vias;
      for (const auto& sh : viaLayerShapes(seg, true)) {
        if (sh.get_layer_name() == "M2") {
          passed = check(std::min(sh.get_width(), sh.get_height()) <= 1000, "Intermediate M2 via enclosure obeys MAXWIDTH=1.0um") && passed;
        }
      }
    }
  }
  passed = check(checked_vias >= 4, "Checked >= 4 stacked M1..M4 vias crossing narrow M2") && passed;
  cleanupFixture();
  return passed;
}

bool testStepUpOnPinPartialObsAndMarginFallback(const std::string& directory)
{
  bool passed = true;
  std::vector<PadInst> pads = {
      {"pad_l_vdd", "PAD_M4_ONLY_PWR", 0, 70000, "E"},       {"pad_l_vss", "PAD_M4_ONLY_GND", 0, 120000, "E"},
      {"pad_r_vss", "PAD_M4_ONLY_GND", 220000, 120000, "W"}, {"pad_b_vdd", "PAD_M4_ONLY_PWR", 70000, 0, "N"},
      {"pad_b_vss", "PAD_M4_ONLY_GND", 120000, 0, "N"},      {"pad_t_vss", "PAD_M4_ONLY_GND", 120000, 220000, "S"},
  };
  // 1. Standard 4.0 um pad_offset prioritizes margin step-up (step_up_margin: exiting on M4 + short M5 jumper),
  //    even when M5 OBS covers the entire pad pin.
  for (auto mode : {M5ObsMode::kNone, M5ObsMode::kFullPin}) {
    TechStackSpec tech;
    tech.m5_obs = mode;
    const std::string tag = mode == M5ObsMode::kNone ? "margin_no_obs" : "margin_full_obs";
    passed = check(runCase(directory + "/stepup_" + tag, tech, pads, kStdRing4um, kStdStripes, kStdConnect), "Run step-up " + tag) && passed;
    const auto summary = summarizePadIoWires();
    const std::string rpt = readReportText();
    passed = check(summary.at("pad_l_vss").cnt("M4") == 5 && summary.at("pad_l_vss").cnt("M5") == 0, "Outer M4-only VSS uses 0-via M4->M4") && passed;
    passed = check(summary.at("pad_l_vdd").cnt("M4") >= 4 && summary.at("pad_l_vdd").cnt("M5") >= 4
                       && rpt.find("strategy=step_up_margin") != std::string::npos,
                   "M4-only inner VDD (" + tag + ") prioritizes step_up_margin M4+M5")
             && passed;
    cleanupFixture();
  }
  // 2. Ultra-tight 0.8 um pad_offset (margin < via enclosure) automatically falls back to step_up_on_pin when M5 pin is open/partially open.
  const std::string tight_ring = R"([{
    "layers": [
      {"routing_layer_name": "M4", "width_micron": 4.0, "spacing_micron": 2.0},
      {"routing_layer_name": "M5", "width_micron": 4.0, "spacing_micron": 2.0}
    ], "pad_offset_micron": 0.8, "nets": ["VDD", "VSS"]
  }])";
  for (auto mode : {M5ObsMode::kNone, M5ObsMode::kPartialBackHalf}) {
    TechStackSpec tech;
    tech.m5_obs = mode;
    const std::string tag = mode == M5ObsMode::kNone ? "tight_onpin" : "tight_partial_onpin";
    passed = check(runCase(directory + "/stepup_" + tag, tech, pads, tight_ring, kStdStripes, kStdConnect), "Run tight step-up " + tag) && passed;
    const auto summary = summarizePadIoWires();
    const std::string rpt = readReportText();
    passed = check(summary.at("pad_l_vdd").cnt("M4") == 0 && summary.at("pad_l_vdd").cnt("M5") >= 4
                       && rpt.find("strategy=step_up_on_pin") != std::string::npos,
                   "Ultra-tight pad_offset (" + tag + ") falls back cleanly to single-layer step_up_on_pin M5")
             && passed;
    cleanupFixture();
  }
  return passed;
}

bool testDisjointPinsMinContactsAndCombinedQuotas(const std::string& directory)
{
  bool passed = true;
  // 1. 4um narrow pad + disjoint two-rect pad both with min_contacts_per_port=2.
  {
    auto pads = defaultEightPads();
    pads[4].master = "PAD_NARROW_4UM";     // pad_l_vdd (4um span -> must split to 2 fingers despite lower copper!)
    pads[6].master = "PAD_DISJOINT_RECTS"; // pad_r_vdd (two 4um rects -> combines to 2 contacts!)
    passed = check(runCase(directory + "/disjoint_min2", {}, pads, kStdRing4um, kStdStripes, kStdConnect, R"(, "min_contacts_per_port": 2)"),
                   "Run disjoint & min_contacts=2 case")
             && passed;
    const auto s = summarizePadIoWires();
    passed = check(s.at("pad_l_vdd").cnt("M3") >= 2, "4um narrow pad splits to satisfy min_contacts_per_port=2 over 1x4um copper") && passed;
    bool hit_rect1 = false, hit_rect2 = false;
    for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.get_type() == PGSegmentType::kIoWire && seg.get_layer_name() == "M3" && seg.get_net_name() == "VDD" && wireRect(seg).get_ur_x() > 190000) {
        const int32_t cy = (wireRect(seg).get_ll_y() + wireRect(seg).get_ur_y()) / 2;
        if (cy >= 76000 && cy <= 80000)
          hit_rect1 = true;
        if (cy >= 90000 && cy <= 94000)
          hit_rect2 = true;
      }
    }
    passed = check(hit_rect1 && hit_rect2 && s.at("pad_r_vdd").cnt("M3") >= 2 && s.at("pad_r_vdd").wid("M3") >= 6000,
                   "Disjoint two-rect pin PORT combines both rectangles into >= 2 contacts")
             && passed;
    cleanupFixture();
  }

  // 2. require_each_pin_layer + max_contacts_per_port=2 + max_routes_per_stripe=2 + pin_layers=[M3,M4].
  {
    passed = check(runCase(directory + "/require_layers_quotas", {}, defaultEightPads(), kStdRing4um, kStdStripes, kStdConnect,
                           R"(, "pin_layers": ["M3", "M4"])", {}, [](PGIOCoreConnectConfig& o) {
                             o.require_each_pin_layer = true;
                             o.max_contacts_per_port = 2;
                             o.max_routes_per_stripe = 2;
                           }),
                   "Run require_each_pin_layer + combined quotas")
             && passed;
    const auto s = summarizePadIoWires();
    passed = check(s.at("pad_l_vss").cnt("M3") == 1 && s.at("pad_l_vss").cnt("M4") == 1 && s.at("pad_l_vss").totalCount() == 2,
                   "require_each_pin_layer covers both M3 and M4 under max_contacts=2 & max_routes_per_stripe=2")
             && passed;
    cleanupFixture();
  }

  // 3. Conditional 15% split (8um ring on 22.48um PAD_GND_WIDE -> 3 unified M4 0-via fingers >= 18.4um) + tight 2.0um pad_offset.
  {
    const std::string ring_8um = R"([{
      "layers": [
        {"routing_layer_name": "M4", "width_micron": 8.0, "spacing_micron": 2.0},
        {"routing_layer_name": "M5", "width_micron": 8.0, "spacing_micron": 2.0}
      ], "pad_offset_micron": 2.0, "nets": ["VDD", "VSS"]
    }])";
    const std::string stripe_32 = R"([{"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 32.0, "offset_micron": 2.0, "extend_to_ring": true}])";
    passed = check(runCase(directory + "/split_8um_tight", {}, defaultEightPads(), ring_8um, stripe_32, kStdConnect), "Run 8um split & tight offset") && passed;
    const auto s = summarizePadIoWires();
    passed = check(s.at("pad_l_vss").cnt("M4") == 3 && s.at("pad_l_vss").cnt("M3") == 0 && s.at("pad_l_vss").wid("M4") >= 18400,
                   "22.48um PAD_GND_WIDE facing 8um ring triggers conditional split to 3 unified M4 0-via fingers >= 18.4um")
             && passed;
    passed = check(s.at("pad_l_vdd").cnt("M3") == 0 && s.at("pad_l_vdd").cnt("M5") >= 3 && s.at("pad_l_vdd").wid("M5") >= 18000,
                   "Tight 2.0um pad_offset on Left VDD stays in ring stack (M4/M5, 0 M3)")
             && passed;
    cleanupFixture();
  }
  return passed;
}

bool testAllowBridgeFalseAndExplicitObsSpacing(const std::string& directory)
{
  bool passed = true;
  // 1. allow_bridge = false with ring must NOT invoke ring planner.
  {
    passed = check(runCase(directory + "/allow_bridge_false", {}, defaultEightPads(), kStdRing4um, kStdStripes, kStdConnect,
                           R"(, "fail_on_unresolved": false)", {}, [](PGIOCoreConnectConfig& o) { o.allow_bridge = false; }),
                   "Run allow_bridge=false with core ring")
             && passed;
    const std::string rpt = readReportText();
    passed = check(rpt.find("[ring_ports: DBU]") == std::string::npos, "allow_bridge=false must not invoke ring planner") && passed;
    cleanupFixture();
  }

  // 2. Explicit OBS SPACING 2.0um on M3 in channel next to pad_l_vdd (with pin_layers=["M3"]) must be strictly honored.
  {
    TechStackSpec tech;
    tech.add_spaced_obs_blocker = true;
    const PlanarRect obs_rect(21000, 83000, 23000, 87000);
    passed = check(runCase(directory + "/explicit_obs_spacing", tech, defaultEightPads(), kStdRing4um, kStdStripes, kStdConnect,
                           R"(, "pin_layers": ["M3"])", {{"blk_m3", "SPACED_BLOCKER", 21000, 83000, "N"}}),
                   "Run explicit OBS spacing case")
             && passed;
    for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.get_type() == PGSegmentType::kIoWire && seg.get_layer_name() == "M3") {
        passed = check(!rectsConflictWithSpacing(wireRect(seg), obs_rect, 2000), "M3 IO-to-ring wire must honor explicit 2.0um OBS SPACING") && passed;
      }
    }
    cleanupFixture();
  }

  // 3. Top-perimeter macro with POLYGON M4 OBS SPACING 0.150 (> tech 0.100) and an M5 horizontal stripe
  //    45 DBU above the macro top edge: perimeter-channel M4 stripes, M4/M5 crossing vias, and trimmed
  //    stripe ends must all maintain >= 150 DBU clearance from the macro's M4 OBS.
  {
    TechStackSpec tech;
    tech.add_spaced_obs_blocker = true;
    const PlanarRect macro_body(80000, 150000, 160000, 180145);
    const std::vector<PlanarRect> own_m4_pins = {PlanarRect(90000, 152000, 92000, 179500), PlanarRect(106000, 152000, 108000, 179500)};
    const std::string perim_stripes = R"([
      {"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 0.5, "extend_to_ring": true},
      {"routing_layer_name": "M5", "width_micron": 1.6, "pitch_micron": 12.0, "offset_micron": 3.19, "extend_to_ring": true}
    ])";
    const auto set_perim_halo = [&](PGIOCoreConnectConfig&) {
      for (auto& inst : FPDM.getDatabase().get_instance_list()) {
        if (inst.get_name() == "top_mem") {
          inst.set_macro(true);
          inst.get_placement_halo_rect().set_rect(65600, 135600, 174400, 194545);
          inst.get_routing_halo_rect().set_rect(80000, 150000, 160000, 180145);
        }
      }
    };
    passed = check(runCase(directory + "/perim_macro_m4_obs_spacing", tech, defaultEightPads(), kStdRing4um, perim_stripes, kStdConnect, "",
                           {{"top_mem", "PERIM_MEM_BLOCK", 80000, 150000, "N"}}, set_perim_halo),
                   "Run top-perimeter macro M4 POLYGON OBS SPACING 0.150 crossing case")
             && passed;
    const auto obs_pieces = subtractPinsFromObstruction(macro_body, own_m4_pins);
    int32_t top_channel_m4_stripes = 0;
    int32_t top_channel_v45_vias = 0;
    for (auto seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.is_line() && seg.get_layer_name() == "M4") {
        const PlanarRect r = wireRect(seg);
        if (r.get_ur_x() > macro_body.get_ll_x() && r.get_ll_x() < macro_body.get_ur_x() && r.get_ll_y() >= macro_body.get_ur_y()) {
          ++top_channel_m4_stripes;
          passed = check(r.get_ll_y() >= macro_body.get_ur_y() + 150,
                         "Top-perimeter M4 stripe must start/trim at least 150 DBU above macro M4 OBS")
                   && passed;
        }
      } else if (seg.get_type() == PGSegmentType::kVia && !seg.is_macro_pin_via()) {
        for (const auto& vs : viaLayerShapes(seg, true)) {
          if (vs.get_layer_name() != "M4") {
            continue;
          }
          if (vs.get_ur_x() > macro_body.get_ll_x() && vs.get_ll_x() < macro_body.get_ur_x() && vs.get_ll_y() >= macro_body.get_ur_y()
              && vs.get_ur_y() <= 195000) {
            ++top_channel_v45_vias;
          }
          for (const auto& piece : obs_pieces) {
            passed = check(!rectsConflictWithSpacing(vs, piece, 150),
                           "Non-pin M4 via enclosure must honor macro M4 POLYGON OBS SPACING 0.150")
                     && passed;
          }
        }
      }
    }
    passed = check(top_channel_m4_stripes >= 4 && top_channel_v45_vias >= 4,
                   "Top-perimeter channel above macro must retain M4 stripes and M4/M5 crossing vias")
             && passed;
    cleanupFixture();
  }
  return passed;
}

bool testNoRingExactParity(const std::string& directory)
{
  const std::string no_ring_stripes = R"([
    {"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 0.5},
    {"routing_layer_name": "M5", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 0.5}
  ])";
  bool passed = check(runCase(directory + "/no_ring_parity", {}, defaultEightPads(), "[]", no_ring_stripes, kStdConnect), "Run no-ring parity case");
  const std::string rpt = readReportText();
  passed = check(rpt.find("[ring_ports: DBU]") == std::string::npos && rpt.find("Unresolved ports: 0") != std::string::npos,
                 "No-ring mode does not enter ring planner and resolves all 8 ports")
           && passed;
  const auto summary = summarizePadIoWires();
  for (const char* pad : {"pad_b_vdd", "pad_b_vss", "pad_t_vdd", "pad_t_vss"}) {
    const auto& s = summary.at(pad);
    passed = check(s.cnt("M4") >= 1 && s.wid("M4") == s.cnt("M4") * 1000,
                   std::string("No-ring Bottom/Top pad ") + pad + " preserves legacy 1um M4 extensions")
             && passed;
  }
  for (const char* pad : {"pad_l_vdd", "pad_l_vss", "pad_r_vdd", "pad_r_vss"}) {
    const auto& s = summary.at(pad);
    passed = check(s.totalCount() >= 1 && s.cnt("M5") == 0, std::string("No-ring Left/Right pad ") + pad + " preserves legacy routing") && passed;
  }
  cleanupFixture();
  return passed;
}

bool testOpportunisticVssFillerRingConnect(const std::string& directory)
{
  auto pads = defaultEightPads();
  // Core is [45..195 um]; with core_offset_micron=4.0, 2x4um+2um ring spans [31..209 um].
  // Add one in-projection generated VSS filler pad (160..190 um, facing the Bottom VSS ring)
  // and one corner-margin outside-projection generated VSS filler pad (0..30 um < 31 um).
  pads.push_back({"IO_FILL_VSS_bottom_in", "PAD_GND_WIDE", 160000, 0, "N"});
  pads.push_back({"IO_FILL_VSS_bottom_corner", "PAD_GND_WIDE", 0, 0, "N"});

  const std::string core_offset_ring = R"([{
    "layers": [
      {"routing_layer_name": "M4", "width_micron": 4.0, "spacing_micron": 2.0},
      {"routing_layer_name": "M5", "width_micron": 4.0, "spacing_micron": 2.0}
    ], "core_offset_micron": 4.0, "nets": ["VDD", "VSS"]
  }])";
  const auto mark_generated_fillers = [](PGIOCoreConnectConfig&) {
    for (auto& inst : FPDM.getDatabase().get_instance_list()) {
      if (inst.get_name().starts_with("IO_FILL_VSS_")) {
        inst.set_from_netlist(false);
      }
    }
  };

  bool passed = check(runCase(directory + "/vss_filler_ring", {}, pads, core_offset_ring, kStdStripes, kStdConnect, "", {}, mark_generated_fillers),
                      "Run opportunistic VSS filler ring case");

  const std::string rpt = readReportText();
  passed = check(rpt.find("Unresolved ports: 0") != std::string::npos,
                 "Outside-projection IO_FILL_VSS_bottom_corner must not trigger fail_on_unresolved in ring mode")
           && passed;
  const auto summary = summarizePadIoWires();
  passed = check(summary.at("IO_FILL_VSS_bottom_in").cnt("M4") >= 4 && summary.at("IO_FILL_VSS_bottom_in").cnt("M5") == 0,
                 "In-projection IO_FILL_VSS_bottom_in must connect directly on M4 to the VSS ring")
           && passed;
  passed = check(summary.at("IO_FILL_VSS_bottom_corner").totalCount() == 0,
                 "Corner-margin IO_FILL_VSS_bottom_corner outside ring projection must emit 0 IO wires")
           && passed;
  passed = check(verifyAllIoWiresHaveContainedRingVias(), "All active + VSS-filler ring wires must land cleanly") && passed;
  cleanupFixture();

  // Also verify ringless mesh mode: IO_FILL_VSS_bottom_corner (10..40 um) is outside Core [45..195 um],
  // must skip gracefully under fail_on_unresolved=true while IO_FILL_VSS_bottom_in connects to M4 stripes.
  auto mesh_pads = defaultEightPads();
  mesh_pads.push_back({"IO_FILL_VSS_bottom_in", "PAD_GND_WIDE", 160000, 0, "N"});
  mesh_pads.push_back({"IO_FILL_VSS_bottom_corner", "PAD_GND_WIDE", 10000, 0, "N"});
  const std::string no_ring_stripes = R"([
    {"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 0.5},
    {"routing_layer_name": "M5", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 0.5}
  ])";
  passed = check(runCase(directory + "/vss_filler_mesh", {}, mesh_pads, "[]", no_ring_stripes, kStdConnect, "", {}, mark_generated_fillers),
                 "Run opportunistic VSS filler mesh case")
           && passed;
  passed = check(readReportText().find("Unresolved ports: 0") != std::string::npos,
                 "Outside-core IO_FILL_VSS_bottom_corner must not trigger fail_on_unresolved in mesh mode")
           && passed;
  const auto mesh_summary = summarizePadIoWires();
  passed = check(mesh_summary.at("IO_FILL_VSS_bottom_in").cnt("M4") >= 1 && mesh_summary.at("IO_FILL_VSS_bottom_corner").totalCount() == 0,
                 "Mesh mode connects in-core IO_FILL_VSS_bottom_in and skips corner-margin IO_FILL_VSS_bottom_corner")
           && passed;
  cleanupFixture();
  return passed;
}

bool testBatch1PDNRegressions(const std::string& directory)
{
  bool passed = true;

  // 1. PGGeometryIndex::clear(..., reject_touch_at_zero=true) must reject opposite-net edge/corner-touching shorts at spacing == 0.
  {
    PGGeometryIndex geom(1000);
    geom.add("M4", PlanarRect(0, 0, 100, 100), 1);
    passed = check(!geom.clear("M4", PlanarRect(100, 0, 200, 100), 2, 0, nullptr, -1, nullptr, true),
                   "PGGeometryIndex::clear(reject_touch_at_zero=true) must flag opposite-net edge-touching short")
             && passed;
    passed = check(!geom.clear("M4", PlanarRect(100, 100, 200, 200), 2, 0, nullptr, -1, nullptr, true),
                   "PGGeometryIndex::clear(reject_touch_at_zero=true) must flag opposite-net corner-touching short")
             && passed;
    passed = check(geom.clear("M4", PlanarRect(100, 0, 200, 100), 1, 0, nullptr, -1, nullptr, true),
                   "PGGeometryIndex::clear(reject_touch_at_zero=true) must allow same-net edge abutment")
             && passed;
    passed = check(geom.clear("M4", PlanarRect(101, 0, 200, 100), 2, 0, nullptr, -1, nullptr, true),
                   "PGGeometryIndex::clear(reject_touch_at_zero=true) must allow strictly separated opposite-net shapes")
             && passed;
  }

  // 2. Explicit OBS SPACING must be honored in no-ring IO-to-mesh mode (not gated behind ring_targets != nullptr).
  {
    TechStackSpec tech;
    tech.add_spaced_obs_blocker = true;
    const PlanarRect obs_rect(21000, 83000, 23000, 87000);
    const std::string no_ring_stripes = R"([
      {"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 0.5},
      {"routing_layer_name": "M5", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 0.5}
    ])";
    passed = check(runCase(directory + "/no_ring_explicit_obs_spacing", tech, defaultEightPads(), "[]", no_ring_stripes, kStdConnect,
                           R"(, "pin_layers": ["M3"])", {{"blk_m3", "SPACED_BLOCKER", 21000, 83000, "N"}}),
                   "Run no-ring explicit OBS spacing case")
             && passed;
    for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.get_type() == PGSegmentType::kIoWire && seg.get_layer_name() == "M3") {
        passed = check(!rectsConflictWithSpacing(wireRect(seg), obs_rect, 2000),
                       "No-ring M3 IO wire must honor explicit 2.0um OBS SPACING")
                 && passed;
      }
    }
    cleanupFixture();
  }

  // 3. Single-net ring (VDD only) must still allow optional IO_FILL_VSS_* fillers to connect to VSS core stripes.
  {
    auto pads = defaultEightPads();
    pads.push_back({"IO_FILL_VSS_bottom_in", "PAD_GND_WIDE", 160000, 0, "N"});
    const std::string vdd_only_ring = R"([{
      "layers": [
        {"routing_layer_name": "M4", "width_micron": 4.0, "spacing_micron": 2.0},
        {"routing_layer_name": "M5", "width_micron": 4.0, "spacing_micron": 2.0}
      ], "core_offset_micron": 4.0, "nets": ["VDD"]
    }])";
    const auto mark_generated_fillers = [](PGIOCoreConnectConfig&) {
      for (auto& inst : FPDM.getDatabase().get_instance_list()) {
        if (inst.get_name().starts_with("IO_FILL_VSS_")) {
          inst.set_from_netlist(false);
        }
      }
    };
    passed = check(runCase(directory + "/vss_filler_single_net_ring", {}, pads, vdd_only_ring, kStdStripes, kStdConnect, "", {}, mark_generated_fillers),
                   "Run single-net VDD ring with VSS filler case")
             && passed;
    passed = check(readReportText().find("Unresolved ports: 0") != std::string::npos,
                   "Single-net VDD ring must resolve all mandatory VDD and VSS pads")
             && passed;
    const auto summary = summarizePadIoWires();
    passed = check(summary.at("IO_FILL_VSS_bottom_in").cnt("M4") >= 1,
                   "Single-net VDD ring must still connect IO_FILL_VSS_bottom_in to VSS core mesh stripes")
             && passed;

    // 4. getRetainedRoutingObstacles must filter replaced SPECIALNETS while retaining preserved ones.
    const auto m4 = eccdb::TechRoutingLayerId{fixture->technology.findLayer("M4").entity()};
    auto add_special_wire = [&](const std::string& net_name, int32_t x) {
      auto net = fixture->design.netlistStorage().findSpecialNet(net_name);
      if (!net) net = eccdb::ConnectivityService{fixture->context}.createNet({.name = net_name}, true);
      eccdb::RoutingService routing{fixture->context};
      const auto wire = routing.createWire({.net = net});
      static_cast<void>(routing.createShape(
          wire, {.wire = wire, .layer = m4, .flags = eccdb::DesignWirePathFlag::kHasWidth,
                 .geometry = eccdb::DesignRouteSegment{.begin = {.position = {x, 60000}}, .end = {.position = {x, 80000}}}},
          eccdb::DesignRouteShapeAttributes{.width = 1000}));
    };
    add_special_wire("VDD", 70000);
    add_special_wire("AUX_PRESERVED", 75000);
    const auto filtered = FPI.getRetainedRoutingObstacles({"VDD"});
    const bool has_vdd = std::any_of(filtered.begin(), filtered.end(), [](const RetainedObstacle& o) { return o.net_name == "VDD"; });
    const bool has_aux = std::any_of(filtered.begin(), filtered.end(), [](const RetainedObstacle& o) { return o.net_name == "AUX_PRESERVED"; });
    passed = check(!has_vdd && has_aux,
                   "getRetainedRoutingObstacles must exclude replaced SPECIALNETS (VDD) and keep preserved ones (AUX_PRESERVED)")
             && passed;
    cleanupFixture();
  }

  return passed;
}

bool testIORing(const std::string& directory)
{
  bool passed = true;
  passed = testStandardStackUnifiedSingleLayer(directory) && passed;
  passed = testFlippedStackAndUpperPinDownward(directory) && passed;
  passed = testNonAdjacentNarrowIntermediateMaxWidth(directory) && passed;
  passed = testStepUpOnPinPartialObsAndMarginFallback(directory) && passed;
  passed = testDisjointPinsMinContactsAndCombinedQuotas(directory) && passed;
  passed = testAllowBridgeFalseAndExplicitObsSpacing(directory) && passed;
  passed = testNoRingExactParity(directory) && passed;
  passed = testOpportunisticVssFillerRingConnect(directory) && passed;
  passed = testBatch1PDNRegressions(directory) && passed;
  return passed;
}

}  // namespace io_ring_tests

}  // namespace

bool testPDNRing(const std::string& directory)
{
  bool passed = true;
  passed = testDualLayerRingGeometryAndDEFExport(directory) && passed;
  passed = testRingOnlyPowerPloc(directory) && passed;
  passed = testSingleLayerRingAndViaFreeReject(directory) && passed;
  passed = testSameLayerForeignRingCrossingRejected(directory) && passed;
  passed = testPadOffsetAndIOCoreRingConnect(directory) && passed;
  passed = testRingFailFastGuards(directory) && passed;
  passed = testMultiRingAndExtendToBoundary(directory) && passed;
  passed = io_ring_tests::testIORing(directory) && passed;
  return passed;
}

}  // namespace ifp
