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
#include "PDNGenerator.hpp"
#include "idb/PGNetValidation.hpp"
#include "Utility.hpp"
#include "def_read.h"
#include "def_write.h"
#include "idm.h"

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

bool testMacroCrossingViaLandings(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  addIDBViaRule(lef, "M99", "VIA_MACRO_TEST", "M10");
  auto* cut = static_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA_MACRO_TEST"));
  auto* rule = cut->get_via_rule();
  rule->set_cut_rect(-360, -360, 360, 360);
  rule->set_spacing(2000, 2000);
  rule->get_enclosure_bottom()->set_overhang_1(200);
  rule->get_enclosure_bottom()->set_overhang_2(100);
  rule->get_enclosure_top()->set_overhang_1(1000);
  rule->get_enclosure_top()->set_overhang_2(40);

  initFixture(directory);
  FPDM.getConfig().pg_require_connected_pins = false;
  addConnect("M99", "M10");
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 10000, 3000, 10000, 25000, 12000);

  Instance macro;
  macro.set_name("macro");
  macro.set_macro(true);
  macro.set_placed(true);
  macro.set_bounding_rect(3000, 2300, 21000, 17000);
  InstancePinShape pin;
  pin.set_pin_name("PWR");
  pin.set_layer_name("M99");
  pin.set_rect(13800, 9500, 19000, 11500);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_port_idx(1);
  pin.set_rect(13800, 13000, 19000, 13600);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_port_idx(2);
  pin.set_rect(15400, 15000, 20500, 17000);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_port_idx(3);
  pin.set_rect(3000, 5500, 17000, 7500);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_port_idx(4);
  pin.set_rect(3000, 2300, 17000, 4300);
  macro.get_pin_shape_list().push_back(pin);
  FPDM.getDatabase().get_instance_name_to_idx_map()[macro.get_name()] = static_cast<int32_t>(FPDM.getDatabase().get_instance_list().size());
  FPDM.getDatabase().get_instance_list().push_back(macro);

  FPPG.generate();
  bool passed = check(def.get_design()->get_via_list()->get_via_list().empty(), "Speculative macro crossing probes must not register unused VIAS masters");
  passed = check(hasVia("VDD_A", "M99", "M10", 14640, 10500), "A narrow macro pin must connect where both via enclosures fit") && passed;
  std::vector<std::pair<int32_t, size_t>> arrays;
  for (auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kVia) {
      passed = check(segment.is_macro_pin_via(), "Every macro crossing via must be protected from via-stack merging") && passed;
      const auto stack = FPI.getPGViaStack(segment);
      if (stack.size() == 1) {
        arrays.emplace_back(segment.get_start_y() / 2000, stack.front()->get_cut_layer_shape().get_rect_list().size());
      }
    }
  }
  std::sort(arrays.begin(), arrays.end());
  passed = check(arrays == std::vector<std::pair<int32_t, size_t>>{{1, 5}, {3, 6}, {5, 1}},
                 "Macro crossings must pack six cuts in the stripe body, five at the tip, and one at the narrow edge")
           && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testOffCenterMacroViaPreservesStripeEnd(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  // Mirror real T4M2_MET5 dimensions (cut 360x360, pitch 1000, MET5 100/50, T4M2 500/20).
  addIDBViaRule(lef, "M99", "T4V2", "M10");
  lef.get_layout()->set_manufacture_grid(1);
  auto* cut = static_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("T4V2"));
  auto* rule = cut->get_via_rule();
  rule->set_cut_rect(-180, -180, 180, 180);
  rule->set_spacing(1000, 1000);
  rule->get_enclosure_bottom()->set_overhang_1(100);
  rule->get_enclosure_bottom()->set_overhang_2(50);
  rule->get_enclosure_top()->set_overhang_1(500);
  rule->get_enclosure_top()->set_overhang_2(20);

  initFixture(directory);
  FPDM.getDatabase().set_micron_dbu(1000);
  FPDM.getDatabase().set_manufacture_grid(1);
  FPDM.getDatabase().get_core().set_rect(140000, 140000, 20205000, 320000);
  FPDM.getConfig().pg_require_connected_pins = false;
  addConnect("M99", "M10");

  // Off-center edge stripe (685 DBU overlap -> T4V2_460x1360 at x=20037657) and
  // full-body stripe (6000 DBU overlap -> T4V2_6000x1360 at x=20067000).
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 20035000, 140000, 20035000, 320000, 6000);
  FPDM.getDatabase().get_pg_segment_list().back().set_generated(true);
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 20067000, 140000, 20067000, 320000, 6000);
  FPDM.getDatabase().get_pg_segment_list().back().set_generated(true);

  Instance macro;
  macro.set_name("u_ord_000006");
  macro.set_macro(true);
  macro.set_placed(true);
  macro.set_bounding_rect(20034800, 140000, 20205000, 310600);
  InstancePinShape pin;
  pin.set_pin_name("PWR");
  pin.set_layer_name("M99");
  pin.set_rect(20037315, 142500, 20198285, 143500);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_rect(20037315, 302500, 20198285, 303500);
  macro.get_pin_shape_list().push_back(pin);
  FPDM.getDatabase().get_instance_name_to_idx_map()[macro.get_name()] = static_cast<int32_t>(FPDM.getDatabase().get_instance_list().size());
  FPDM.getDatabase().get_instance_list().push_back(macro);

  FPPG.generate();

  bool passed = check(def.get_design()->get_via_list()->get_via_list().empty(), "Generating macro crossings must not leak rejected candidate via masters");
  int32_t edge_begin = -1;
  int32_t edge_end = -1;
  int32_t body_begin = -1;
  int32_t body_end = -1;
  int32_t via_count = 0;
  for (auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == "M10") {
      if (segment.get_start_x() == 20035000) {
        edge_begin = segment.get_start_y();
        edge_end = segment.get_end_y();
      } else if (segment.get_start_x() == 20067000) {
        body_begin = segment.get_start_y();
        body_end = segment.get_end_y();
      }
    } else if (segment.get_type() == PGSegmentType::kVia) {
      ++via_count;
      passed = check(segment.is_macro_pin_via(), "All macro crossing vias must carry the macro-pin-via flag") && passed;
    }
  }
  passed = check(via_count == 4, "Expected four macro crossing vias across both stripes") && passed;
  passed = check(edge_begin == 142320 && edge_end == 303680, "Trimming must retain the full T4M2 enclosure of off-center macro vias at both stripe ends")
           && passed;
  passed = check(body_begin == 142320 && body_end == 303680, "Trimming must retain the full T4M2 enclosure of centered 6-cut macro vias at both stripe ends")
           && passed;

  // Directly verify adjustPGLineSegmentListByViaEnclosure also rescues an
  // off-center stripe whose endpoints were stopped at the via centers.
  for (auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == "M10" && segment.get_start_x() == 20035000) {
      segment.set_start_y(143000);
      segment.set_end_y(303000);
    }
  }
  FPI.resetPGViaAdjustment();
  FPI.adjustPGLineSegmentListByViaEnclosure();
  for (auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == "M10" && segment.get_start_x() == 20035000) {
      passed
          = check(segment.get_start_y() == 142320 && segment.get_end_y() == 303680, "Enclosure adjustment must extend stripes for off-center vias") && passed;
    }
  }

  def.get_design()->get_special_net_list()->add_net("VDD_A");
  FPI.outputPGSegmentList();
  std::set<std::string> exported_vias;
  for (auto* via : def.get_design()->get_via_list()->get_via_list()) {
    exported_vias.insert(via->get_name());
  }
  passed = check(exported_vias == std::set<std::string>{"T4V2_460x1360", "T4V2_6000x1360"},
                 "Exported VIAS list must contain only the committed macro via masters without rejected probes")
           && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testLayerCrossingViaFitsWithinStripes(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  // Mirror CX55 T4M2_MET5 via rule: cut 360x360, pitch 1000, bottom 100/50, top 500/20.
  addIDBViaRule(lef, "M99", "T4V2", "M10");
  lef.get_layout()->set_manufacture_grid(5);
  auto* cut = static_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("T4V2"));
  auto* rule = cut->get_via_rule();
  rule->set_cut_rect(-180, -180, 180, 180);
  rule->set_spacing(1000, 1000);
  rule->get_enclosure_bottom()->set_overhang_1(100);
  rule->get_enclosure_bottom()->set_overhang_2(50);
  rule->get_enclosure_top()->set_overhang_1(500);
  rule->get_enclosure_top()->set_overhang_2(20);

  initFixture(directory);
  FPDM.getDatabase().set_micron_dbu(1000);
  FPDM.getDatabase().set_manufacture_grid(5);
  FPDM.getDatabase().get_core().set_rect(100000, 100000, 600000, 1800000);
  addConnect("M99", "M10");

  // Vertical M10 stripe [368000, 374000] x [1500000, 1717500] (width 6000) crossed by:
  // 1) y=1605000: 1000x1000 right-edge overlap (exact croc_yosys / innovus_1020 case)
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

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testIoWireSkipsLayerVia(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  addIDBViaRule(lef, "M99", "VIA_IO_TEST", "M10");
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

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

}  // namespace

