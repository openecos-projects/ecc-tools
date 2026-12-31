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
#include "FIModel.hpp"
#include "FIRow.hpp"
#include "FillerInserter.hpp"
#include "MJInterface.hpp"
#include "idm.h"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void testFillerSelection()
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  const auto data = std::filesystem::path(__FILE__).parent_path() / "data";
  const auto output = std::filesystem::temp_directory_path() / ("test_imj_filler_" + std::to_string(getpid()));
  dmInst->reset();
  require(dmInst->readLef(std::vector<std::string>{(data / "filler.lef").string()}, true), "read filler LEF");
  require(dmInst->readDef((data / "filler.def.in").string()), "read filler DEF");
  MJI.initMJ({{"-temp_directory_path", output.string()}});

  auto* layout = dmInst->get_idb_layout();
  auto* corner = layout->get_cell_master_list()->find_cell_master("IO_CORNER");
  require(corner->is_endcap() && corner->get_site()->is_pad_site(), "fixture must model an IO endcap");
  const auto stats = MJI.insertFiller({});
  require(stats.inserted == 4 && stats.unfilled_sites == 0 && stats.short_gaps == 0 && stats.inserted_area_dbu2 > 0, "published filler actions");
  auto* instances = dmInst->get_idb_design()->get_instance_list();
  std::map<std::string, int> counts;
  for (auto* instance : instances->get_instance_list()) {
    counts[instance->get_cell_master()->get_name()]++;
  }
  require(counts == std::map<std::string, int>{{"IO_CORNER", 1}, {"PG_FILL4", 1}, {"FILL1", 3}}, "automatic filler masters");
  auto* original_corner = instances->find_instance("corner");
  require(original_corner->get_status() == idb::IdbPlacementStatus::kFixed && original_corner->get_coordinate()->get_x() == 15000
              && original_corner->get_coordinate()->get_y() == 15000,
          "existing IO corner changed");

  // An explicit list must not turn any ENDCAP subclass into a core filler.
  for (auto type : {idb::CellMasterType::kEndcap, idb::CellMasterType::kEndcapPre, idb::CellMasterType::kEndcapPost,
                    idb::CellMasterType::kEndcapTopLeft, idb::CellMasterType::kEndcapTopRight, idb::CellMasterType::kEndcapBottomLeft,
                    idb::CellMasterType::kEndcapBottomRight}) {
    corner->set_type(type);
    bool rejected = false;
    try {
      MJI.insertFiller({{"-filler", std::string("IO_CORNER")}});
    } catch (const std::runtime_error& error) {
      rejected = std::string(error.what()).find("The master is not a core filler: IO_CORNER") != std::string::npos;
      imj::FillerInserter::destroyInst();
    }
    require(rejected, "explicit ENDCAP filler must be rejected before width validation");
    require(instances->get_instance_list().size() == 5, "rejected filler mutated instances");
  }
  imj::MJInterface::destroyInst();
  dmInst->reset();
  std::filesystem::remove_all(output);
}

