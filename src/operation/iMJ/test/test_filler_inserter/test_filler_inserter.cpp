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
}  // namespace

int main()
{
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
  return 0;
}