bool testPDNVias(const std::string& directory)
{
  bool passed = true;
  passed = testActualViaOverlap(directory) && passed;
  passed = testOverlappingViaStacks(directory) && passed;
  passed = testViaMergeObstacles(directory) && passed;
  passed = testMacroCrossingViaLandings(directory) && passed;
  passed = testOffCenterMacroViaPreservesStripeEnd(directory) && passed;
  passed = testLayerCrossingViaFitsWithinStripes(directory) && passed;
  passed = testIoWireSkipsLayerVia(directory) && passed;
  return passed;
}

namespace {

bool checkPGExport(const std::string& directory, idb::IdbLefService& lef, idb::IdbDefService& def, int32_t rail_width)
{
  idb::IdbDesign* design = def.get_design();
  design->set_design_name("PG_EXPORT");
  design->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(30000, 30000);
  for (std::string name : {"VDD_A", "VSS_B", "DATA"}) {
    design->get_net_list()->add_net(name, idb::IdbConnectType::kSignal);
  }

  idb::IdbCellMaster* master = lef.get_layout()->get_cell_master_list()->set_cell_master("TEST_MACRO");
  master->set_type("BLOCK");
  master->set_width(1000);
  master->set_height(1000);
  master->add_term("PWR");
  idb::IdbInstance* macro = design->get_instance_list()->add_instance("macro");
  macro->set_cell_master(master);
  macro->set_orient(idb::IdbOrient::kN_R0);
  macro->set_status_fixed();
  macro->set_coodinate(24000, 24000);
  idb::IdbRouteHalo* route_halo = macro->set_route_halo();
  route_halo->set_route_distance(100);
  route_halo->set_layer_bottom(lef.get_layout()->get_layers()->find_layer("M99"));
  route_halo->set_layer_top(lef.get_layout()->get_layers()->find_layer("M10"));

  // Verilog may connect a supply pin as an ordinary wire.  The shadow NETS
  // entry must be removed once the PG net owns that terminal.
  design->connectInstancePinToNet("macro", "PWR", "VDD_A");
  for (PGNet& pg_net : FPDM.getDatabase().get_pg_net_list()) {
    if (pg_net.get_name() == "VDD_A") {
      pg_net.add_instance_pin("macro", "PWR");
    }
  }

  FPI.outputPGNetList();
  FPI.outputPGNetList();
  bool passed = check(design->get_net_list()->get_num() == 1 && design->get_net_list()->find_net("DATA") != nullptr
                          && design->get_net_list()->find_net("VDD_A") == nullptr,
                      "PG export must remove empty and fully covered shadow nets and preserve unrelated signal nets")
                && check(design->get_special_net_list()->get_num() == 2, "Repeated PG binding must not duplicate special nets");
  idb::IdbSpecialNet* exported_power = design->get_special_net_list()->find_net("VDD_A");
  passed = check(exported_power != nullptr && exported_power->get_instance_pin_list()->contains("PWR", "macro"),
                 "Covered shadow terminal must survive on the exported SPECIALNETS net")
           && passed;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    segment.set_generated(true);
  }
  FPI.outputPGSegmentList();
  std::string path = directory + "/pg_export.def";
  idb::DefWrite writer(&def);
  passed = check(writer.writeDb(path.c_str()), "PG regression DEF must be written") && passed;
  std::ifstream file(path);
  std::string line;
  while (std::getline(file, line)) {
    passed = check(line.find("ROUTEHALO") == std::string::npos, "DEF must not reintroduce unsupported ROUTEHALO output") && passed;
  }

