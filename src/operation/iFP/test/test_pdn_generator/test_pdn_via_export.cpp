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
#include "PDNGenerator.hpp"
#include "Utility.hpp"
#include "def_read.h"
#include "def_write.h"
#include "idm.h"
#include "test_pdn_fixtures.hpp"

namespace ifp {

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

}  // namespace

bool testPDNViaExport(const std::string& directory)
{
  bool passed = true;
  passed = testConfiguredRailWidth(directory) && passed;
  passed = testViaMinimumArea(directory) && passed;
  passed = testFollowpinViaObsClearance(directory) && passed;
  return passed;
}

}  // namespace ifp
