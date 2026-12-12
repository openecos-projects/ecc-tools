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
#include <iterator>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "def_read.h"
#include "def_write.h"
#include "idm.h"
#include "test_config_fixtures.hpp"

namespace ifp {

bool testIOCellRingCellsExport(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);

  idb::IdbLayout* layout = lef.get_layout();

  layout->get_units()->set_microns_dbu(1000);
  layout->set_manufacture_grid(5);
  auto* site = layout->get_sites()->add_site_list("SITE");
  site->set_width(1000);
  site->set_height(1000);

  auto* met4 = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->set_layer("MET4", "ROUTING"));
  layout->get_layers()->add_routing_layer(met4);
  met4->set_order(1);
  met4->set_direction(idb::IdbLayerDirection::kHorizontal);
  met4->set_min_width(200);
  met4->set_max_width(10000);
  met4->set_area(100000);

  auto add_term_port = [&](idb::IdbCellMaster* master, const std::string& term_name, idb::IdbConnectType type) {
    idb::IdbTerm* term = master->add_term(term_name);
    term->set_direction(idb::IdbConnectDirection::kInOut);
    term->set_type(type);
    idb::IdbPort* port = term->add_port();
    idb::IdbLayerShape* shape = port->add_layer_shape();
    shape->set_type_rect();
    shape->set_layer(met4);
    shape->add_rect(1000, 2000, 9000, 8000);
  };

  auto* corner = layout->get_cell_master_list()->set_cell_master("CORNER");
  corner->set_type("ENDCAP");
  corner->set_width(10000);
  corner->set_height(10000);

  auto* filler = layout->get_cell_master_list()->set_cell_master("IO_FILL");
  filler->set_type("PAD");
  filler->set_type_pad_filler();
  filler->set_width(1000);
  filler->set_height(10000);

  auto* pvdd = layout->get_cell_master_list()->set_cell_master("PVDD1");
  pvdd->set_type("PAD");
  pvdd->set_width(10000);
  pvdd->set_height(20000);
  add_term_port(pvdd, "VDD", idb::IdbConnectType::kPower);

  auto* pvss = layout->get_cell_master_list()->set_cell_master("PVSS1");
  pvss->set_type("PAD");
  pvss->set_width(10000);
  pvss->set_height(20000);
  add_term_port(pvss, "VSS", idb::IdbConnectType::kGround);

  auto* pvddpoc = layout->get_cell_master_list()->set_cell_master("PVDDPOC");
  pvddpoc->set_type("PAD");
  pvddpoc->set_width(10000);
  pvddpoc->set_height(20000);
  add_term_port(pvddpoc, "POC", idb::IdbConnectType::kGround);
  add_term_port(pvddpoc, "VDD", idb::IdbConnectType::kPower);
  add_term_port(pvddpoc, "VSS", idb::IdbConnectType::kGround);

  auto* sig_master = layout->get_cell_master_list()->set_cell_master("IO_SIG");
  sig_master->set_type("PAD");
  sig_master->set_width(10000);
  sig_master->set_height(20000);
  add_term_port(sig_master, "PAD", idb::IdbConnectType::kSignal);

  idb::IdbDesign* design = def.get_design();
  design->set_design_name("IO_CELL_RING_CELLS");
  design->get_units()->set_microns_dbu(1000);
  {
    idb::IdbPin* pin = design->createOrFindIoPin("sig0");
    pin->set_as_io();
    pin->set_net_name("sig0");
    idb::IdbTerm* term = pin->set_term(nullptr);
    term->set_name("sig0");
    term->set_direction(idb::IdbConnectDirection::kInOut);
    term->set_type(idb::IdbConnectType::kSignal);
    design->connectPinToNet(pin, design->createOrFindNet("sig0", idb::IdbConnectType::kSignal));
    design->get_instance_list()->add_instance("u_sig_0")->set_cell_master(sig_master);
    design->connectInstancePinToNet("u_sig_0", "PAD", "sig0");
  }

  const std::string def_json = directory + "/io_cell_ring_def.json";
  auto write_def_json = [&](int32_t poc_count) {
    std::ofstream(def_json) << R"({
      "corner": {"master": "CORNER"},
      "signal_masters": ["IO_SIG"],
      "power_members": [
        {"master": "PVDD1", "pin": "VDD", "net_pattern": ["VDD"]},
        {"master": "PVSS1", "pin": "VSS", "net_pattern": ["VSS"]}
      ],
      "ring_cells": [{"master": "PVDDPOC", "count": )"
                            << poc_count << R"(}],
      "filler_masters": [{"master": "IO_FILL", "width_micron": 1.0}]
    })";
  };

  auto config = makeTestConfig();
  config["ifp"]["temp_directory_path"] = "ring_cells";
  config["macro_placer"]["file_path"] = "";
  config["die_builder"]["die_size"] = {{"width_micron", 200.0}, {"height_micron", 200.0}};
  config["die_builder"]["margin"] = {{"left_micron", 25.0}, {"right_micron", 25.0}, {"top_micron", 25.0}, {"bottom_micron", 25.0}};
  config["io_placer"] = {{"mode", "io_cell"}, {"io_cell", {{"mode", "auto"}, {"definition_file_path", def_json}}}};
  config["phy_placer"]["well_tap"]["cell_name"] = "";
  config["phy_placer"]["side_endcap"] = {{"left_cell_name", ""}, {"right_cell_name", ""}};
  config["phy_placer"]["edge_endcap"] = nlohmann::json::object();
  config["phy_placer"]["boundary_tap"] = {{"rule_micron", 0.0}};
  config["pdn_generator"] = nlohmann::json::parse(R"({
    "core_power_net": "VDD",
    "core_ground_net": "VSS",
    "io_core_connect": {"enable": false},
    "global_connect": [
      {"net_name": "VDD", "instance_pin_name": "VDD", "is_power": true},
      {"net_name": "VSS", "instance_pin_name": "VSS", "is_power": false},
      {"net_name": "POC", "instance_pin_name": "POC", "is_power": false}
    ]
  })");
  const std::string config_path = directory + "/io_cell_ring_config.json";
  std::ofstream(config_path) << config.dump();

  auto run_pass = [&](int32_t poc_count) {
    write_def_json(poc_count);
    FPI.initFP({{"-config", config_path}});
    bool imported = true;
    const auto& nets = FPDM.getDatabase().get_net_list();
    for (const std::string name : {"VDD", "VSS", "POC"}) {
      const auto net = std::ranges::find_if(nets, [&](const Net& candidate) { return candidate.get_name() == name; });
      const bool power = name == "VDD";
      imported = check(net != nets.end() && net->get_pdn() && net->get_power() == power && net->get_ground() == !power,
                       "Input must load the expected supply type for " + name)
                 && imported;
    }
    FPI.runFP();
    FPI.destroyFP();
    return imported;
  };

  // Two ring cells go on the freest sides, Right and Top.
  bool passed = run_pass(2);
  const std::string capacity_path = directory + "/ring_cells/io_placer/io_capacity.rpt";
  std::ifstream cap2_stream(capacity_path);
  const std::string cap2_text((std::istreambuf_iterator<char>(cap2_stream)), std::istreambuf_iterator<char>());
  passed = check(cap2_text.find("right (DBU): line=180000 power=20000 signal=0 free=150000") != std::string::npos
                     && cap2_text.find("top (DBU): line=180000 power=20000 signal=0 free=150000") != std::string::npos
                     && cap2_text.find("left (DBU): line=180000 power=20000 signal=0 free=160000") != std::string::npos,
                 "checkCapacity must account for ring_cells on the freest sides")
           && passed;
  passed = check(design->get_instance_list()->find_instance("IO_RING_PVDDPOC_0") != nullptr
                     && design->get_instance_list()->find_instance("IO_RING_PVDDPOC_1") != nullptr,
                 "count=2 must create IO_RING_PVDDPOC_0 and IO_RING_PVDDPOC_1")
           && passed;

  // Pass 2: lowering count=1 must remove stale IO_RING_PVDDPOC_1 and keep IO_RING_PVDDPOC_0
  // immediately abutting the Right-edge power package at (180000, 30000) W.
  passed = run_pass(1) && passed;
  std::ifstream cap1_stream(capacity_path);
  const std::string cap1_text((std::istreambuf_iterator<char>(cap1_stream)), std::istreambuf_iterator<char>());
  idb::IdbInstance* poc0 = design->get_instance_list()->find_instance("IO_RING_PVDDPOC_0");
  passed = check(cap1_text.find("right (DBU): line=180000 power=20000 signal=0 free=150000") != std::string::npos
                     && cap1_text.find("top (DBU): line=180000 power=20000 signal=0 free=160000") != std::string::npos && poc0 != nullptr
                     && design->get_instance_list()->find_instance("IO_RING_PVDDPOC_1") == nullptr,
                 "Lowering ring_cells count must delete excess IO_RING_* instances")
           && passed;
  if (poc0 != nullptr) {
    passed = check(poc0->get_coordinate()->get_x() == 180000 && poc0->get_coordinate()->get_y() == 30000 && poc0->get_orient() == idb::IdbOrient::kW_R90
                       && poc0->is_fixed(),
                   "IO_RING_PVDDPOC_0 must be FIXED immediately adjacent to the Right power group")
             && passed;
  }
  passed = check(design->get_io_pin_list()->find_pin("POC") == nullptr && design->get_io_pin_list()->get_pin_num() == 3,
                 "ring_cells must NOT export a top-level POC pin in PINS")
           && passed;

  const std::string def_path = directory + "/io_cell_ring_cells.def";
  passed = check(idb::DefWrite(&def).writeDb(def_path.c_str()), "ring_cells DEF export must succeed") && passed;
  std::ifstream def_stream(def_path);
  const std::string def_text((std::istreambuf_iterator<char>(def_stream)), std::istreambuf_iterator<char>());
  passed = check(def_text.find("IO_RING_PVDDPOC_0 PVDDPOC") != std::string::npos && def_text.find("IO_RING_PVDDPOC_1") == std::string::npos
                     && def_text.find("- POC ( * POC )") != std::string::npos && def_text.find("( PIN POC )") == std::string::npos,
                 "DEF must contain IO_RING_PVDDPOC_0 and SPECIALNET POC without top-level PIN POC")
           && passed;

  idb::IdbDefService reloaded(layout);
  if (check(idb::DefRead(&reloaded).createDb(def_path.c_str()), "ring_cells DEF round-trip must succeed")) {
    dmInst->set_idb_def_service(&reloaded);
    passed = run_pass(2) && passed;
    auto* rerun = reloaded.get_design();
    passed
        = check(rerun->get_instance_list()->find_instance("IO_RING_PVDDPOC_1") != nullptr, "Floorplanning the reloaded DEF must restore the second ring cell")
          && passed;
    for (const std::string name : {"VDD", "VSS", "POC"}) {
      passed = check(rerun->get_special_net_list()->find_net(name) != nullptr && rerun->get_net_list()->find_net(name) == nullptr,
                     "Reload and rerun must preserve " + name + " in SPECIALNETS")
               && passed;
    }
  } else {
    passed = false;
  }

  DataManager::initInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  FPInterface::destroyInst();
  return passed;
}

}  // namespace ifp