  idb::IdbDefService reloaded(lef.get_layout());
  idb::DefRead reader(&reloaded);
  passed = check(reader.createDb(path.c_str()), "Exported PG DEF must read back successfully") && passed;
  passed = check(reloaded.get_design()->get_special_net_list()->get_num() == 2, "DEF round-trip must preserve both PG nets") && passed;
  for (idb::IdbSpecialNet* original : design->get_special_net_list()->get_net_list()) {
    idb::IdbSpecialNet* net = reloaded.get_design()->get_special_net_list()->find_net(original->get_net_name());
    passed = check(net != nullptr, "DEF round-trip lost a PG net") && passed;
    if (net == nullptr) {
      continue;
    }
    idb::IdbConnectType expected_type = net->get_net_name() == "VDD_A" ? idb::IdbConnectType::kPower : idb::IdbConnectType::kGround;
    passed = check(net->get_connect_type() == expected_type, "DEF round-trip must preserve POWER/GROUND types") && passed;
    passed
        = check(reloaded.get_design()->get_net_list()->find_net(net->get_net_name()) == nullptr, "DEF NETS and SPECIALNETS must not share PG names") && passed;
    passed = check(net->get_segment_num() == original->get_segment_num() && net->get_segment_num() > 0 && net->get_via_num() == original->get_via_num()
                       && net->get_via_num() > 0,
                   "DEF round-trip must preserve routed PG segments and vias")
             && passed;
    int32_t rail_count = 0;
    for (idb::IdbSpecialWire* wire : net->get_wire_list()->get_wire_list()) {
      for (idb::IdbSpecialWireSegment* segment : wire->get_segment_list()) {
        if (segment->is_follow_pin()) {
          rail_count++;
          passed = check(segment->get_route_width() == rail_width, "DEF round-trip must preserve configured follow-pin width") && passed;
        }
      }
    }
    passed = check(rail_count == 1, "DEF must retain the follow-pin rail on each PG net") && passed;
  }
  return passed;
}

