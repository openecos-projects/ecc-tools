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
#include <fstream>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Fixtures.hpp"
#include "Technology.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"

namespace ifp {

namespace {

bool testActualViaOverlap(const std::string& directory)
{
  initPlacementHaloFixture(directory);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 150000, 819500, 150000, 900000, 1000);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 819000, 400000, 819000, 1000);
  addConnect("MET4", "MET5");
  FPPG.generate();
  bool passed = check(!hasVia("VDD", "MET4", "MET5", 150000, 819000), "Zero-overlap via must not be generated");

  initPlacementHaloFixture(directory);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 150000, 818500, 150000, 900000, 1000);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 819000, 400000, 819000, 1000);
  addConnect("MET4", "MET5");
  FPPG.generate();
  passed = check(hasVia("VDD", "MET4", "MET5", 150000, 819000), "Positive-overlap via must be generated") && passed;
  return passed;
}

bool testOverlappingViaStacks(const std::string& directory)
{
  initPlacementHaloFixture(directory);
  addVia("VDD", "MET1", "MET2", 10000, 10000, 1000, 160);
  addVia("VDD", "MET1", "MET2", 10000, 9960, 1000, 100);
  FPDM.getDatabase().get_pg_segment_list().back().mark_followpin_via();
  addVia("VDD", "MET4", "MET5", 20000, 20000, 1000, 1000);
  addVia("VDD", "MET4", "MET5", 20250, 20000, 500, 1000);
  FPPG.generate();

  int32_t via1_count = 0;
  int32_t via4_count = 0;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() != PGSegmentType::kVia) {
      continue;
    }
    if (segment.get_bottom_layer_name() == "MET1" && segment.get_top_layer_name() == "MET2") {
      ++via1_count;
      if (!check(segment.get_via_width() == 1000 && segment.get_via_height() == 170 && segment.get_start_x() == 10000 && segment.get_start_y() == 9995
                     && segment.is_followpin_via(),
                 "Overlapping VIA1 stacks must merge to their union and preserve followpin-via flag")) {
        return false;
      }
    } else if (segment.get_bottom_layer_name() == "MET4" && segment.get_top_layer_name() == "MET5") {
      ++via4_count;
      if (!check(segment.get_via_width() == 1000 && segment.get_via_height() == 1000 && segment.get_start_x() == 20000 && segment.get_start_y() == 20000,
                 "Contained VIA4 stack must merge into the enclosing stack")) {
        return false;
      }
    }
  }
  return check(via1_count == 1, "Expected one merged VIA1 stack") && check(via4_count == 1, "Expected one merged VIA4 stack");
}

bool testViaMergeObstacles(const std::string& directory)
{
  bool passed = true;
  for (const bool use_obs : {false, true}) {
    initPlacementHaloFixture(directory);
    auto& db = FPDM.getDatabase();
    addVia("VDD", "MET4", "MET5", 10000, 10000, 1000, 200);
    addVia("VDD", "MET4", "MET5", 10000, 10200, 500, 400);
    // The obstacle is outside both individual footprints and inside their bounding box.
    if (use_obs) {
      auto& master = db.get_cell_master_map()["OBS_PAD"];
      master.set_pad(true);
      auto& obs = master.get_obstruction_shapes().emplace_back();
      obs.set_layer_name("MET5");
      obs.set_rect(0, 0, 100, 100);
      auto& cell = db.get_instance_list().emplace_back();
      cell.set_name("obs");
      cell.set_master_name("OBS_PAD");
      cell.set_coord(10350, 10250);
      cell.set_width(100);
      cell.set_height(100);
      cell.set_orient(PlacementOrientation::kN);
      cell.set_placed(true);
    } else {
      addLine("VSS", "MET5", PGSegmentType::kIoWire, 10350, 10300, 10450, 10300, 100);
    }
    FPPG.generate();
    passed = check(hasVia("VDD", "MET4", "MET5", 10000, 10000) && hasVia("VDD", "MET4", "MET5", 10000, 10200),
                   use_obs ? "Via merge must respect cell OBS" : "Via merge must avoid a cross-net short")
             && passed;
  }
  return passed;
}