// IMJ-03: 100k+ post-filler cell scaling & 0-overlap legality verification across 4,000 fragmented sub-rows.
void testLargeScaleFillerScaling()
{
  const auto work_dir = std::filesystem::temp_directory_path() / ("test_imj_filler_scale_" + std::to_string(getpid()));
  std::filesystem::create_directories(work_dir);
  const auto lef_path = work_dir / "scale.lef";
  const auto def_path = work_dir / "scale.def";

  {
    std::ofstream lef_out(lef_path);
    require(lef_out.is_open(), "write scale.lef");
    lef_out << R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M1
SITE CoreSite
  CLASS CORE ;
  SIZE 0.2 BY 1.0 ;
  SYMMETRY X Y ;
END CoreSite
MACRO STD_CELL2
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 0.4 BY 1.0 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
END STD_CELL2
MACRO FILL1
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 0.2 BY 1.0 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
END FILL1
MACRO FILL2
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 0.4 BY 1.0 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
END FILL2
MACRO FILL4
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 0.8 BY 1.0 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
END FILL4
END LIBRARY
)";
  }

  // 500 Y-bands x 8 disjoint X sub-rows = 4,000 fragmented rows; each sub-row has 100 sites (width 20,000 DBU).
  // Total capacity = 400,000 sites. Place 8 STD_CELL2 (2 sites each) per sub-row = 32,000 std cells (64,000 sites),
  // leaving 336,000 sites arranged in 1, 2, 3, and 7-site gaps -> ~120,000 inserted fillers (> 150,000 total cells!).
  constexpr int32_t kYBands = 500;
  constexpr int32_t kXSegs = 8;
  constexpr int32_t kSitesPerSeg = 100;
  constexpr int32_t kSiteW = 200;
  constexpr int32_t kRowH = 1000;
  constexpr int32_t kSegPitchX = 24000;
  const std::array<int32_t, 8> placed_site_offsets = {1, 6, 12, 21, 35, 50, 68, 85};

  {
    std::ofstream def_out(def_path);
    require(def_out.is_open(), "write scale.def");
    def_out << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN filler_scale_100k ;\n"
            << "UNITS DISTANCE MICRONS 1000 ;\n"
            << "DIEAREA ( 0 0 ) ( " << (kXSegs * kSegPitchX) << " " << (kYBands * kRowH + 2000) << " ) ;\n";
    int32_t row_id = 0;
    for (int32_t yb = 0; yb < kYBands; ++yb) {
      const char* orient = (yb % 2 == 0) ? "N" : "FS";
      const int32_t y = yb * kRowH;
      for (int32_t xs = 0; xs < kXSegs; ++xs) {
        const int32_t x = xs * kSegPitchX;
        def_out << "ROW core_row_" << row_id++ << " CoreSite " << x << " " << y << " " << orient
                << " DO " << kSitesPerSeg << " BY 1 STEP " << kSiteW << " 0 ;\n";
      }
    }
    const int32_t num_std = kYBands * kXSegs * static_cast<int32_t>(placed_site_offsets.size());
    def_out << "COMPONENTS " << num_std << " ;\n";
    int32_t inst_id = 0;
    for (int32_t yb = 0; yb < kYBands; ++yb) {
      const char* orient = (yb % 2 == 0) ? "N" : "FS";
      const int32_t y = yb * kRowH;
      for (int32_t xs = 0; xs < kXSegs; ++xs) {
        const int32_t base_x = xs * kSegPitchX;
        for (int32_t off : placed_site_offsets) {
          def_out << "- c_" << inst_id++ << " STD_CELL2 + PLACED ( " << (base_x + off * kSiteW) << " " << y << " ) "
                  << orient << " ;\n";
        }
      }
    }
    def_out << "END COMPONENTS\nPINS 0 ;\nEND PINS\nNETS 0 ;\nEND NETS\nEND DESIGN\n";
  }

  dmInst->reset();
  require(dmInst->readLef(std::vector<std::string>{lef_path.string()}, true), "read scale.lef");
  require(dmInst->readDef(def_path.string()), "read scale.def");
  MJI.initMJ({{"-temp_directory_path", (work_dir / "mj_tmp").string()}});

  const auto t0 = std::chrono::steady_clock::now();
  const auto stats = MJI.insertFiller({});
  const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  require(stats.inserted >= 100000, "expected >= 100k inserted fillers, got " + std::to_string(stats.inserted));
  require(stats.unfilled_sites == 0 && stats.short_gaps == 0, "expected 0 unfilled sites and 0 short gaps");
  require(elapsed_s < 5.0, "100k+ cell filler insertion took too long: " + std::to_string(elapsed_s) + "s");

  // Verify 0 overlaps and 100% exact sub-row site coverage across all > 130,000 instances.
  auto* instances = dmInst->get_idb_design()->get_instance_list();
  struct PlacedSpan
  {
    int32_t y;
    int32_t x0;
    int32_t x1;
  };
  std::vector<PlacedSpan> spans;
  spans.reserve(instances->get_instance_list().size());
  int64_t total_width = 0;
  for (idb::IdbInstance* inst : instances->get_instance_list()) {
    const int32_t x0 = inst->get_coordinate()->get_x();
    const int32_t y0 = inst->get_coordinate()->get_y();
    const int32_t w = static_cast<int32_t>(inst->get_cell_master()->get_width());
    const int32_t h = static_cast<int32_t>(inst->get_cell_master()->get_height());
    require(w > 0 && (w % kSiteW == 0) && h == kRowH, "unexpected cell dimensions");
    spans.push_back({y0, x0, x0 + w});
    total_width += w;
  }
  require(total_width == int64_t{kYBands} * kXSegs * kSitesPerSeg * kSiteW, "total row width coverage mismatch");
  std::sort(spans.begin(), spans.end(), [](const PlacedSpan& a, const PlacedSpan& b) {
    return a.y != b.y ? a.y < b.y : a.x0 < b.x0;
  });
  for (size_t i = 1; i < spans.size(); ++i) {
    if (spans[i].y == spans[i - 1].y) {
      require(spans[i].x0 >= spans[i - 1].x1, "detected horizontal cell overlap after filler insertion");
    }
  }

  std::cout << "PASS: testLargeScaleFillerScaling inserted=" << stats.inserted
            << " total_insts=" << spans.size() << " in " << elapsed_s << "s (0 overlaps)\n";
  imj::MJInterface::destroyInst();
  dmInst->reset();
  std::filesystem::remove_all(work_dir);
}

