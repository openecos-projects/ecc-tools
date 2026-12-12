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

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "def_write.h"
#include "idm.h"
#include "test_config_fixtures.hpp"

namespace ifp {

bool testInstanceSyncAndRouteHaloAndTracks(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  idb::IdbLayout* layout = lef.get_layout();
  layout->get_units()->set_microns_dbu(1000);
  layout->set_manufacture_grid(5);
  layout->get_die()->add_point(0, 0);
  layout->get_die()->add_point(4000, 4000);

  auto* met1 = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->set_layer("MET1", "ROUTING"));
  layout->get_layers()->add_routing_layer(met1);
  met1->set_order(1);
  met1->set_direction(idb::IdbLayerDirection::kHorizontal);
  met1->set_min_width(100);
  auto* met4 = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->set_layer("MET4", "ROUTING"));
  layout->get_layers()->add_routing_layer(met4);
  met4->set_order(4);
  met4->set_direction(idb::IdbLayerDirection::kVertical);
  met4->set_min_width(200);
  met4->set_max_width(10000);
  met4->set_area(100000);
  auto* via4 = dynamic_cast<idb::IdbLayerCut*>(layout->get_layers()->set_layer("VIA4", "CUT"));
  via4->set_order(5);

  auto add_power_port = [&](idb::IdbCellMaster* master, const std::string& name) {
    idb::IdbTerm* term = master->add_term(name);
    term->set_direction(idb::IdbConnectDirection::kInOut);
    term->set_type(idb::IdbConnectType::kPower);
    idb::IdbLayerShape* shape = term->add_port()->add_layer_shape();
    shape->set_type_rect();
    shape->set_layer(met4);
    shape->add_rect(100, 200, 900, 800);
  };

  auto* fill_a = layout->get_cell_master_list()->set_cell_master("IO_FILL_A");
  fill_a->set_type("PAD");
  fill_a->set_type_pad_filler();
  fill_a->set_width(2000);
  fill_a->set_height(5000);
  add_power_port(fill_a, "VDD");

  auto* fill_b = layout->get_cell_master_list()->set_cell_master("IO_FILL_B");
  fill_b->set_type("PAD");
  fill_b->set_type_pad_filler();
  fill_b->set_width(1000);
  fill_b->set_height(5000);
  add_power_port(fill_b, "VDD");

  auto* corner_a = layout->get_cell_master_list()->set_cell_master("CORNER_A");
  corner_a->set_type("ENDCAP");
  corner_a->set_width(5000);
  corner_a->set_height(5000);
  add_power_port(corner_a, "VDD");

  auto* corner_b = layout->get_cell_master_list()->set_cell_master("CORNER_B");
  corner_b->set_type("ENDCAP");
  corner_b->set_width(4000);
  corner_b->set_height(4000);
  add_power_port(corner_b, "VDD");

  auto* avdd_pad = layout->get_cell_master_list()->set_cell_master("PAD_AVDD");
  avdd_pad->set_type("PAD");
  avdd_pad->set_width(2000);
  avdd_pad->set_height(5000);
  add_power_port(avdd_pad, "VDD1");

  // Macro whose pin includes a higher-order CUT layer (VIA4) above MET4.
  auto* macro_master = layout->get_cell_master_list()->set_cell_master("MACRO_WITH_CUT_PIN");
  macro_master->set_type("BLOCK");
  macro_master->set_width(1000);
  macro_master->set_height(1000);
  {
    idb::IdbTerm* term = macro_master->add_term("VDD");
    term->set_type(idb::IdbConnectType::kPower);
    idb::IdbPort* port = term->add_port();
    idb::IdbLayerShape* m4_shape = port->add_layer_shape();
    m4_shape->set_type_rect();
    m4_shape->set_layer(met4);
    m4_shape->add_rect(100, 100, 300, 300);
    idb::IdbLayerShape* v4_shape = port->add_layer_shape();
    v4_shape->set_type_rect();
    v4_shape->set_layer(via4);
    v4_shape->add_rect(150, 150, 250, 250);
  }

  idb::IdbDesign* design = def.get_design();
  design->set_design_name("SYNC_HALO_TRACKS");
  design->get_units()->set_microns_dbu(1000);

  idb::IdbSpecialNet* vdd_snet = design->get_special_net_list()->add_net("VDD");
  vdd_snet->set_connect_type(idb::IdbConnectType::kPower);
  idb::IdbSpecialNet* avdd_snet = design->get_special_net_list()->add_net("PLL_AVDD");
  avdd_snet->set_connect_type(idb::IdbConnectType::kPower);

  auto* fill_inst = design->createInstance("IO_FILL_0", "IO_FILL_A", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 0, 0);
  design->connectPinToSpecialNet(fill_inst->get_pin("VDD"), vdd_snet);

  auto* corner_inst
      = design->createInstance("IO_CORNER_0", "CORNER_A", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 0, 0);
  design->connectPinToSpecialNet(corner_inst->get_pin("VDD"), vdd_snet);

  auto* rename_inst
      = design->createInstance("OLD_PWR_PAD", "IO_FILL_A", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 0, 0);
  design->connectPinToSpecialNet(rename_inst->get_pin("VDD"), vdd_snet);

  design->createInstance("u_macro", "MACRO_WITH_CUT_PIN", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 1000, 1000);
  design->createInstance("pad_pll_avdd", "PAD_AVDD", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 1000, 0);

  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  FPDM.getConfig().io_placer_mode = IOPlacerMode::kIOCell;
  FPDM.getConfig().macro_routing_halo = 0.2;
  FPDM.getConfig().temp_directory_path = directory + "/sync_halo_tracks";
  FPI.wrapDatabase();
  FPDM.finalizeInput();
  Database& db = FPDM.getDatabase();
  for (Instance& inst : db.get_instance_list()) {
    if (inst.get_name() == "IO_FILL_0") {
      inst.set_master_name("IO_FILL_B");
      inst.set_placement_updated(true);
    } else if (inst.get_name() == "IO_CORNER_0") {
      inst.set_master_name("CORNER_B");
      inst.set_placement_updated(true);
    } else if (inst.get_name() == "u_macro") {
      inst.get_routing_halo_rect().set_rect(800, 800, 2200, 2200);
    }
  }

  db.get_instance_rename_map()["OLD_PWR_PAD"] = "NEW_PWR_PAD";
  FPI.outputInstanceNameChanges();
  bool passed = check(vdd_snet->get_instance_list()->contains("NEW_PWR_PAD") && !vdd_snet->get_instance_list()->contains("OLD_PWR_PAD"),
                      "outputInstanceNameChanges must update IdbSpecialNet internal _instance_map");
  passed = check(design->removeInstanceSafe("NEW_PWR_PAD") && !vdd_snet->get_instance_list()->contains("NEW_PWR_PAD"),
                 "removeInstanceSafe after rename must cleanly remove the renamed instance from IdbSpecialNet")
           && passed;

  FPI.outputIOInstancePlacement();
  passed = check(fill_inst->get_cell_master()->get_name() == "IO_FILL_B" && corner_inst->get_cell_master()->get_name() == "CORNER_B"
                     && vdd_snet->get_instance_pin_list()->get_pin_num() == 2 && vdd_snet->get_instance_pin_list()->get_pin_list()[0]->get_instance() != nullptr
                     && vdd_snet->get_instance_pin_list()->get_pin_list()[1]->get_instance() != nullptr,
                 "Re-mastering IO filler and corner instances must rebind SpecialNet pins without dangling pointers")
           && passed;

  FPI.outputMacroRouteHalo();
  idb::IdbInstance* idb_macro = design->get_instance_list()->find_instance("u_macro");
  passed = check(idb_macro != nullptr && idb_macro->get_route_halo() != nullptr && idb_macro->get_route_halo()->get_layer_top() == met4,
                 "outputMacroRouteHalo must ignore higher-order CUT layers on macro pins and pick MET4")
           && passed;

  Track track;
  track.set_layer_name("MET4");
  track.set_x_offset(200);
  track.set_x_pitch(400);
  track.set_y_offset(200);
  track.set_y_pitch(400);
  db.get_new_track_list().push_back(track);
  FPI.outputTrackList();
  passed = check(met4->get_track_grid_list().size() == 2 && met4->get_track_grid_list()[0]->get_track_num() == 10
                     && met4->get_track_grid_list()[1]->get_track_num() == 10,
                 "outputTrackList must include the outermost in-die track (200..3800 => 10 tracks)")
           && passed;

  PGNet avdd_pg;
  avdd_pg.set_name("PLL_AVDD");
  avdd_pg.set_type(PGNetType::kPower);
  avdd_pg.add_instance_pin("pad_pll_avdd", "VDD1");
  db.get_pg_net_name_to_idx_map()["PLL_AVDD"] = 0;
  db.get_pg_net_list().push_back(avdd_pg);
  FPI.outputPGIOPinList();
  idb::IdbPin* avdd_io = design->get_io_pin_list()->find_pin("PLL_AVDD");
  passed = check(avdd_io != nullptr && avdd_io->is_special_net_pin() && avdd_io->get_term() != nullptr && avdd_io->get_term()->is_special_net(),
                 "Standalone netlist supply PAD bound via scoped PG rule must export a + SPECIAL top-level pin")
           && passed;

  const std::string out_def = directory + "/sync_halo_tracks.def";
  passed = check(idb::DefWrite(&def).writeDb(out_def.c_str()), "DEF export after IO re-mastering and rename must succeed") && passed;

  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  FPInterface::destroyInst();
  return passed;
}

}  // namespace ifp