bool testLayerCrossingViaFitsWithinStripes(const std::string& directory)
{
  Technology technology(5);

  // Mirror CX55 T4M2_MET5 via rule: cut 360x360, pitch 1000, bottom 100/50, top 500/20.
  technology.addVia("M99", "T4V2", "M10", 180, 1000, 100, 50, 500, 20);

  initFixture(directory);
  FPDM.getDatabase().set_micron_dbu(1000);
  FPDM.getDatabase().set_manufacture_grid(5);
  FPDM.getDatabase().get_core().set_rect(100000, 100000, 600000, 1800000);
  addConnect("M99", "M10");

  // Vertical M10 stripe [368000, 374000] x [1500000, 1717500] (width 6000) crossed by:
  // 1) y=1605000: 1000x1000 right-edge overlap
  // 2) y=1621000: 500x1000 tight right-edge overlap (requires rotated bottom + top enclosure)
  // 3) y=1717000: 1000x1000 flush at the top end of M10 (requires center shifting inside both stripes)
  // 4) y=1650000: 995 DBU of overlap has an off-grid midpoint, so the via center must snap.
  addLine("VSS_B", "M10", PGSegmentType::kStripe, 371000, 1500000, 371000, 1717500, 6000);
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 373000, 1605000, 500000, 1605000, 1000);
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 373500, 1621000, 500000, 1621000, 1000);
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 373000, 1717000, 500000, 1717000, 1000);
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 373005, 1650000, 500000, 1650000, 1000);

  FPPG.generate();

  std::vector<PGSegment> lines;
  std::vector<PGSegment> vias;
  for (const PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.is_line()) {
      lines.push_back(segment);
    } else if (segment.get_type() == PGSegmentType::kVia) {
      vias.push_back(segment);
    }
  }

  bool passed = check(vias.size() == 4, "All four partial stripe crossings must receive legal vias");
  bool found_croc_via = false;
  for (PGSegment& via : vias) {
    passed = check(via.get_start_x() % 5 == 0 && via.get_start_y() % 5 == 0, "Each crossing via must land on the 5 DBU manufacturing grid") && passed;
    if (via.get_start_x() == 373500 && via.get_start_y() == 1605000) {
      found_croc_via = true;
      passed = check(via.get_via_width() == 1000 && via.get_via_height() == 1360,
                     "1000x1000 right-edge crossing must orient the asymmetric top enclosure along the vertical stripe")
               && passed;
    }
    const auto shapes = FPI.getPGViaShapes(via);
    passed = check(shapes.size() == 2, "Each crossing via must resolve both bottom and top enclosure shapes") && passed;
    for (const auto& shape : shapes) {
      bool contained = false;
      for (const auto& line : lines) {
        if (line.get_net_name() == via.get_net_name() && line.get_layer_name() == shape.get_layer_name() && line.get_ll_x() <= shape.get_ll_x()
            && shape.get_ur_x() <= line.get_ur_x() && line.get_ll_y() <= shape.get_ll_y() && shape.get_ur_y() <= line.get_ur_y()) {
          contained = true;
          break;
        }
      }
      passed = check(contained, "Every via enclosure must stay strictly inside its landing stripe without lateral or end overhang") && passed;
    }
  }
  passed = check(found_croc_via, "Expected centered 1000x1360 via at the 1000x1000 right-edge crossing") && passed;

  return passed;
}

bool testMultipleCrossingsOnOneRail(const std::string& directory)
{
  Technology technology(1);
  technology.addVia("M99", "VIA_RAIL", "M10");
  initFixture(directory);
  addConnect("M99", "M10");
  addLine("VDD_A", "M99", PGSegmentType::kFollowPin, 1000, 10000, 20000, 10000, 400);
  for (int x : {5000, 10000, 15000}) {
    addLine("VDD_A", "M10", PGSegmentType::kStripe, x, 4000, x, 16000, 400);
  }
  // The first inserted via may reallocate the same vector that holds the rail.
  FPDM.getDatabase().get_pg_segment_list().shrink_to_fit();
  FPPG.generate();
  int vias = 0;
  for (const auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kVia && segment.is_followpin_via()) {
      ++vias;
    }
  }
  return check(vias == 3, "All crossings must retain the original rail type after insertion");
}

bool testIoWireSkipsLayerVia(const std::string& directory)
{
  Technology technology(5);

  technology.addVia("M99", "VIA_IO_TEST", "M10");
  initFixture(directory);
  addConnect("M99", "M10");

  // A crossing IO wire must stay a same-layer connection.
  addLine("VDD_A", "M99", PGSegmentType::kStripe, 1000, 10000, 20000, 10000, 1000);
  addLine("VDD_A", "M10", PGSegmentType::kIoWire, 10000, 9000, 10000, 11000, 1000);
  // A regular stripe crossing still receives its layer-connect via.
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 1000, 5000, 20000, 5000, 1000);
  addLine("VSS_B", "M10", PGSegmentType::kStripe, 15000, 4000, 15000, 6000, 1000);

  FPPG.generate();

  bool io_via = false;
  bool regular_via = false;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() != PGSegmentType::kVia) {
      continue;
    }
    const bool crosses = (segment.get_bottom_layer_name() == "M99" && segment.get_top_layer_name() == "M10")
                         || (segment.get_bottom_layer_name() == "M10" && segment.get_top_layer_name() == "M99");
    if (!crosses) {
      continue;
    }
    io_via = io_via || segment.get_net_name() == "VDD_A";
    regular_via = regular_via || segment.get_net_name() == "VSS_B";
  }

  bool passed = check(!io_via, "Layer connect must not insert vias on IO-core connection wires");
  passed = check(regular_via, "Layer connect must keep vias for regular PG stripe crossings") && passed;

  return passed;
}