// Oracle A1: Auto-discovery excludes WELLTAP, disguised TAP, DECAP/FILLCAP, and interior-metal/OBS cells.
void testAutoDiscoveryExcludesTapAndDecapAndInteriorMetal()
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  const auto work_dir = std::filesystem::temp_directory_path() / ("test_imj_filler_filter_" + std::to_string(getpid()));
  std::filesystem::remove_all(work_dir);
  std::filesystem::create_directories(work_dir);
  const auto lef_path = work_dir / "filter.lef";
  const auto def_path = work_dir / "filter.def";

  {
    std::ofstream lef(lef_path);
    require(lef.is_open(), "write filter.lef");
    lef << R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M1
SITE CoreSite
  CLASS CORE ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
END CoreSite
MACRO SPACER1
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 1 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
END SPACER1
MACRO SPACER2
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 2 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
      RECT 0 0 2 0.1 ;
    END
  END VSS
END SPACER2
MACRO WELLTAP_CELL
  CLASS CORE WELLTAP ;
  ORIGIN 0 0 ;
  SIZE 2 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
      RECT 0 0 2 0.1 ;
    END
  END VSS
END WELLTAP_CELL
MACRO TAP_PG_CELL
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 2 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
      RECT 0 0 2 0.1 ;
    END
  END VSS
END TAP_PG_CELL
MACRO DECAP_OBS_CELL
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 4 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
      RECT 0 0 4 0.1 ;
    END
  END VSS
  OBS
    LAYER M1 ;
      RECT 0.2 0.3 3.8 0.7 ;
  END
END DECAP_OBS_CELL
MACRO GEN_PG_OBS4
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 4 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
      RECT 0 0 4 0.1 ;
    END
  END VSS
  OBS
    LAYER M1 ;
      RECT 0.2 0.3 3.8 0.7 ;
  END
END GEN_PG_OBS4
MACRO STUB_PG_CELL
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 2 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
      RECT 0.05 0.4 0.2 1.0 ;
    END
  END VDD
END STUB_PG_CELL
END LIBRARY
)";
  }
  {
    std::ofstream def(def_path);
    require(def.is_open(), "write filter.def");
    def << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN filler_filter_test ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 4000 ) ;