bool testConfiguredRailWidth(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  addIDBViaRule(lef, "M99", "VIA_TEST", "M10");
  lef.get_layout()->set_manufacture_grid(5);

  // A 170-by-160 via is legal; its square span must not widen a 160 DBU rail.
  bool passed = check(FPI.getPGViaMinSize("M99", "M10") == std::make_pair(170, 160), "Asymmetric via fixture must be active");
  passed = check(FPI.getPGViaMinSpan("M99", "M10") == 170, "Via square span must differ from the required rail width") && passed;
  for (int32_t configured_width : {160, 161}) {
    initFixture(directory);
    Database& database = FPDM.getDatabase();
    database.set_micron_dbu(1000);
    database.set_manufacture_grid(5);
    Row row;
    row.set_rect(1001, 2003, 21001, 22003);
    row.set_y(2003);
    row.set_orient(PlacementOrientation::kN);
    database.get_row_list().push_back(row);
    PGRail rail;
    rail.set_layer_name("M99");
    rail.set_width_micron(configured_width / 1000.0);
    FPDM.getConfig().pg_rail_list.push_back(rail);
    addLine("VSS_B", "M10", PGSegmentType::kStripe, 5001, 2003, 5001, 22003, 1000);
    addLine("VDD_A", "M10", PGSegmentType::kStripe, 15001, 2003, 15001, 22003, 1000);
    addConnect("M99", "M10");
    FPI.resetPGViaAdjustment();
    FPPG.generate();

    int32_t expected_width = FPUTIL.alignUp(configured_width, 5);
    int32_t rail_count = 0;
    int32_t via_count = 0;
    for (PGSegment& segment : database.get_pg_segment_list()) {
      if (segment.get_type() == PGSegmentType::kFollowPin) {
        rail_count++;
        passed = check(segment.get_width() == expected_width, "Follow-pin rail must retain its grid-aligned configured width") && passed;
      } else if (segment.get_type() == PGSegmentType::kStripe) {
        passed = check(segment.get_width() == 1000, "Rail connection must not change stripe width") && passed;
      } else if (segment.get_type() == PGSegmentType::kVia) {
        via_count++;
        // Integer DBU edges use half-width on each side of the rail centerline.
        passed = check(segment.get_via_height() == 2 * (expected_width / 2), "Rail via height must match the rail overlap, not the square via span") && passed;
        passed = check(FPI.getPGViaStack(segment).size() == 1, "Rail must retain a legal generated via") && passed;
        for (InstancePinShape& shape : FPI.getPGViaShapes(segment)) {
          passed = check(shape.get_height() <= expected_width, "Via enclosure must fit the rail transverse width") && passed;
        }
      }
    }
    passed = check(rail_count == 2 && via_count == 2, "Both VDD and VSS rails must remain connected") && passed;
    if (configured_width == 160) {
      passed = checkPGExport(directory, lef, def, expected_width) && passed;
    }
  }

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testAdjacentCutSpacing(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  initFixture(directory);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  def.get_design()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(10000, 10000);
  def.get_design()->set_design_name("adjacent_cut_spacing");
  lef.get_layout()->set_manufacture_grid(5);
  addIDBViaRule(lef, "MET1", "VIA1", "MET2");
  idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA1"));
  // The rule pitch (0.2) equals cut + plain spacing, so only ADJACENTCUTS can widen it.
  addIDBViaRule(lef, "MET2", "VIA2", "MET3");
  idb::IdbLayerCut* plain_cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA2"));
  auto add_spacing_to = [](idb::IdbLayerCut* layer, int32_t spacing, bool same_net, int32_t adjacent_cuts, int32_t within) {
    auto* rule = new idb::IdbLayerCutSpacing(spacing);
    rule->set_has_same_net(same_net);
    if (adjacent_cuts > 0) {
      rule->set_adjacent_cuts(idb::IdbLayerCutSpacing::AdjacentCuts(adjacent_cuts, within));
    }
    layer->add_spacing(rule);
  };
  auto add_spacing
      = [&](int32_t spacing, bool same_net, int32_t adjacent_cuts, int32_t within) { add_spacing_to(cut, spacing, same_net, adjacent_cuts, within); };
  auto geometry_on = [&](idb::IdbLayerCut* layer, int32_t width, int32_t height) {
    PGSegment segment;
    segment.set_bottom_layer_name(layer->get_via_rule()->get_layer_bottom()->get_name());
    segment.set_top_layer_name(layer->get_via_rule()->get_layer_top()->get_name());
    segment.set_via_width(width);
    segment.set_via_height(height);
    return FPI.getIDBViaGeometry(layer, segment);
  };
  auto geometry_of = [&](int32_t width, int32_t height) { return geometry_on(cut, width, height); };
  auto is_array = [](const PGViaGeometry& g, int32_t rows, int32_t cols, int32_t pitch) {
    return g.cut_row_num == rows && g.cut_col_num == cols && g.cut_pitch_x == pitch && g.cut_pitch_y == pitch;
  };

  bool passed = true;
  // A different-net spacing listed first must not widen a same-net array.
  add_spacing(130, false, 0, 0);
  add_spacing(110, true, 0, 0);
  passed = check(is_array(geometry_of(1000, 1000), 5, 5, 200), "Same-net arrays use the SAMENET spacing, not the first rule") && passed;

  // SPACING 0.13 ADJACENTCUTS 3 WITHIN 0.14
  add_spacing(130, false, 3, 140);
  passed = check(is_array(geometry_of(1000, 1000), 4, 4, 220), "A dense array widens to the ADJACENTCUTS spacing") && passed;
  passed = check(is_array(geometry_of(1000, 400), 2, 4, 220), "A two-row array has cuts with three close neighbours") && passed;
  passed = check(is_array(geometry_of(1000, 160), 1, 5, 200), "A single row keeps the plain pitch: two neighbours only") && passed;

  // Plain SPACING listed before ADJACENTCUTS, as most tech LEFs order them.
  add_spacing_to(plain_cut, 110, false, 0, 0);
  add_spacing_to(plain_cut, 130, false, 3, 140);
  passed = check(is_array(geometry_on(plain_cut, 1000, 1000), 4, 4, 220), "ADJACENTCUTS applies whatever the rule order") && passed;
  passed = check(is_array(geometry_on(plain_cut, 1000, 160), 1, 5, 200), "The plain spacing still sets the single-row pitch") && passed;

  // The generated via and its cached shapes must use the widened pitch.
  PGSegment segment;
  segment.set_bottom_layer_name("MET1");
  segment.set_top_layer_name("MET2");
  segment.set_via_width(1000);
  segment.set_via_height(1000);
  const std::vector<idb::IdbVia*> stack = FPI.getPGViaStack(segment);
  passed = check(stack.size() == 1, "The dense array must still produce a via") && passed;
  if (stack.size() == 1) {
    auto* generate = stack.front()->get_instance()->get_master_generate();
    passed = check(generate->get_cut_spcing_x() == 130 && generate->get_cut_spcing_y() == 130, "DEF CUTSPACING must be the ADJACENTCUTS spacing") && passed;
    passed = check(generate->get_cut_rows() == 4 && generate->get_cut_cols() == 4, "DEF ROWCOL must match the widened array") && passed;
  }
  for (InstancePinShape& shape : FPI.getPGViaShapes(segment)) {
    passed = check(shape.get_width() <= 1000 && shape.get_height() <= 1000, "Widened array shapes must stay inside the footprint") && passed;
  }

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testViaMinimumArea(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  initFixture(directory);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  def.get_design()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(10000, 10000);
  def.get_design()->set_design_name("via_min_area");
  for (int32_t layer_idx = 1; layer_idx < 5; layer_idx++) {
    addIDBViaRule(lef, "MET" + std::to_string(layer_idx), "VIA" + std::to_string(layer_idx), "MET" + std::to_string(layer_idx + 1));
    idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA" + std::to_string(layer_idx)));
    cut->get_via_rule()->get_enclosure_bottom()->set_overhang_2(5);
    cut->get_via_rule()->get_enclosure_top()->set_overhang_2(5);
    cut->get_via_rule()->get_layer_bottom()->set_area(52000);
    cut->get_via_rule()->get_layer_top()->set_area(52000);
  }

  bool passed = true;
  idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA2"));
  for (int32_t grid : {1, 5}) {
    lef.get_layout()->set_manufacture_grid(grid);
    for (bool rotate : {false, true}) {
      PGSegment segment;
      segment.set_bottom_layer_name("MET1");
      segment.set_top_layer_name("MET4");
      segment.set_via_width(rotate ? 160 : 400);
      segment.set_via_height(rotate ? 400 : 160);
      PGViaGeometry geometry = FPI.getIDBViaGeometry(cut, segment);
      int32_t width = 90 + (geometry.cut_col_num - 1) * 200 + 2 * geometry.bottom_enclosure_x;
      int32_t height = 90 + (geometry.cut_row_num - 1) * 200 + 2 * geometry.bottom_enclosure_y;
      passed = check(geometry.cut_row_num * geometry.cut_col_num == 2, "Area repair must preserve the narrow two-cut array") && passed;
      passed = check(width * height >= 52000 && width <= segment.get_via_width() && height <= segment.get_via_height(),
                     "Via metal must meet AREA without leaving the original footprint")
               && passed;
      passed = check(geometry.bottom_enclosure_x % grid == 0 && geometry.bottom_enclosure_y % grid == 0, "Enclosure growth must use the manufacturing grid")
               && passed;
      passed = check((rotate ? width : height) == (grid == 1 ? 142 : 150), "Only the deficient pad dimension should grow") && passed;
      passed = check(geometry.top_enclosure_x == geometry.bottom_enclosure_x && geometry.top_enclosure_y == geometry.bottom_enclosure_y,
                     "Both via pads must meet the same fixture area rule")
               && passed;
    }
  }
  lef.get_layout()->set_manufacture_grid(1);
  PGSegment narrow;
  narrow.set_bottom_layer_name("MET1");
  narrow.set_top_layer_name("MET4");
  narrow.set_via_width(400);
  narrow.set_via_height(100);
  passed = check(FPI.getPGViaStack(narrow).empty(), "An infeasible pad must not produce an undersized via stack") && passed;
  narrow.set_via_height(160);
  passed = check(FPI.getPGViaStack(narrow).size() == 3, "Area repair must retain all three vias in the rail-to-stripe stack") && passed;
  for (InstancePinShape& shape : FPI.getPGViaShapes(narrow)) {
    passed = check(shape.get_width() * shape.get_height() >= 52000 && shape.get_width() <= 400 && shape.get_height() <= 160,
                   "Cached/exported shapes must use the repaired area and stay inside the footprint")
             && passed;
  }
  narrow.set_via_width(1000);
  PGViaGeometry wide = FPI.getIDBViaGeometry(cut, narrow);
  passed = check(wide.cut_row_num == 1 && wide.cut_col_num == 5 && wide.bottom_enclosure_x == 40 && wide.bottom_enclosure_y == 5 && wide.top_enclosure_x == 40
                     && wide.top_enclosure_y == 5,
                 "Existing legal wide vias must remain unchanged")
           && passed;

  int32_t enclosure_x = 40;
  int32_t enclosure_y = 5;
  narrow.set_via_width(200);
  narrow.set_via_height(300);
  passed = check(FPI.adjustIDBViaEnclosureArea(cut->get_via_rule()->get_layer_bottom(), 90, 90, narrow, enclosure_x, enclosure_y)
                     && (90 + 2 * enclosure_x) * (90 + 2 * enclosure_y) >= 52000 && 90 + 2 * enclosure_x <= 200 && 90 + 2 * enclosure_y <= 300,
                 "Repair may use both axes when neither one-axis extension fits")
           && passed;

  std::string path = directory + "/via_area.def";
  idb::DefWrite writer(&def);
  passed = check(writer.writeDb(path.c_str()), "Via area fixture must export to DEF") && passed;
  idb::IdbDefService reloaded(lef.get_layout());
  idb::DefRead reader(&reloaded);
  passed = check(reader.createDb(path.c_str()), "Via area fixture must read back from DEF") && passed;
  idb::IdbVia* via = reloaded.get_design()->get_via_list()->find_via("VIA2_400x160");
  passed = check(via != nullptr, "DEF round-trip must retain the repaired via") && passed;
  if (via != nullptr) {
    idb::IdbRect rect = via->get_bottom_layer_shape().get_bounding_box();
    passed = check(rect.get_width() == 370 && rect.get_height() == 142, "DEF round-trip must preserve repaired enclosure dimensions") && passed;
  }

  initFloatingRailFixture(directory, 100);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 42000, 38000, 42000, 60500, 400);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 43950, 48000, 44050, 48000, 100);
  FPPG.generate();
  passed = check(!hasVia("VDD", "MET1", "MET4", 42000, 40000) && hasVia("VDD", "MET1", "MET4", 44000, 40000) && hasVia("VDD", "MET4", "MET5", 44000, 60000),
                 "Skip rejected rail and supply via stacks and use a legal crossing")
           && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testFollowpinViaObsClearance(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  initFixture(directory);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  def.get_design()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->set_manufacture_grid(5);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(20000, 20000);
  def.get_design()->set_design_name("via_obs_clearance");
  for (int32_t layer_idx = 1; layer_idx < 5; layer_idx++) {
    addIDBViaRule(lef, "MET" + std::to_string(layer_idx), "VIA" + std::to_string(layer_idx), "MET" + std::to_string(layer_idx + 1));
    idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA" + std::to_string(layer_idx)));
    cut->get_via_rule()->get_enclosure_bottom()->set_overhang_2(5);
    cut->get_via_rule()->get_enclosure_top()->set_overhang_2(5);
    cut->get_via_rule()->get_layer_bottom()->set_area(52000);
    cut->get_via_rule()->get_layer_top()->set_area(52000);
  }
  auto* met2 = dynamic_cast<idb::IdbLayerRouting*>(lef.get_layout()->get_layers()->find_layer("MET2"));
  auto* met2_spacing = new idb::IdbLayerSpacing();
  met2_spacing->set_spacing_type(idb::IdbLayerSpacingType::kSpacingDefault);
  met2_spacing->set_min_spacing(100);
  met2->get_spacing_list()->add_spacing(met2_spacing);

  idb::IdbCellMaster* cell_a = lef.get_layout()->get_cell_master_list()->set_cell_master("GOAI22X1_TEST");
  cell_a->set_type(idb::CellMasterType::kCore);
  cell_a->set_width(1000);
  cell_a->set_height(1800);
  idb::IdbObs* obs_a = cell_a->add_obs(nullptr);
  idb::IdbObsLayer* obs_a_layer = obs_a->add_obs_layer(nullptr);
  obs_a_layer->get_shape()->set_layer(met2);
  obs_a_layer->get_shape()->set_type_rect();
  obs_a_layer->get_shape()->add_rect(100, 235, 900, 500);

  idb::IdbCellMaster* cell_b = lef.get_layout()->get_cell_master_list()->set_cell_master("GXOR2X1_TEST");
  cell_b->set_type(idb::CellMasterType::kCore);
  cell_b->set_width(1000);
  cell_b->set_height(1800);
  idb::IdbObs* obs_b = cell_b->add_obs(nullptr);
  idb::IdbObsLayer* obs_b_layer = obs_b->add_obs_layer(nullptr);
  obs_b_layer->get_shape()->set_layer(met2);
  obs_b_layer->get_shape()->set_type_rect();
  obs_b_layer->get_shape()->add_rect(100, 150, 900, 400);

  bool passed = check(FPI.getCoreObsMaxViaHeight(met2, 1000) == 100, "MET2 core OBS at y=150 with spacing=100 must cap followpin via height to 100 DBU");

  PGSegment followpin_via;
  followpin_via.set_bottom_layer_name("MET1");
  followpin_via.set_top_layer_name("MET4");
  followpin_via.set_via_width(1000);
  followpin_via.set_via_height(300);
  followpin_via.mark_followpin_via();

  const std::vector<idb::IdbVia*> fp_stack = FPI.getPGViaStack(followpin_via);
  passed = check(fp_stack.size() == 3, "Capped followpin via stack must still emit all three vias") && passed;
  if (fp_stack.size() == 3) {
    passed = check(fp_stack[0]->get_name() == "VIA1_1000x100" && fp_stack[1]->get_name() == "VIA2_1000x100" && fp_stack[2]->get_name() == "VIA3_1000x300",
                   "Only cuts touching constrained MET2 should be capped; VIA3 must stay 300 DBU")
             && passed;
    idb::IdbRect met2_rect = fp_stack[1]->get_bottom_layer_shape().get_bounding_box();
    passed
        = check(met2_rect.get_high_y() == 50 && 150 - met2_rect.get_high_y() >= 100, "Capped VIA2 MET2 pad must clear y=150 core OBS by >= 100 DBU") && passed;
  }

  PGSegment stripe_via;
  stripe_via.set_bottom_layer_name("MET1");
  stripe_via.set_top_layer_name("MET4");
  stripe_via.set_via_width(1000);
  stripe_via.set_via_height(300);
  const std::vector<idb::IdbVia*> stripe_stack = FPI.getPGViaStack(stripe_via);
  passed = check(stripe_stack.size() == 3 && stripe_stack[1]->get_name() == "VIA2_1000x300", "Non-followpin vias must remain uncapped at 300 DBU") && passed;

  PGSegment narrow_fp_via;
  narrow_fp_via.set_bottom_layer_name("MET1");
  narrow_fp_via.set_top_layer_name("MET4");
  narrow_fp_via.set_via_width(400);
  narrow_fp_via.set_via_height(160);
  narrow_fp_via.mark_followpin_via();
  const std::vector<idb::IdbVia*> narrow_stack = FPI.getPGViaStack(narrow_fp_via);
  passed = check(narrow_stack.size() == 3 && narrow_stack[1]->get_name() == "VIA2_400x160",
                 "Narrow stripe where OBS cap violates AREA must fall back to the legal 160 DBU pad")
           && passed;

  idb::IdbCellMaster* cell_c = lef.get_layout()->get_cell_master_list()->set_cell_master("GEDGE_TEST");
  cell_c->set_type(idb::CellMasterType::kCore);
  cell_c->set_width(1000);
  cell_c->set_height(1800);
  idb::IdbObs* obs_c = cell_c->add_obs(nullptr);
  idb::IdbObsLayer* obs_c_layer = obs_c->add_obs_layer(nullptr);
  obs_c_layer->get_shape()->set_layer(met2);
  obs_c_layer->get_shape()->set_type_rect();
  obs_c_layer->get_shape()->add_rect(100, 140, 900, 1800);
  passed = check(FPI.getCoreObsMaxViaHeight(met2, 1000) == 80, "Interior OBS edge on a boundary-touching rect must still cap followpin via height") && passed;

  auto* met3 = dynamic_cast<idb::IdbLayerRouting*>(lef.get_layout()->get_layers()->find_layer("MET3"));
  auto prl_table = std::make_shared<idb::IdbParallelSpacingTable>(2, 2);
  prl_table->set_width(0, 0);
  prl_table->set_width(1, 500);
  prl_table->set_parallel_length(0, 0);
  prl_table->set_parallel_length(1, 500);
  prl_table->set_spacing(0, 0, 100);
  prl_table->set_spacing(0, 1, 100);
  prl_table->set_spacing(1, 0, 100);
  prl_table->set_spacing(1, 1, 400);
  auto spacing_table = std::make_shared<idb::IdbLayerSpacingTable>();
  spacing_table->set_parallel(prl_table);
  met3->set_spacing_table(spacing_table);

  idb::IdbCellMaster* cell_pin = lef.get_layout()->get_cell_master_list()->set_cell_master("GPIN_PRL_TEST");
  cell_pin->set_type(idb::CellMasterType::kCore);
  cell_pin->set_width(1000);
  cell_pin->set_height(1800);
  idb::IdbTerm* sig_term = cell_pin->add_term(nullptr);
  sig_term->set_name("RN");
  sig_term->set_type("SIGNAL");
  idb::IdbLayerShape* sig_shape = sig_term->add_port(nullptr)->add_layer_shape(nullptr);
  sig_shape->set_layer(met3);
  sig_shape->set_type_rect();
  sig_shape->add_rect(100, 150, 900, 250);
  for (const char* pg_name : {"VDD", "VNW"}) {
    idb::IdbTerm* pg_term = cell_pin->add_term(nullptr);
    pg_term->set_name(pg_name);
    pg_term->set_type("POWER");
    idb::IdbLayerShape* pg_shape = pg_term->add_port(nullptr)->add_layer_shape(nullptr);
    pg_shape->set_layer(met3);
    pg_shape->set_type_rect();
    pg_shape->add_rect(0, 20, 1000, 80);
  }
  passed = check(FPI.getCoreObsMaxViaHeight(met3, 1000) == 100,
                 "Signal PIN must cap followpin via height while ignoring PDN pins and using min(via_width, via_height) for PRL")
           && passed;

  idb::IdbCellMaster* cell_wide = lef.get_layout()->get_cell_master_list()->set_cell_master("GWIDE_PRL_TEST");
  cell_wide->set_type(idb::CellMasterType::kCore);
  cell_wide->set_width(1000);
  cell_wide->set_height(1800);
  idb::IdbLayerShape* wide_shape = cell_wide->add_obs(nullptr)->add_obs_layer(nullptr)->get_shape();
  wide_shape->set_layer(met3);
  wide_shape->set_type_rect();
  // Decompose the 800x600 wide shape into two abutting 400x600 slices (< 500 DBU individually).
  wide_shape->add_rect(100, 440, 500, 1040);
  wide_shape->add_rect(500, 440, 900, 1040);
  passed = check(FPI.getCoreObsMaxViaHeight(met3, 1000) == 80, "Abutting wide core OBS slices (>500 DBU merged) must enforce the wider PRL spacing tier")
           && passed;

  // Interior shape at dist_y == 80 <= base_spacing (100) must clamp to 2*grid (10) instead of 0 (uncapped),
  // and resolveEffectiveViaSegment must shrink multi-row 1000x300 followpin vias down to 1-row 1000x100.
  idb::IdbCellMaster* cell_close = lef.get_layout()->get_cell_master_list()->set_cell_master("GCLOSE_OBS_TEST");
  cell_close->set_type(idb::CellMasterType::kCore);
  cell_close->set_width(1000);
  cell_close->set_height(1800);
  idb::IdbLayerShape* close_shape = cell_close->add_obs(nullptr)->add_obs_layer(nullptr)->get_shape();
  close_shape->set_layer(met2);
  close_shape->set_type_rect();
  close_shape->add_rect(100, 80, 900, 300);
  passed = check(FPI.getCoreObsMaxViaHeight(met2, 1000) == 10, "Near-edge MET2 OBS within base spacing must return positive minimum cap") && passed;
  PGSegment tall_fp_via;
  tall_fp_via.set_bottom_layer_name("MET1");
  tall_fp_via.set_top_layer_name("MET4");
  tall_fp_via.set_via_width(1000);
  tall_fp_via.set_via_height(320);
  tall_fp_via.mark_followpin_via();
  const std::vector<idb::IdbVia*> close_stack = FPI.getPGViaStack(tall_fp_via);
  passed = check(close_stack.size() == 3 && close_stack[0]->get_name() == "VIA1_1000x100" && close_stack[1]->get_name() == "VIA2_1000x100"
                     && close_stack[2]->get_name() == "VIA3_1000x100",
                 "Multi-row followpin via near <=base_spacing or <1-cut-cap OBS must shrink to single-row 100 DBU instead of staying uncapped")
           && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_lef_service(previous_lef);
  dmInst->set_idb_def_service(previous_def);
  return passed;
}

bool testPrePdnDefRoundTripShadowPGNet(const std::string& directory)
{
  idb::IdbLefService lef;
  idb::IdbDefService pre_pdn_def(lef.get_layout());
  auto* pre_design = pre_pdn_def.get_design();
  pre_design->set_design_name("PRE_PDN_SHADOW");
  pre_design->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(20000, 20000);

  auto* master = lef.get_layout()->get_cell_master_list()->set_cell_master("IO_PAD");
  master->set_type("PAD");
  master->set_width(1000);
  master->set_height(1000);
  master->add_term("VDD");
  auto* pad = pre_design->get_instance_list()->add_instance("u_pad");
  pad->set_cell_master(master);
  pad->set_orient(idb::IdbOrient::kN_R0);
  pad->set_status_fixed();
  pad->set_coodinate(1000, 1000);

  for (const std::string name : {"VDD", "VSS", "DATA"}) {
    pre_design->get_net_list()->add_net(name, idb::IdbConnectType::kSignal);
  }
  pre_design->connectInstancePinToNet("u_pad", "VDD", "VDD");

  // Simulate pre_floorplan -> DEF -> post_floorplan where explicit Verilog PG
  // wires are serialized into NETS and reloaded with has_regular_def_section().
  const std::string pre_def_path = directory + "/pre_pdn_shadow.def";
  idb::DefWrite writer(&pre_pdn_def);
  bool passed = check(writer.writeDb(pre_def_path.c_str()), "Pre-PDN shadow DEF must be written");

  idb::IdbDefService post_def(lef.get_layout());
  idb::DefRead reader(&post_def);
  passed = check(reader.createDb(pre_def_path.c_str()), "Pre-PDN shadow DEF must reload") && passed;

  auto* post_design = post_def.get_design();
  auto* reloaded_vdd = post_design->get_net_list()->find_net("VDD");
  passed = check(reloaded_vdd != nullptr && reloaded_vdd->has_regular_def_section()
                     && post_design->get_special_net_list()->find_net("VDD") == nullptr,
                 "Reloaded pre-PDN DEF must mark VDD with has_regular_def_section() before PDN")
           && passed;

  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&post_def);
  FPInterface::destroyInst();
  initFixture(directory);
  FPDM.getConfig().core_power_net = "VDD";
  FPDM.getConfig().core_ground_net = "VSS";
  FPDM.getDatabase().get_pg_net_list().clear();
  PGNet vdd_net;
  vdd_net.set_name("VDD");
  vdd_net.set_type(PGNetType::kPower);
  vdd_net.add_instance_pin("u_pad", "VDD");
  PGNet vss_net;
  vss_net.set_name("VSS");
  vss_net.set_type(PGNetType::kGround);
  FPDM.getDatabase().get_pg_net_list().push_back(vdd_net);
  FPDM.getDatabase().get_pg_net_list().push_back(vss_net);

  FPI.outputPGNetList();
  passed = check(post_design->get_net_list()->find_net("VDD") == nullptr && post_design->get_net_list()->find_net("VSS") == nullptr
                     && post_design->get_net_list()->find_net("DATA") != nullptr,
                 "Post-PDN export must remove reloaded shadow PG NETS and keep unrelated signal NETS")
           && passed;
  auto* special_vdd = post_design->get_special_net_list()->find_net("VDD");
  passed = check(special_vdd != nullptr && special_vdd->get_instance_pin_list()->contains("VDD", "u_pad"),
                 "Reloaded shadow PG terminal must migrate onto exported SPECIALNETS VDD")
           && passed;

  // Negative check: an existing SPECIALNETS VDD (POWER) plus a regular NETS VDD (SIGNAL)
  // must still be rejected as a SPECIALNETS/NETS name conflict.
  auto* conflict_net = post_design->get_net_list()->add_net("VDD", idb::IdbConnectType::kSignal);
  conflict_net->set_has_regular_def_section();
  bool conflict_rejected = false;
  try {
    validateSupplyName(*post_design, "VDD", idb::IdbConnectType::kPower);
  } catch (const std::runtime_error& error) {
    conflict_rejected = std::string(error.what()).find("SPECIALNETS/NETS name conflict") != std::string::npos;
  }
  passed = check(conflict_rejected, "Existing SPECIALNETS + regular SIGNAL NETS with same PG name must still be rejected") && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_lef_service(previous_lef);
  dmInst->set_idb_def_service(previous_def);
  return passed;
}

}  // namespace

bool testPDNViaExport(const std::string& directory)
{
  bool passed = true;
  passed = testConfiguredRailWidth(directory) && passed;
  passed = testViaMinimumArea(directory) && passed;
  passed = testAdjacentCutSpacing(directory) && passed;
  passed = testFollowpinViaObsClearance(directory) && passed;
  passed = testPrePdnDefRoundTripShadowPGNet(directory) && passed;
  return passed;
}

}  // namespace ifp