bool testDedicatedViaCutsAndEnclosureIdempotence(const std::string& directory)
{
  Technology technology(5);
  technology.addVia("MET4", "VIA4", "MET5", 45, 200, 40, 5, 40, 5);
  initFixture(directory);
  FPDM.getDatabase().set_micron_dbu(1000);
  FPDM.getDatabase().set_manufacture_grid(5);
  bool passed = true;

  const PlanarRect pad_bar(0, 0, 22420, 1700);
  const PlanarRect upper_wire(9210, 0, 13210, 10000);
  const PlanarRect overlap(9210, 0, 13210, 1700);
  const auto landings = enumerateContainedViaLandings("MET4", pad_bar, "MET5", upper_wire, overlap, 5, 2);
  passed = check(!landings.empty() && landings.front().cut_count == 180,
                 "4.0 x 1.7 um VIA4 overlap must yield 20x9 = 180 cuts as top candidate")
           && passed;
  passed = check(landings.size() >= 2 && landings[1].cut_count < 180 && landings[1].cut_count >= 2,
                 "enumerateContainedViaLandings must expose intermediate multi-cut step-down arrays")
           && passed;
  if (landings.empty()) {
    return false;
  }

  PGSegment via;
  via.set_net_name("PLL_AVDD");
  via.set_type(PGSegmentType::kVia);
  via.set_bottom_layer_name("MET4");
  via.set_top_layer_name("MET5");
  via.set_start_coord(landings.front().x, landings.front().y);
  via.set_end_coord(landings.front().x, landings.front().y);
  via.set_via_width(landings.front().width);
  via.set_via_height(landings.front().height);
  via.set_generated(true);
  const auto speculative_cuts = FPI.getPGViaCutShapes(via);
  passed = check(speculative_cuts.size() == 180 && FPI.getPGViaCutCount(via) == speculative_cuts.size(),
                 "Via cut shapes and count must agree with the selected landing")
           && passed;

  PGSegment leg_v;
  leg_v.set_net_name("PLL_AVDD");
  leg_v.set_layer_name("MET5");
  leg_v.set_type(PGSegmentType::kIoWire);
  leg_v.set_width(4000);
  leg_v.set_start_coord(landings.front().x, 0);
  leg_v.set_end_coord(landings.front().x, 22000);
  leg_v.set_generated(true);
  PGSegment leg_h;
  leg_h.set_net_name("PLL_AVDD");
  leg_h.set_layer_name("MET5");
  leg_h.set_type(PGSegmentType::kIoWire);
  leg_h.set_width(4000);
  leg_h.set_start_coord(landings.front().x - 2000, 20000);
  leg_h.set_end_coord(50000, 20000);
  leg_h.set_generated(true);
  std::vector<PGSegment> cand{leg_v, leg_h, via};
  FPI.applyViaEnclosureAdjustment(cand);
  auto cand_again = cand;
  FPI.applyViaEnclosureAdjustment(cand_again);
  passed = check(cand[0].get_start_y() == cand_again[0].get_start_y() && cand[0].get_end_y() == cand_again[0].get_end_y()
                     && cand[1].get_start_x() == cand_again[1].get_start_x() && cand[1].get_end_x() == cand_again[1].get_end_x(),
                 "applyViaEnclosureAdjustment must be idempotent on dedicated L-bend + via candidates")
           && passed;

  return passed;
}

}  // namespace

bool testPDNVias(const std::string& directory)
{
  bool passed = true;
  passed = testDedicatedViaCutsAndEnclosureIdempotence(directory) && passed;
  passed = testActualViaOverlap(directory) && passed;
  passed = testOverlappingViaStacks(directory) && passed;
  passed = testViaMergeObstacles(directory) && passed;
  passed = testLayerCrossingViaFitsWithinStripes(directory) && passed;
  passed = testMultipleCrossingsOnOneRail(directory) && passed;
  passed = testIoWireSkipsLayerVia(directory) && passed;
  return passed;
}

}  // namespace ifp