ROW core_row CoreSite 0 0 N DO 7 BY 1 STEP 1000 0 ;
COMPONENTS 0 ;
END COMPONENTS
PINS 0 ;
END PINS
NETS 0 ;
END NETS
END DESIGN
)";
  }

  dmInst->reset();
  require(dmInst->readLef(std::vector<std::string>{lef_path.string()}, true), "read filter.lef");
  require(dmInst->readDef(def_path.string()), "read filter.def");
  MJI.initMJ({{"-temp_directory_path", (work_dir / "mj").string()}});

  const auto stats = MJI.insertFiller({});
  require(stats.unfilled_sites == 0, "expected 0 unfilled sites");
  std::map<std::string, int> counts;
  for (idb::IdbInstance* inst : dmInst->get_idb_design()->get_instance_list()->get_instance_list()) {
    counts[inst->get_cell_master()->get_name()]++;
  }
  require(counts == (std::map<std::string, int>{{"SPACER2", 3}, {"SPACER1", 1}}),
          "auto-discovery admitted unsafe non-spacer/tap/decap/OBS cell; counts mismatch");

  for (const char* bad_tap_cstr : {"WELLTAP_CELL", "TAP_PG_CELL"}) {
    const std::string bad_tap(bad_tap_cstr);
    bool rejected = false;
    try {
      MJI.insertFiller({{"-filler", bad_tap}});
    } catch (const std::runtime_error& err) {
      rejected = std::string(err.what()).find("The master is not a core filler") != std::string::npos;
      imj::FillerInserter::destroyInst();
    }
    require(rejected, "explicit tap master must be rejected: " + bad_tap);
  }

  imj::MJInterface::destroyInst();
  dmInst->reset();
  std::filesystem::remove_all(work_dir);
  std::cout << "PASS: testAutoDiscoveryExcludesTapAndDecapAndInteriorMetal\n";
}

// Oracle A2: Decap/metal-bearing explicit fillers respect routed M1/V1, routing blockages,
// neighbor edge-stub spacing, bind PG pins to SPECIALNETS, and safely fall back to spacers.
void testDecapDrcSafetyAndFallback()
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  const auto work_dir = std::filesystem::temp_directory_path() / ("test_imj_decap_drc_" + std::to_string(getpid()));
  std::filesystem::remove_all(work_dir);
  std::filesystem::create_directories(work_dir);
  const auto lef_path = work_dir / "decap.lef";
  const auto def_path = work_dir / "decap.def";

  {
    std::ofstream lef(lef_path);
    require(lef.is_open(), "write decap.lef");
    lef << R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.1 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M2
SITE CoreSite
  CLASS CORE ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
END CoreSite
MACRO FILL1
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 1 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
END FILL1
MACRO DECAP4
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 4 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
      RECT 0 0 4 0.1 ;
    END
  END VSS
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
      RECT 0 0.9 4 1.0 ;
      RECT 0.03 0.55 0.15 0.95 ;
    END
  END VDD
  OBS
    LAYER M1 ;
      RECT 0.2 0.3 3.8 0.7 ;
    LAYER V1 ;
      RECT 1.5 0.45 1.65 0.55 ;
  END
END DECAP4
END LIBRARY
)";
  }
  {
    std::ofstream def(def_path);
    require(def.is_open(), "write decap.def");
    // 20 sites: x = 0..20000
    // [0..4000): clean -> DECAP4 legal!
    // [4000..8000): routed M1 signal wire at (5000 500)-(6000 500) -> DECAP4 conflicts with OBS M1 -> fallback FILL1!
    // [8000..12000): routing blockage LAYER M1 at (9000 350)(10000 650) -> DECAP4 conflicts -> fallback FILL1!
    // [12000..16000): routed M1 signal wire at (11960 600)-(11960 800) (40 DBU left of x=12000; DECAP4 VDD stub at +30 DBU => 70 DBU < 100 DBU M1 spacing!) -> DECAP4 rejected at x=12000!
    // [16000..20000): clean -> DECAP4 legal at x=16000!
    def << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN decap_drc_test ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 22000 4000 ) ;
ROW core_row CoreSite 0 0 N DO 20 BY 1 STEP 1000 0 ;
COMPONENTS 0 ;
END COMPONENTS
PINS 0 ;
END PINS
BLOCKAGES 1 ;
- LAYER M1
  RECT ( 9000 350 ) ( 10000 650 ) ;
END BLOCKAGES
SPECIALNETS 2 ;
- VDD + USE POWER + ROUTED M1 100 ( 0 950 ) ( 20000 950 ) ;
- VSS + USE GROUND + ROUTED M1 100 ( 0 50 ) ( 20000 50 ) ;
END SPECIALNETS
NETS 2 ;
- sig_m1
  + USE SIGNAL
  + ROUTED M1 ( 5000 500 ) ( 6000 500 ) ;
- sig_edge
  + USE SIGNAL
  + ROUTED M1 ( 11920 600 ) ( 11920 800 ) ;
END NETS
END DESIGN
)";
  }

  dmInst->reset();
  require(dmInst->readLef(std::vector<std::string>{lef_path.string()}, true), "read decap.lef");
  require(dmInst->readDef(def_path.string()), "read decap.def");
  MJI.initMJ({{"-temp_directory_path", (work_dir / "mj").string()}});

  const auto stats = MJI.insertFiller({{"-filler", std::string("DECAP4 FILL1")}});
  require(stats.unfilled_sites == 0, "expected 0 unfilled sites with decap fallback");

  idb::IdbDesign* design = dmInst->get_idb_design();
  bool has_decap_at_0 = false;
  bool has_decap_after_edge = false;
  int decap_count = 0;
  for (idb::IdbInstance* inst : design->get_instance_list()->get_instance_list()) {
    const std::string mname = inst->get_cell_master()->get_name();
    const int32_t x = inst->get_coordinate()->get_x();
    if (mname == "DECAP4") {
      ++decap_count;
      // [x..x+4000) must never overlap M1 signal wire [4950..6050], M1 blockage [9000..10000],
      // or violate M1 spacing against sig_edge [11870..11970] (DECAP4 VDD stub starts at x+30).
      require(x + 4000 <= 4850 || x >= 6150, "DECAP4 placed over routed M1 signal wire at x=" + std::to_string(x));
      require(x + 4000 <= 8900 || x >= 10100, "DECAP4 placed over M1 routing blockage at x=" + std::to_string(x));
      require(x != 12000, "DECAP4 placed violating M1 spacing to adjacent signal wire at x=12000");
      if (x == 0) {
        has_decap_at_0 = true;
      }
      if (x >= 13000) {
        has_decap_after_edge = true;
      }
      // Verify PG pins bound to SPECIALNETS VDD/VSS.
      idb::IdbPin* vdd_pin = inst->get_pin("VDD");
      idb::IdbPin* vss_pin = inst->get_pin("VSS");
      require(vdd_pin != nullptr && vdd_pin->get_special_net() != nullptr
                  && vdd_pin->get_special_net()->get_net_name() == "VDD",
              "DECAP4 VDD pin not connected to SPECIALNETS VDD");
      require(vss_pin != nullptr && vss_pin->get_special_net() != nullptr
                  && vss_pin->get_special_net()->get_net_name() == "VSS",
              "DECAP4 VSS pin not connected to SPECIALNETS VSS");
    }
  }
  require(has_decap_at_0 && has_decap_after_edge && decap_count >= 2,
          "expected DECAP4 in clean spans (x=0 and x>=13000), got count=" + std::to_string(decap_count));

  // Also verify decap-only pass advances past DRC-blocked sites and fills subsequent clean spans.
  MJI.destroyMJ();
  dmInst->reset();
  require(dmInst->readLef(std::vector<std::string>{lef_path.string()}, true), "re-read decap.lef");
  require(dmInst->readDef(def_path.string()), "re-read decap.def");
  MJI.initMJ({{"-temp_directory_path", (work_dir / "mj2").string()}});
  const auto decap_only_stats = MJI.insertFiller({{"-filler", std::string("DECAP4")}});
  require(decap_only_stats.unfilled_sites > 0, "expected DRC-blocked sites left unfilled in decap-only pass");
  int decap_only_count = 0;
  bool decap_only_after_edge = false;
  for (idb::IdbInstance* inst : dmInst->get_idb_design()->get_instance_list()->get_instance_list()) {
    if (inst->get_cell_master()->get_name() == "DECAP4") {
      ++decap_only_count;
      const int32_t x = inst->get_coordinate()->get_x();
      require(x + 4000 <= 4850 || x >= 6150, "decap-only overlapped M1 wire");
      require(x + 4000 <= 8900 || x >= 10100, "decap-only overlapped M1 blockage");
      require(x != 12000, "decap-only violated edge spacing");
      if (x >= 13000) {
        decap_only_after_edge = true;
      }
    }
  }
  require(decap_only_count >= 2 && decap_only_after_edge,
          "expected decap-only pass to skip blocked sites and place DECAP4 after x=13000");
  const auto spacer_pass_stats = MJI.insertFiller({{"-filler", std::string("FILL1")}});
  require(spacer_pass_stats.unfilled_sites == 0, "expected second spacer pass to fill all remaining sites");

  MJI.destroyMJ();
  dmInst->reset();
  std::filesystem::remove_all(work_dir);
  std::cout << "PASS: testDecapDrcSafetyAndFallback (decap_count=" << decap_count
            << ", decap_only_count=" << decap_only_count << ")\n";
}

// Oracle A3: Component HALO, placement blockages, FENCE regions, site/height/symmetry matching.
void testHaloFenceSiteHeightSymmetryRespect()
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  const auto work_dir = std::filesystem::temp_directory_path() / ("test_imj_halo_sym_" + std::to_string(getpid()));
  std::filesystem::remove_all(work_dir);
  std::filesystem::create_directories(work_dir);
  const auto lef_path = work_dir / "halo_sym.lef";
  const auto def_path = work_dir / "halo_sym.def";

  {
    std::ofstream lef(lef_path);
    require(lef.is_open(), "write halo_sym.lef");
    lef << R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M1
SITE CoreSite
  CLASS CORE ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
END CoreSite
SITE AltSite
  CLASS CORE ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
END AltSite
MACRO BLK_MACRO
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 2 BY 1 ;
END BLK_MACRO
MACRO ASYM_FILL2
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 2 BY 1 ;
  SITE CoreSite ;
  SYMMETRY Y ;
END ASYM_FILL2
MACRO TALL_FILL2
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 2 BY 2 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
END TALL_FILL2
MACRO ALT_FILL2
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 2 BY 1 ;
  SITE AltSite ;
  SYMMETRY X Y ;
END ALT_FILL2
MACRO SYM_FILL1
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 1 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
END SYM_FILL1
END LIBRARY
)";
  }
  {
    std::ofstream def(def_path);
    require(def.is_open(), "write halo_sym.def");
    // Row 0 (y=0, orient N): 10 sites [0..10000).
    //   - Macro at [2000..4000) with + HALO 1000 0 1000 0 => blocks [1000..5000)!
    //   - PLACEMENT blockage at [6000..7000).
    //   - FENCE region at [8000..9000).
    //   Free sites on Row 0: {0}, {5}, {7}, {9} -> 4 sites.
    // Row 1 (y=1000, orient FS): 4 sites [0..4000).
    //   - ASYM_FILL2 has SYMMETRY Y only (illegal on FS!) -> MUST use SYM_FILL1 on Row 1!
    def << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN halo_sym_test ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 12000 4000 ) ;
ROW row_0 CoreSite 0 0 N DO 10 BY 1 STEP 1000 0 ;
ROW row_1 CoreSite 0 1000 FS DO 4 BY 1 STEP 1000 0 ;
COMPONENTS 1 ;
- u_macro BLK_MACRO + FIXED ( 2000 0 ) N + HALO 1000 0 1000 0 ;
END COMPONENTS
PINS 0 ;
END PINS
BLOCKAGES 1 ;
- PLACEMENT
  RECT ( 6000 0 ) ( 7000 1000 ) ;
END BLOCKAGES
REGIONS 1 ;
- fence_zone ( 8000 0 ) ( 9000 1000 ) + TYPE FENCE ;
END REGIONS
NETS 0 ;
END NETS
END DESIGN
)";
  }

  dmInst->reset();
  require(dmInst->readLef(std::vector<std::string>{lef_path.string()}, true), "read halo_sym.lef");
  require(dmInst->readDef(def_path.string()), "read halo_sym.def");
  MJI.initMJ({{"-temp_directory_path", (work_dir / "mj").string()}});

  const auto stats = MJI.insertFiller({});
  require(stats.unfilled_sites == 0, "expected 0 unfilled legal sites");

  int row0_fillers = 0;
  int row1_fillers = 0;
  for (idb::IdbInstance* inst : dmInst->get_idb_design()->get_instance_list()->get_instance_list()) {
    if (inst->get_name() == "u_macro") {
      continue;
    }
    const std::string mname = inst->get_cell_master()->get_name();
    const int32_t x0 = inst->get_coordinate()->get_x();
    const int32_t y0 = inst->get_coordinate()->get_y();
    const int32_t x1 = x0 + static_cast<int32_t>(inst->get_cell_master()->get_width());
    require(mname != "TALL_FILL2", "double-height filler must not be placed in single-height row");
    require(mname != "ALT_FILL2", "wrong-site filler must not be placed in CoreSite row");
    if (y0 == 0) {
      ++row0_fillers;
      require(x1 <= 1000 || x0 >= 5000, "filler invaded macro HALO [1000..5000) at x=" + std::to_string(x0));
      require(x1 <= 6000 || x0 >= 7000, "filler invaded placement blockage [6000..7000) at x=" + std::to_string(x0));
      require(x1 <= 8000 || x0 >= 9000, "filler invaded FENCE region [8000..9000) at x=" + std::to_string(x0));
    } else if (y0 == 1000) {
      ++row1_fillers;
      require(mname != "ASYM_FILL2", "SYMMETRY-Y-only filler must not be placed in FS row");
      require(mname == "SYM_FILL1", "expected SYM_FILL1 on FS row, got " + mname);
    } else {
      require(false, "unexpected filler y=" + std::to_string(y0));
    }
  }
  require(row0_fillers == 4 && row1_fillers == 4,
          "expected 4 fillers on row0 and 4 on row1, got " + std::to_string(row0_fillers) + " and "
              + std::to_string(row1_fillers));

  imj::MJInterface::destroyInst();
  dmInst->reset();
  std::filesystem::remove_all(work_dir);
  std::cout << "PASS: testHaloFenceSiteHeightSymmetryRespect\n";
}

// Pure single-layer boundary PG followpin rails on a non-lowest routing layer (e.g. M1 above LI0,
// or a filler LEF loaded atop a separate tech LEF) must remain auto-discoverable, while multi-layer
// PG routing stacks (M1 + M2) must be rejected from auto-discovery.
void testNonLowestSingleLayerRailAdmittedAndMultiLayerRejected()
{
  const auto work_dir = std::filesystem::temp_directory_path() / ("test_imj_nonlowest_rail_" + std::to_string(getpid()));
  std::filesystem::remove_all(work_dir);
  std::filesystem::create_directories(work_dir);
  const auto lef_path = work_dir / "rails.lef";
  const auto def_path = work_dir / "rails.def";

  {
    std::ofstream lef(lef_path);
    require(lef.is_open(), "write rails.lef");
    lef << R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER LI0
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END LI0
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M2
SITE CoreSite
  CLASS CORE ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
END CoreSite
MACRO FILL1
  CLASS CORE SPACER ;
  ORIGIN 0 0 ;
  SIZE 1 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
END FILL1
MACRO PG_FILL4
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 4 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
      RECT 0 0 4 0.1 ;
    END
  END VSS
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
      RECT 0 0.9 4 1.0 ;
    END
  END VDD
END PG_FILL4
MACRO STACK_PG4
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 4 BY 1 ;
  SITE CoreSite ;
  SYMMETRY X Y ;
  PIN VSS
    DIRECTION INOUT ;
    USE GROUND ;
    PORT
      LAYER M1 ;
      RECT 0 0 4 0.1 ;
      LAYER M2 ;
      RECT 0 0 4 0.1 ;
    END
  END VSS
END STACK_PG4
END LIBRARY
)";
  }
  {
    std::ofstream def(def_path);
    require(def.is_open(), "write rails.def");
    def << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN nonlowest_rail_test ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 4000 ) ;
ROW core_row CoreSite 0 0 N DO 7 BY 1 STEP 1000 0 ;
COMPONENTS 0 ;
END COMPONENTS
PINS 0 ;
END PINS
NETS 0 ;
END NETS
END DESIGN
)";
  }

  dmInst->reset();
  require(dmInst->readLef(std::vector<std::string>{lef_path.string()}, true), "read rails.lef");
  require(dmInst->readDef(def_path.string()), "read rails.def");
  MJI.initMJ({{"-temp_directory_path", (work_dir / "mj").string()}});

  const auto stats = MJI.insertFiller({});
  require(stats.unfilled_sites == 0, "expected 0 unfilled sites");
  std::map<std::string, int> counts;
  int total_fillers = 0;
  for (idb::IdbInstance* inst : dmInst->get_idb_design()->get_instance_list()->get_instance_list()) {
    counts[inst->get_cell_master()->get_name()]++;
    ++total_fillers;
  }
  require(total_fillers == 4, "expected 1x PG_FILL4 + 3x FILL1 = 4, got " + std::to_string(total_fillers));
  require(counts == (std::map<std::string, int>{{"PG_FILL4", 1}, {"FILL1", 3}}),
          "expected PG_FILL4 (single-layer M1 boundary rail above LI0) admitted and STACK_PG4 (M1+M2) rejected");

  imj::MJInterface::destroyInst();
  dmInst->reset();
  std::filesystem::remove_all(work_dir);
  std::cout << "PASS: testNonLowestSingleLayerRailAdmittedAndMultiLayerRejected\n";
}
}  // namespace

int main(int argc, char** argv)
{
  const std::string mode = (argc > 1) ? argv[1] : "all";
  if (mode == "--filter") {
    testAutoDiscoveryExcludesTapAndDecapAndInteriorMetal();
    return 0;
  }
  if (mode == "--decap") {
    testDecapDrcSafetyAndFallback();
    return 0;
  }
  if (mode == "--halo") {
    testHaloFenceSiteHeightSymmetryRespect();
    return 0;
  }

  imj::FIRow fi_row;
  fi_row.set_site_count(8);
  fi_row.initSiteAvailableList();
  fi_row.blockSiteRange(-2, 1);
  fi_row.blockSiteRange(4, 5);
  fi_row.buildAvailableSegmentList();
  std::vector<imj::FISegment>& available_segment_list = fi_row.get_available_segment_list();
  if (available_segment_list.size() != 2 || available_segment_list[0].get_begin_site_idx() != 2 || available_segment_list[0].get_end_site_idx() != 3
      || available_segment_list[1].get_begin_site_idx() != 6 || available_segment_list[1].get_end_site_idx() != 7) {
    return 1;
  }

  imj::FIModel fi_model;
  fi_model.set_min_filler_site_count(2);
  fi_model.addInsertedFillerNum();
  if (fi_model.get_min_filler_site_count() != 2 || fi_model.get_inserted_filler_num() != 1) {
    return 1;
  }

  imj::FillerInserter::initInst();
  imj::FillerInserter* fi_instance = &MJFI;
  imj::FillerInserter::initInst();
  if (fi_instance != &MJFI) {
    return 1;
  }
  imj::FillerInserter::destroyInst();
  testFillerSelection();
  testLargeScaleFillerScaling();
  testAutoDiscoveryExcludesTapAndDecapAndInteriorMetal();
  testDecapDrcSafetyAndFallback();
  testHaloFenceSiteHeightSymmetryRespect();
  testNonLowestSingleLayerRailAdmittedAndMultiLayerRejected();
  return 0;
}
