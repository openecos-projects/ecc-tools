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
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IdbBlockages.h"
#include "IdbHalo.h"
#include "Logger.hpp"
#include "Utility.hpp"
#include "def_read.h"
#include "def_write.h"
#include "idm.h"
#include "json.hpp"
#include "verilog_write.h"

namespace ifp {

bool check(bool condition, const std::string& message)
{
  if (!condition) {
    FPLOG.warn(Loc::current(), message);
  }
  return condition;
}

nlohmann::json makeTestConfig()
{
  return nlohmann::json::parse(R"({
    "ifp": {"temp_directory_path": "output", "thread_number": 1},
    "macro_placer": {"file_path": "macro.tcl", "macro_placement_halo": 3.0, "macro_routing_halo": 3.0},
    "die_builder": {"mode": "die_size", "site_name": "SITE",
      "die_size": {"width_micron": 20.0, "height_micron": 20.0},
      "margin": {"left_micron": 2.0, "right_micron": 2.0, "top_micron": 2.0, "bottom_micron": 2.0}},
    "io_placer": {},
    "phy_placer": {
      "well_tap": {"cell_name": "TAP", "distance_micron": 10.0},
      "side_endcap": {"left_cell_name": "SIDE", "right_cell_name": "SIDE"},
      "edge_endcap": {"top_cell_name_list": ["EDGE"], "bottom_cell_name_list": ["EDGE"]},
      "boundary_tap": {"top_cell_name_list": ["EDGE"], "bottom_cell_name_list": ["EDGE"], "rule_micron": 5.0}},
    "pdn_generator": {}
  })");
}

namespace {

bool testLegacyMacroConfig(const std::string& directory)
{
  auto config = makeTestConfig();
  std::string path = directory + "/config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;
  for (std::string mode : {"", "auto", "file", "invalid", "unknown_key"}) {
    config["macro_placer"].erase("mode");
    config["macro_placer"].erase("unexpected");
    if (mode == "unknown_key") {
      config["macro_placer"]["unexpected"] = true;
    } else if (!mode.empty()) {
      config["macro_placer"]["mode"] = mode;
    }
    std::ofstream* file = FPUTIL.getOutputFileStream(path);
    FPUTIL.pushStream(file, config.dump(2));
    FPUTIL.closeFileStream(file);
    bool rejected = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    bool expected_rejection = mode == "invalid" || mode == "unknown_key";
    passed = check(rejected == expected_rejection, "Macro config compatibility/validation failed for mode: " + mode) && passed;
    if (!expected_rejection) {
      passed = check(FPDM.getConfig().input_macro_path == directory + "/macro.tcl", "file_path must remain the macro placement source") && passed;
      const auto& settings = FPDM.getConfig();
      passed = check(!settings.macro_adaptive_halo_spacing && !settings.macro_dynamic_halo && !settings.macro_sole_layer_blockage
                         && !settings.macro_placement_halo_explicit && settings.macro_spacing_micron == -1 && settings.macro_route_bottom_layer.empty()
                         && settings.macro_route_top_layer.empty(),
                     "Legacy macro config must leave automatic halo and routing settings disabled")
               && passed;
    }
  }
  config = makeTestConfig();
  config["macro_placer"].update({{"adaptive_halo_spacing", true},
                                 {"dynamic_halo", true},
                                 {"sole_layer_blockage", true},
                                 {"macro_placement_halo_explicit", true},
                                 {"spacing_micron", 19.6},
                                 {"route_bottom_layer", "MET2"},
                                 {"route_top_layer", "MET5"}});
  std::ofstream(path) << config.dump();
  FPI.wrapConfig(config_map);
  const auto& settings = FPDM.getConfig();
  return check(settings.macro_adaptive_halo_spacing && settings.macro_dynamic_halo && settings.macro_sole_layer_blockage
                   && settings.macro_placement_halo_explicit && settings.macro_spacing_micron == 19.6 && settings.macro_route_bottom_layer == "MET2"
                   && settings.macro_route_top_layer == "MET5",
               "Optional macro config fields did not load")
         && passed;
}

bool testRingConfigValidation(const std::string& directory)
{
  const std::string path = directory + "/ring.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  auto expect_rejected = [&](const nlohmann::json& pdn_patch, const std::string& label) {
    auto config = makeTestConfig();
    config["pdn_generator"] = pdn_patch;
    std::ofstream(path) << config.dump();
    bool rejected = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    passed = check(rejected, "Expected pdn_generator.ring config to be rejected: " + label) && passed;
  };

  // Valid single unnamed ring + extend_to_ring: true on stripe and rail.
  {
    auto config = makeTestConfig();
    config["pdn_generator"] = nlohmann::json::parse(R"({
      "ring": [{
        "layers": [
          {"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0},
          {"routing_layer_name": "M5", "width_micron": 2.5, "spacing_micron": 1.5}
        ],
        "core_offset_micron": 3.0
      }],
      "rail": [{"routing_layer_name": "M1", "width_micron": 0.3, "extend_to_ring": true}],
      "stripe": [{"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 1.0, "extend_to_ring": true}],
      "connect_layers": [{"bottom_routing_layer_name": "M4", "top_routing_layer_name": "M5"}]
    })");
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.pg_ring_list.size() == 1 && !cfg.pg_ring_list[0].has_explicit_name()
                       && cfg.pg_ring_list[0].get_offset_mode() == PGRingOffsetMode::kCore
                       && cfg.pg_ring_list[0].get_offsets_micron() == std::array<double, 4>{3.0, 3.0, 3.0, 3.0}
                       && cfg.pg_ring_list[0].get_layers().size() == 2 && cfg.pg_rail_list[0].has_extend_to_ring()
                       && cfg.pg_rail_list[0].get_extend_to_ring_name().empty() && cfg.pg_stripe_list[0].has_extend_to_ring()
                       && cfg.pg_stripe_list[0].get_extend_to_ring_name().empty(),
                   "Single unnamed ring + extend_to_ring=true did not parse cleanly")
             && passed;
  }

  // Valid multi-ring with explicit names, asymmetric pad_offset, single-net single-layer ring without spacing.
  {
    auto config = makeTestConfig();
    config["pdn_generator"] = nlohmann::json::parse(R"({
      "ring": [
        {
          "name": "inner",
          "layers": [{"routing_layer_name": "M4", "width_micron": 2.0}],
          "core_offset_micron": [1.0, 2.0, 3.0, 4.0],
          "nets": ["VDD"]
        },
        {
          "name": "outer",
          "layers": [
            {"routing_layer_name": "M5", "width_micron": 3.0, "spacing_micron": 2.0},
            {"routing_layer_name": "M6", "width_micron": 3.0, "spacing_micron": 2.0}
          ],
          "pad_offset_micron": [5.0, 6.0, 7.0, 8.0],
          "nets": ["VSS", "VDD"]
        }
      ],
      "stripe": [{"routing_layer_name": "M5", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 1.0, "extend_to_ring": "outer"}]
    })");
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.pg_ring_list.size() == 2 && cfg.pg_ring_list[0].get_name() == "inner" && cfg.pg_ring_list[1].get_name() == "outer"
                       && cfg.pg_ring_list[0].get_offsets_micron() == std::array<double, 4>{1.0, 2.0, 3.0, 4.0}
                       && cfg.pg_ring_list[1].get_offset_mode() == PGRingOffsetMode::kPad
                       && cfg.pg_ring_list[1].get_offsets_micron() == std::array<double, 4>{5.0, 6.0, 7.0, 8.0}
                       && cfg.pg_stripe_list[0].get_extend_to_ring_name() == "outer",
                   "Multi-ring config did not parse cleanly")
             && passed;
  }

  // Legacy object-shaped ring must be rejected.
  expect_rejected(nlohmann::json::parse(R"({"ring": {"horizontal_layer": "M5", "vertical_layer": "M4", "width_micron": 2.0}})"),
                  "legacy object-shaped ring");
  // Missing offset or specifying both offsets.
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}]}]})"),
                  "missing offset");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0, "pad_offset_micron": 1.0}]})"),
                  "both core and pad offset");
  // Negative offset or wrong array length.
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": -1.0}]})"),
                  "negative offset");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": [1.0, 2.0]}]})"),
                  "2-element offset array");
  // Multi-ring missing explicit name or duplicate names.
  expect_rejected(nlohmann::json::parse(R"({"ring": [
    {"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0},
    {"layers": [{"routing_layer_name": "M5", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 2.0}
  ]})"),
                  "multi-ring without explicit names");
  expect_rejected(nlohmann::json::parse(R"({"ring": [
    {"name": "dup", "layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0},
    {"name": "dup", "layers": [{"routing_layer_name": "M5", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 2.0}
  ]})"),
                  "duplicate ring names");
  // Ambiguous extend_to_ring=true with multiple rings, unknown target, or no rings.
  expect_rejected(nlohmann::json::parse(R"({
    "ring": [
      {"name": "a", "layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0},
      {"name": "b", "layers": [{"routing_layer_name": "M5", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 2.0}
    ],
    "stripe": [{"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 10.0, "offset_micron": 1.0, "extend_to_ring": true}]
  })"),
                  "extend_to_ring=true with multiple rings");
  expect_rejected(nlohmann::json::parse(R"({
    "ring": [{"name": "a", "layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0}],
    "stripe": [{"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 10.0, "offset_micron": 1.0, "extend_to_ring": "missing"}]
  })"),
                  "unknown extend_to_ring name");
  expect_rejected(nlohmann::json::parse(R"({
    "stripe": [{"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 10.0, "offset_micron": 1.0, "extend_to_ring": true}]
  })"),
                  "extend_to_ring with no ring");
  // Missing spacing on multi-net ring, duplicate layer, single-layer extend_to_boundary, unknown key.
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0}], "core_offset_micron": 1.0}]})"),
                  "missing spacing_micron on multi-net ring");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [
    {"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0},
    {"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}
  ], "core_offset_micron": 1.0}]})"),
                  "duplicate layer inside ring");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0, "extend_to_boundary": true}]})"),
                  "single-layer extend_to_boundary");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0, "bogus": 1}]})"),
                  "unknown key inside ring");

  return passed;
}

bool testIOCellSupplyNets(const std::string& directory)
{
  auto config = makeTestConfig();
  config["macro_placer"]["file_path"] = "";
  config["pdn_generator"]["global_connect"] = nlohmann::json::parse(R"([
    {"net_name":"CORE_PWR", "instance_pin_name":"PWR", "is_power":true},
    {"net_name":"CORE_PWR", "instance_pin_name":"PWR2", "is_power":true},
    {"net_name":"CORE_GND", "instance_pin_name":"GND", "is_power":false},
    {"net_name":"IO_PWR", "instance_pin_name":"PWRIO", "is_power":true},
    {"net_name":"IO_GND", "instance_pin_name":"GNDIO", "is_power":false}
  ])");
  const std::string path = directory + "/supply.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  auto* design = def.get_design();
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  design->get_units()->set_microns_dbu(1000);
  design->createOrFindNet("IO_PWR", idb::IdbConnectType::kSignal);
  design->createOrFindSpecialNet("IO_GND", idb::IdbConnectType::kGround);

  bool passed = true;
  for (const std::string mode : {"io_pin", "io_cell", "io_cell"}) {
    config["io_placer"]["mode"] = mode;
    std::ofstream(path) << config.dump();
    FPI.input(config_map);
    std::map<std::string, idb::IdbConnectType> expected{{"IO_PWR", idb::IdbConnectType::kSignal}};
    if (mode == "io_cell") {
      expected.emplace("CORE_PWR", idb::IdbConnectType::kPower);
      expected.emplace("CORE_GND", idb::IdbConnectType::kGround);
    }
    std::map<std::string, idb::IdbConnectType> actual;
    for (auto* net : design->get_net_list()->get_net_list()) {
      actual.emplace(net->get_net_name(), net->get_connect_type());
    }
    passed = check(actual == expected && FPDM.getDatabase().get_net_list().size() == expected.size() + 1, "Unexpected supply nets after " + mode + " input")
             && passed;
  }
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testMacroPlacementRoundTrip(const std::string& directory)
{
  const std::string lef_path = directory + "/placement.lef";
  const std::string def_path = directory + "/placement.def";
  const std::string config_path = directory + "/placement.json";
  const std::string tcl_path = directory + "/macro_location.tcl";
  std::ofstream lef(lef_path);
  lef << R"(VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
MANUFACTURINGGRID 0.005 ;
LAYER wireA
  TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ; SPACING 0.1 ;
END wireA
LAYER contact
  TYPE CUT ; SPACING 0.1 ;
END contact
LAYER wireB
  TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.2 ; WIDTH 0.1 ; SPACING 0.1 ;
END wireB
SITE SITE
  CLASS CORE ; SIZE 1 BY 1 ;
END SITE
MACRO memory
  CLASS BLOCK ; SIZE 40 BY 34 ; SYMMETRY X Y ;
)";
  for (int idx = 0; idx < 80; ++idx) {
    double start = 4 + idx * 0.4;
    lef << "  PIN data" << idx << " DIRECTION INPUT ; USE SIGNAL ; PORT LAYER wireB ; RECT " << start << " 0 " << start + 0.1 << " 0.2 ; END END data" << idx
        << "\n";
  }
  lef << "  OBS LAYER wireA ; RECT 0 0 40 34 ; END\nEND memory\nEND LIBRARY\n";
  lef.close();
  std::ofstream def(def_path);
  def << R"(VERSION 5.8 ;
DESIGN placement ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 300000 300000 ) ;
)";
  for (int row = 0; row < 260; ++row) {
    def << "ROW row" << row << " SITE 20000 " << 20000 + row * 1000 << " N DO 260 BY 1 STEP 1000 0 ;\n";
  }
  def << R"(COMPONENTS 2 ;
- lower memory + UNPLACED ;
- upper memory + FIXED ( 210000 210000 ) N ;
END COMPONENTS
END DESIGN
)";
  def.close();
  if (!check(dmInst->readLef(std::vector<std::string>{lef_path}) && dmInst->readDef(def_path), "Read placement fixture")) {
    return false;
  }
  auto config = makeTestConfig();
  config["ifp"]["temp_directory_path"] = "placement";
  config["macro_placer"].update({{"file_path", ""}, {"adaptive_halo_spacing", true}, {"route_bottom_layer", "wireA"}, {"route_top_layer", "wireB"}});
  config["die_builder"]["die_size"] = {{"width_micron", 300.0}, {"height_micron", 300.0}};
  for (auto& margin : config["die_builder"]["margin"]) {
    margin = 20.0;
  }
  config["io_placer"]["io_pin"]["io_layer_list"] = {"wireA", "wireB"};
  config["phy_placer"]["well_tap"]["cell_name"] = "";
  config["phy_placer"]["side_endcap"] = {{"left_cell_name", ""}, {"right_cell_name", ""}};
  config["phy_placer"]["edge_endcap"] = nlohmann::json::object();
  config["phy_placer"]["boundary_tap"] = {{"rule_micron", 0.0}};
  std::ofstream(config_path) << config.dump();
  FPDM.getDatabase().get_new_track_list().emplace_back();
  FPI.initFP({{"-config", config_path}});
  bool passed = check(FPDM.getDatabase().get_new_track_list().empty(), "Discard generated tracks from the previous floorplan");
  FPI.runMacroPlacement();
  auto* design = dmInst->get_idb_design();
  passed = check(dmInst->saveMacroTCL(tcl_path), "Save macro placement") && passed;
  std::ifstream tcl(tcl_path);
  for (auto* instance : design->get_instance_list()->get_instance_list()) {
    auto* point = instance->get_coordinate();
    passed = check(instance->is_fixed() && point->get_x() % 5 == 0 && point->get_y() % 5 == 0 && point->get_x() >= 20000 && point->get_x() <= 240000
                       && point->get_y() >= 20000 && point->get_y() <= 246000,
                   "Immediate FIXED commit on the manufacturing grid")
             && passed;
    std::string command, name, orient, status;
    double horizontal = 0, vertical = 0;
    tcl >> command >> name >> horizontal >> vertical >> orient;
    std::getline(tcl >> std::ws, status);
    passed
        = check(command == "placeInstance" && name == instance->get_name() && std::llround(horizontal * 1000) == point->get_x()
                    && std::llround(vertical * 1000) == point->get_y() && !orient.empty() && status == "setInstancePlacementStatus -status fixed -name " + name,
                "TCL placement and fixed status")
          && passed;
  }
  FPI.destroyFP();
  config["macro_placer"].update({{"file_path", tcl_path}, {"dynamic_halo", true}, {"sole_layer_blockage", true}});
  std::ofstream(config_path) << config.dump();
  FPI.initFP({{"-config", config_path}});
  FPI.runFP();
  FPI.destroyFP();
  DataManager::initInst();
  for (auto* instance : design->get_instance_list()->get_instance_list()) {
    auto* halo = instance->get_halo();
    passed = check(instance->is_fixed() && halo && halo->get_extend_bottom() != halo->get_extend_top(), "Asymmetric macro halo after TCL import") && passed;
  }
  const auto blockages = design->get_blockage_list()->get_blockage_list();
  passed = check(blockages.size() == 2, "One sole-layer blockage per macro") && passed;
  for (auto* blockage : blockages) {
    auto* route = dynamic_cast<idb::IdbRoutingBlockage*>(blockage);
    passed = check(route && route->is_except_pgnet() && route->get_layer_name() == "wireB", "Unexpected sole-layer blockage") && passed;
  }
  const std::string output = directory + "/placement_out.def";
  passed = check(idb::DefWrite(dmInst->get_idb_def_service()).writeDb(output.c_str()), "Write placed DEF") && passed;
  std::ifstream stream(output);
  const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
  passed = check(text.find("+ HALO") != std::string::npos && text.find("EXCEPTPGNET") != std::string::npos, "Missing DEF routing constraints") && passed;
  dmInst->reset();
  FPInterface::destroyInst();
  return passed;
}

bool testFailedRunCleanup()
{
  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  FPDM.getConfig().die_mode = DieMode::kDieUtil;
  FPDM.getConfig().die_utilization = 0.0;
  bool rejected = false;
  try {
    FPI.runFP();
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  bool passed = check(rejected, "Invalid floorplan must fail");
  // There is intentionally no IDB design: exporting partial data here would fail.
  FPI.destroyFP();
  FPInterface::destroyInst();
  return passed;
}

}  // namespace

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

  auto* aux_pad = layout->get_cell_master_list()->set_cell_master("PAD_AUX");
  aux_pad->set_type("PAD");
  aux_pad->set_width(2000);
  aux_pad->set_height(5000);
  add_power_port(aux_pad, "VDD1");

  // Macro whose pin includes a higher-order CUT layer (VIA4) above MET4.
  auto* macro_master = layout->get_cell_master_list()->set_cell_master("MACRO_WITH_CUT_PIN");
  macro_master->set_type("BLOCK");
  macro_master->set_width(1000);
  macro_master->set_height(1000);
  auto* clock = macro_master->add_term("CK");
  clock->set_type(idb::IdbConnectType::kClock);
  clock->set_direction(idb::IdbConnectDirection::kInput);
  auto* signal = clock->add_port()->add_layer_shape();
  signal->set_type_rect();
  signal->set_layer(met1);
  signal->add_rect(100, 100, 300, 200);
  signal->add_rect(300, 200, 500, 300);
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
  idb::IdbSpecialNet* aux_snet = design->get_special_net_list()->add_net("AUX_VDD");
  aux_snet->set_connect_type(idb::IdbConnectType::kPower);

  auto* fill_inst = design->createInstance("IO_FILL_0", "IO_FILL_A", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 0, 0);
  design->connectPinToSpecialNet(fill_inst->get_pin("VDD"), vdd_snet);

  auto* corner_inst
      = design->createInstance("IO_CORNER_0", "CORNER_A", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 0, 0);
  design->connectPinToSpecialNet(corner_inst->get_pin("VDD"), vdd_snet);

  auto* rename_inst
      = design->createInstance("OLD_PWR_PAD", "IO_FILL_A", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 0, 0);
  design->connectPinToSpecialNet(rename_inst->get_pin("VDD"), vdd_snet);

  auto* macro = design->createInstance("u_macro", "MACRO_WITH_CUT_PIN", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0,
                                       1000, 1000);
  const bool pg_pin_was_lazy = macro != nullptr && macro->find_existing_pin("VDD") == nullptr;
  design->createInstance("u_pad_aux_vdd", "PAD_AUX", idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 1000, 0);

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
      inst.get_placement_halo_rect().set_rect(900, 600, 2100, 2100);
      db.get_macro_routing_blockage_list().push_back({"MET4", inst.get_bounding_rect(), true});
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
  FPI.outputMacroHalo();
  FPI.outputMacroRoutingBlockages();
  FPI.outputMacroRoutingBlockages();
  const auto& imported = db.get_cell_master_map().at("MACRO_WITH_CUT_PIN");
  passed = check(imported.get_block() && imported.get_sequential() && imported.get_signal_pin_count() == 1
                     && imported.get_pin_directions().at("CK") == IOPinDirection::kInput && imported.get_signal_pin_shapes().size() == 2
                     && imported.get_pin_centers_dbu().at("CK") == std::make_pair(300.0, 200.0) && imported.get_obs_only_shapes().empty()
                     && imported.get_obstruction_shapes().size() == 2 && imported.get_pg_pin_shapes().size() == 1,
                 "Signal geometry must remain separate from PG and OBS geometry")
           && passed;
  auto blockages = design->get_blockage_list()->get_blockage_list();
  auto* route = blockages.size() == 1 ? dynamic_cast<idb::IdbRoutingBlockage*>(blockages.front()) : nullptr;
  passed = check(route && route->get_layer() == met4 && route->is_except_pgnet() && route->get_rect_num() == 1,
                 "Repeated macro export must produce one EXCEPTPGNET blockage")
           && passed;
  idb::IdbInstance* idb_macro = design->get_instance_list()->find_instance("u_macro");
  passed = check(idb_macro && idb_macro->get_halo() && idb_macro->get_halo()->get_extend_bottom() == 400 && idb_macro->get_halo()->get_extend_top() == 100,
                 "Macro DEF output must use the asymmetric placement halo")
           && passed;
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

  PGNet aux_pg;
  aux_pg.set_name("AUX_VDD");
  aux_pg.set_type(PGNetType::kPower);
  aux_pg.add_instance_pin("u_pad_aux_vdd", "VDD1");
  db.get_pg_net_name_to_idx_map()["AUX_VDD"] = 0;
  db.get_pg_net_list().push_back(aux_pg);
  FPI.outputPGIOPinList();
  idb::IdbPin* aux_io = design->get_io_pin_list()->find_pin("AUX_VDD");
  passed = check(aux_io != nullptr && aux_io->is_special_net_pin() && aux_io->get_term() != nullptr && aux_io->get_term()->is_special_net(),
                 "Standalone netlist supply PAD bound via scoped PG rule must export a + SPECIAL top-level pin")
           && passed;
  auto* macro_pin = macro == nullptr ? nullptr : macro->find_existing_pin("VDD");
  passed = check(pg_pin_was_lazy && macro_pin != nullptr && macro_pin->get_port_box_list().size() == 2,
                 "iFP must wrap the placed macro's initially lazy PG pin with both port shapes")
           && passed;

  const std::string out_def = directory + "/sync_halo_tracks.def";
  passed = check(idb::DefWrite(&def).writeDb(out_def.c_str()), "DEF export after IO re-mastering and rename must succeed") && passed;

  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  FPInterface::destroyInst();
  return passed;
}

bool testIOCellUnplacedSignalPinExport(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  constexpr int32_t kGrid = 5;
  idb::IdbLayout* layout = lef.get_layout();
  layout->get_units()->set_microns_dbu(1000);
  layout->set_manufacture_grid(kGrid);
  layout->get_die()->add_point(0, 0);
  layout->get_die()->add_point(200000, 200000);

  auto add_routing = [&](const std::string& name, idb::IdbLayerDirection dir, int32_t min_w, int32_t max_w, int32_t area) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->set_layer(name, "ROUTING"));
    layout->get_layers()->add_routing_layer(layer);
    layer->set_direction(dir);
    layer->set_min_width(min_w);
    layer->set_max_width(max_w);
    layer->set_area(area);
    return layer;
  };
  auto* met5 = add_routing("MET5", idb::IdbLayerDirection::kHorizontal, 100, 10000, 52000);
  auto* met6 = add_routing("MET6", idb::IdbLayerDirection::kVertical, 400, 20000, 400000);

  auto add_term_rect = [](idb::IdbCellMaster* master, const std::string& term_name, idb::IdbLayer* layer, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                          idb::IdbConnectType type = idb::IdbConnectType::kSignal) {
    idb::IdbTerm* term = master->findTerm(term_name);
    if (term == nullptr) {
      term = master->add_term(term_name);
      term->set_direction(idb::IdbConnectDirection::kInOut);
      term->set_type(type);
    }
    idb::IdbLayerShape* shape = term->add_port()->add_layer_shape();
    shape->set_type_rect();
    shape->set_layer(layer);
    shape->add_rect(x0, y0, x1, y1);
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

  auto* vdd_master = layout->get_cell_master_list()->set_cell_master("IO_VDD");
  vdd_master->set_type("PAD");
  vdd_master->set_width(10000);
  vdd_master->set_height(10000);
  add_term_rect(vdd_master, "VDD", met6, 1000, 1000, 9000, 9000, idb::IdbConnectType::kPower);

  auto* wide_sig = layout->get_cell_master_list()->set_cell_master("IO_SIG_WIDE");
  wide_sig->set_type("PAD");
  wide_sig->set_width(30000);
  wide_sig->set_height(30000);
  add_term_rect(wide_sig, "PAD", met5, 2000, 2000, 8000, 8000);
  add_term_rect(wide_sig, "PAD", met6, 2000, 1000, 28000, 27000);

  auto* narrow_sig = layout->get_cell_master_list()->set_cell_master("IO_SIG_NARROW");
  narrow_sig->set_type("PAD");
  narrow_sig->set_width(10000);
  narrow_sig->set_height(10000);
  add_term_rect(narrow_sig, "PAD", met6, 4800, 2000, 5200, 7000);

  idb::IdbDesign* design = def.get_design();
  design->set_design_name("IO_CELL_PORTS");
  design->get_units()->set_microns_dbu(1000);
  auto add_pin = [&](const std::string& name, idb::IdbConnectType type) {
    idb::IdbPin* pin = design->createOrFindIoPin(name);
    pin->set_as_io();
    pin->set_net_name(name);
    idb::IdbTerm* term = pin->set_term(nullptr);
    term->set_name(name);
    term->set_direction(idb::IdbConnectDirection::kInOut);
    term->set_type(type);
    design->connectPinToNet(pin, design->createOrFindNet(name, type));
    return pin;
  };
  add_pin("VDD", idb::IdbConnectType::kPower);

  const std::vector<std::tuple<std::string, std::string, idb::IdbCellMaster*>> pads = {
      {"sig0", "u_pad_0", wide_sig},
      {"sig1", "u_pad_1", wide_sig},
      {"sig2", "u_pad_2", wide_sig},
      {"sig_narrow", "u_pad_narrow", narrow_sig},
  };
  for (const auto& [pin_name, inst_name, master] : pads) {
    idb::IdbPin* pin = add_pin(pin_name, idb::IdbConnectType::kSignal);
    if (pin_name == "sig0") {
      // Seed a stale FIXED physical port on sig0 to ensure io_cell mode strips it.
      idb::IdbTerm* term = pin->get_term();
      term->set_placement_status_fix();
      term->set_has_port(true);
      idb::IdbPort* stale_port = term->add_port();
      stale_port->set_placement_status_fix();
      stale_port->set_orient(idb::IdbOrient::kN_R0);
      stale_port->set_coordinate(50000, 50000);
      idb::IdbLayerShape* stale_shape = stale_port->add_layer_shape();
      stale_shape->set_type_rect();
      stale_shape->set_layer(met6);
      stale_shape->add_rect(-200, -200, 200, 200);
      pin->set_location(50000, 50000);
      pin->set_orient(idb::IdbOrient::kN_R0);
      pin->set_bounding_box();
    }
    design->get_instance_list()->add_instance(inst_name)->set_cell_master(master);
    design->connectInstancePinToNet(inst_name, "PAD", pin_name);
  }

  const std::string def_json = directory + "/io_cell_def.json";
  std::ofstream(def_json) << R"({
    "corner": {"master": "CORNER"},
    "signal_masters": ["IO_SIG_WIDE", "IO_SIG_NARROW"],
    "power_members": [{"master": "IO_VDD", "pin": "VDD", "net_pattern": ["VDD"]}],
    "filler_masters": [{"master": "IO_FILL", "width_micron": 1.0}]
  })";

  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  FPDM.getConfig().io_placer_mode = IOPlacerMode::kIOCell;
  FPDM.getConfig().io_cell_mode = PlacementMode::kAuto;
  FPDM.getConfig().io_cell_definition_file = def_json;
  FPDM.getConfig().core_power_net = "VDD";

  FPDM.getConfig().temp_directory_path = directory + "/signal_pin_export";
  FPI.wrapDatabase();
  FPDM.finalizeInput();
  Database& db = FPDM.getDatabase();
  db.get_die().set_rect(0, 0, 200000, 200000);

  FPI.runSimpleFP();
  FPI.outputIOInstancePlacement();

  const std::string def_path = directory + "/io_cell_ports.def";
  bool passed = check(design->get_io_pin_list()->find_pin("VDD") == nullptr, "PG pin must remain excluded from PINS");
  for (const auto& [pin_name, inst_name, master] : pads) {
    idb::IdbPin* mem_pin = design->get_io_pin_list()->find_pin(pin_name);
    passed = check(mem_pin != nullptr && mem_pin->get_location()->is_negative() && !mem_pin->get_term()->is_placed() && !mem_pin->get_term()->is_port_exist()
                       && mem_pin->get_port_box_list().empty(),
                   "In-memory signal pin must be unplaced without port geometry: " + pin_name)
             && passed;
  }
  passed = check(idb::DefWrite(&def).writeDb(def_path.c_str()), "IO-cell DEF export must succeed") && passed;

  std::ifstream def_stream(def_path);
  const std::string def_text((std::istreambuf_iterator<char>(def_stream)), std::istreambuf_iterator<char>());
  const auto pins_pos = def_text.find("PINS 4 ;");
  const auto end_pins_pos = def_text.find("END PINS", pins_pos == std::string::npos ? 0 : pins_pos);
  const std::string pins_section
      = (pins_pos != std::string::npos && end_pins_pos != std::string::npos) ? def_text.substr(pins_pos, end_pins_pos - pins_pos) : "";
  passed = check(!pins_section.empty() && pins_section.find("+ PORT") == std::string::npos && pins_section.find("+ LAYER") == std::string::npos
                     && pins_section.find("+ FIXED") == std::string::npos && pins_section.find("+ PLACED") == std::string::npos
                     && pins_section.find("+ UNPLACED") == std::string::npos,
                 "DEF PINS section must omit PORT/LAYER/placement clauses on signal IO pins")
           && passed;

  idb::IdbDefService reloaded(layout);
  passed = check(idb::DefRead(&reloaded).createDb(def_path.c_str()), "IO-cell DEF round-trip must succeed") && passed;
  idb::IdbDesign* rd = reloaded.get_design();
  passed = check(rd->get_io_pin_list()->get_pin_num() == 4, "Reloaded DEF must contain only the 4 signal PINS") && passed;

  std::set<idb::IdbOrient> orients;
  for (const auto& [pin_name, inst_name, master] : pads) {
    idb::IdbPin* pin = rd->get_io_pin_list()->find_pin(pin_name);
    idb::IdbInstance* inst = rd->get_instance_list()->find_instance(inst_name);
    if (!check(pin != nullptr && inst != nullptr && inst->has_placed() && !pin->get_term()->is_port_exist() && pin->get_term()->get_port_list().empty()
                   && pin->get_port_box_list().empty() && !pin->get_term()->is_placed() && pin->get_location()->is_negative(),
               "Reloaded signal pin must remain unplaced without PORT shapes: " + pin_name)) {
      passed = false;
      continue;
    }
    orients.insert(inst->get_orient());
  }
  passed = check(orients.size() == 4, "Signal PADs must exercise all four ring orientations N/W/S/E") && passed;

  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  FPInterface::destroyInst();
  return passed;
}

bool testIOCellPGPhysicalPinExport(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);

  constexpr int32_t kGrid = 5;
  idb::IdbLayout* layout = lef.get_layout();
  layout->get_units()->set_microns_dbu(1000);
  layout->set_manufacture_grid(kGrid);
  layout->get_die()->add_point(0, 0);
  layout->get_die()->add_point(200000, 200000);

  auto add_routing = [&](const std::string& name, idb::IdbLayerDirection dir, int32_t order, int32_t min_w, int32_t max_w, int32_t area) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->set_layer(name, "ROUTING"));
    layout->get_layers()->add_routing_layer(layer);
    layer->set_order(order);
    layer->set_direction(dir);
    layer->set_min_width(min_w);
    layer->set_max_width(max_w);
    layer->set_area(area);
    return layer;
  };
  auto* met4 = add_routing("MET4", idb::IdbLayerDirection::kHorizontal, 1, 200, 10000, 100000);
  auto* met6 = add_routing("MET6", idb::IdbLayerDirection::kVertical, 2, 400, 20000, 400000);

  auto add_term_port = [](idb::IdbCellMaster* master, const std::string& term_name, idb::IdbLayer* layer, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                          idb::IdbConnectType type, idb::IdbPortClass port_class = idb::IdbPortClass::kNone) {
    idb::IdbTerm* term = master->findTerm(term_name);
    if (term == nullptr) {
      term = master->add_term(term_name);
      term->set_direction(idb::IdbConnectDirection::kInOut);
      term->set_type(type);
    }
    idb::IdbPort* port = term->add_port();
    port->set_port_class(port_class);
    idb::IdbLayerShape* shape = port->add_layer_shape();
    shape->set_type_rect();
    shape->set_layer(layer);
    shape->add_rect(x0, y0, x1, y1);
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

  auto* io_vdd = layout->get_cell_master_list()->set_cell_master("IO_VDD");
  io_vdd->set_type("PAD");
  io_vdd->set_width(10000);
  io_vdd->set_height(20000);
  // Non-core port is intentionally smaller than the CLASS CORE port on the same
  // layer to verify non-core port preference.
  add_term_port(io_vdd, "VDD", met4, 1000, 2000, 9000, 8000, idb::IdbConnectType::kPower);
  add_term_port(io_vdd, "VDD", met4, 0, 10000, 10000, 20000, idb::IdbConnectType::kPower, idb::IdbPortClass::kCore);

  auto* io_vss = layout->get_cell_master_list()->set_cell_master("IO_VSS");
  io_vss->set_type("PAD");
  io_vss->set_width(10000);
  io_vss->set_height(20000);
  add_term_port(io_vss, "VSS", met4, 0, 0, 10000, 10000, idb::IdbConnectType::kGround);
  add_term_port(io_vss, "VSS", met6, 2000, 2000, 8000, 12000, idb::IdbConnectType::kGround);

  auto* sig_master = layout->get_cell_master_list()->set_cell_master("IO_SIG");
  sig_master->set_type("PAD");
  sig_master->set_width(10000);
  sig_master->set_height(20000);
  add_term_port(sig_master, "PAD", met6, 2000, 2000, 8000, 12000, idb::IdbConnectType::kSignal);

  idb::IdbDesign* design = def.get_design();
  design->set_design_name("IO_CELL_PG_PINS");
  design->get_units()->set_microns_dbu(1000);
  design->createOrFindNet("VDD", idb::IdbConnectType::kPower);
  design->createOrFindNet("VSS", idb::IdbConnectType::kGround);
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

  const std::string def_json = directory + "/io_cell_pg_def.json";
  std::ofstream(def_json) << R"({
    "corner": {"master": "CORNER"},
    "signal_masters": ["IO_SIG"],
    "power_members": [
      {"master": "IO_VDD", "pin": "VDD", "net_pattern": ["VDD"]},
      {"master": "IO_VSS", "pin": "VSS", "net_pattern": ["VSS"]}
    ],
    "filler_masters": [{"master": "IO_FILL", "width_micron": 1.0}]
  })";

  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  FPDM.getConfig().io_placer_mode = IOPlacerMode::kIOCell;
  FPDM.getConfig().io_cell_mode = PlacementMode::kAuto;
  FPDM.getConfig().io_cell_definition_file = def_json;
  FPDM.getConfig().core_power_net = "VDD";
  FPDM.getConfig().core_ground_net = "VSS";
  {
    PGGlobalConnect vdd_rule;
    vdd_rule.set_net_name("VDD");
    vdd_rule.set_pin_name("VDD");
    vdd_rule.set_net_type(PGNetType::kPower);
    FPDM.getConfig().pg_connect_list.push_back(vdd_rule);

    PGGlobalConnect vss_rule;
    vss_rule.set_net_name("VSS");
    vss_rule.set_pin_name("VSS");
    vss_rule.set_net_type(PGNetType::kGround);
    FPDM.getConfig().pg_connect_list.push_back(vss_rule);
  }

  FPDM.getConfig().temp_directory_path = directory + "/pg_pin_export";
  FPI.wrapDatabase();
  FPDM.finalizeInput();
  Database& db = FPDM.getDatabase();
  db.get_die().set_rect(0, 0, 200000, 200000);

  FPI.runSimpleFP();
  bool passed = check(design->get_io_pin_list()->find_pin("VDD") == nullptr && design->get_io_pin_list()->find_pin("VSS") == nullptr,
                      "runSimpleFP must not emit PG physical pins before PDN");

  auto add_pg_net = [&](const std::string& name, PGNetType type) {
    PGNet pg_net;
    pg_net.set_name(name);
    pg_net.set_type(type);
    for (const Instance& instance : db.get_instance_list()) {
      if (instance.get_placed() && !instance.is_delete_instance() && instance.get_io_cell_net_name() == name) {
        pg_net.add_instance_pin(instance.get_name(), instance.get_io_cell_pin_name());
      }
    }
    const int32_t idx = static_cast<int32_t>(db.get_pg_net_list().size());
    db.get_pg_net_list().push_back(pg_net);
    db.get_pg_net_name_to_idx_map()[name] = idx;
  };
  add_pg_net("VDD", PGNetType::kPower);
  add_pg_net("VSS", PGNetType::kGround);

  FPI.output();
  // Re-wrapping IO pins and exporting again must remain idempotent.
  FPI.wrapIOPinList();
  FPI.output();

  const std::string def_path = directory + "/io_cell_pg_pins.def";
  passed = check(idb::DefWrite(&def).writeDb(def_path.c_str()), "PG physical pin DEF export must succeed") && passed;

  std::ifstream def_stream(def_path);
  const std::string def_text((std::istreambuf_iterator<char>(def_stream)), std::istreambuf_iterator<char>());
  passed = check(def_text.find("- VDD + NET VDD + SPECIAL + DIRECTION INOUT  + USE POWER") != std::string::npos,
                 "DEF must export VDD as + SPECIAL + DIRECTION INOUT + USE POWER")
           && passed;
  passed = check(def_text.find("- VSS + NET VSS + SPECIAL + DIRECTION INOUT  + USE GROUND") != std::string::npos,
                 "DEF must export VSS as + SPECIAL + DIRECTION INOUT + USE GROUND")
           && passed;
  passed = check(def_text.find("( PIN VDD )") != std::string::npos && def_text.find("( PIN VSS )") != std::string::npos,
                 "SPECIALNETS must list ( PIN VDD ) and ( PIN VSS )")
           && passed;

  idb::IdbDefService reloaded(layout);
  passed = check(idb::DefRead(&reloaded).createDb(def_path.c_str()), "PG physical pin DEF round-trip must succeed") && passed;
  idb::IdbDesign* rd = reloaded.get_design();
  passed = check(rd->get_io_pin_list()->get_pin_num() == 3, "Reloaded DEF must contain sig0, VDD, and VSS PINS") && passed;

  auto verify_pg_pin = [&](const std::string& net_name, const std::string& master_name, const std::string& expected_layer, idb::IdbConnectType expected_type,
                           bool exclude_core_port) {
    idb::IdbPin* pin = rd->get_io_pin_list()->find_pin(net_name);
    idb::IdbSpecialNet* snet = rd->get_special_net_list()->find_net(net_name);
    if (!check(pin != nullptr && snet != nullptr && pin->is_special_net_pin() && pin->get_net() == nullptr && pin->get_special_net() == snet
                   && pin->get_term()->is_special_net() && pin->get_term()->is_port_exist()
                   && pin->get_term()->get_direction() == idb::IdbConnectDirection::kInOut && pin->get_term()->get_type() == expected_type
                   && snet->get_io_pin_list()->find_pin(net_name) == pin,
               "Reloaded PG pin metadata/special-net binding mismatch: " + net_name)) {
      return false;
    }

    std::vector<idb::IdbInstance*> pads;
    std::set<idb::IdbOrient> orients;
    for (idb::IdbInstance* inst : rd->get_instance_list()->get_instance_list()) {
      if (inst->get_cell_master()->get_name() == master_name) {
        pads.push_back(inst);
        orients.insert(inst->get_orient());
      }
    }
    std::sort(pads.begin(), pads.end(), [](idb::IdbInstance* lhs, idb::IdbInstance* rhs) { return lhs->get_name() < rhs->get_name(); });
    bool ok = check(pads.size() >= 4 && orients.size() == 4, "Power pads must cover all four orientations: " + net_name);
    ok = check(pin->get_term()->get_port_list().size() == pads.size() && pin->get_port_box_list().size() == pads.size(),
               "Each placed power pad must produce exactly one PG + PORT: " + net_name)
         && ok;
    if (!ok) {
      return false;
    }

    for (size_t i = 0; i < pads.size(); ++i) {
      idb::IdbPort* port = pin->get_term()->get_port_list()[i];
      idb::IdbLayerShape* shape = pin->get_port_box_list()[i];
      const idb::IdbRect* pr = shape->get_rect_list().front();
      pads[i]->set_bounding_box();
      idb::IdbPin* pad_pin = pads[i]->get_pin_by_term(net_name);
      pad_pin->set_bounding_box();
      bool inside_non_core = false;
      const auto& master_ports = pads[i]->get_cell_master()->findTerm(net_name)->get_port_list();
      for (size_t p = 0; p < master_ports.size() && p < pad_pin->get_port_box_list().size(); ++p) {
        if (exclude_core_port && master_ports[p]->get_port_class() == idb::IdbPortClass::kCore) {
          continue;
        }
        idb::IdbLayerShape* ls = pad_pin->get_port_box_list()[p];
        if (ls->get_layer()->get_name() != expected_layer) {
          continue;
        }
        for (const idb::IdbRect* mr : ls->get_rect_list()) {
          if (mr->get_low_x() <= pr->get_low_x() && pr->get_high_x() <= mr->get_high_x() && mr->get_low_y() <= pr->get_low_y()
              && pr->get_high_y() <= mr->get_high_y()) {
            inside_non_core = true;
          }
        }
      }
      ok = check(port->get_placement_status() == idb::IdbPlacementStatus::kFixed && port->get_orient() == idb::IdbOrient::kN_R0
                     && shape->get_layer()->get_name() == expected_layer && port->get_coordinate()->get_x() % kGrid == 0
                     && port->get_coordinate()->get_y() % kGrid == 0 && pr->get_low_x() % kGrid == 0 && pr->get_low_y() % kGrid == 0
                     && pr->get_high_x() % kGrid == 0 && pr->get_high_y() % kGrid == 0 && inside_non_core,
                 "PG embedded port must be FIXED, grid-aligned, on expected layer, and inside target pad metal: " + net_name + "/" + pads[i]->get_name())
           && ok;
    }
    return ok;
  };

  passed = verify_pg_pin("VDD", "IO_VDD", "MET4", idb::IdbConnectType::kPower, true) && passed;
  passed = verify_pg_pin("VSS", "IO_VSS", "MET6", idb::IdbConnectType::kGround, false) && passed;

  const std::string verilog_path = directory + "/io_cell_pg_pins.v";
  idb::VerilogWriter(verilog_path.c_str(), {}, *rd, false).writeModule();
  std::ifstream verilog_stream(verilog_path);
  const std::string verilog_text((std::istreambuf_iterator<char>(verilog_stream)), std::istreambuf_iterator<char>());
  const std::string expected_header = "module IO_CELL_PG_PINS (\n  sig0\n);\ninout sig0;\n";
  passed = check(verilog_text.rfind(expected_header, 0) == 0 && verilog_text.find("inout VDD") == std::string::npos
                     && verilog_text.find("inout VSS") == std::string::npos,
                 "Exported Verilog must keep sig0 and exclude special-only PG physical pins")
           && passed;

  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  FPInterface::destroyInst();
  return passed;
}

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

  auto* io_vdd = layout->get_cell_master_list()->set_cell_master("IO_VDD");
  io_vdd->set_type("PAD");
  io_vdd->set_width(10000);
  io_vdd->set_height(20000);
  add_term_port(io_vdd, "VDD", idb::IdbConnectType::kPower);

  auto* io_vss = layout->get_cell_master_list()->set_cell_master("IO_VSS");
  io_vss->set_type("PAD");
  io_vss->set_width(10000);
  io_vss->set_height(20000);
  add_term_port(io_vss, "VSS", idb::IdbConnectType::kGround);

  auto* poc_cell = layout->get_cell_master_list()->set_cell_master("POC_CELL");
  poc_cell->set_type("PAD");
  poc_cell->set_width(10000);
  poc_cell->set_height(20000);
  add_term_port(poc_cell, "POC", idb::IdbConnectType::kGround);
  add_term_port(poc_cell, "VDD", idb::IdbConnectType::kPower);
  add_term_port(poc_cell, "VSS", idb::IdbConnectType::kGround);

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
        {"master": "IO_VDD", "pin": "VDD", "net_pattern": ["VDD"]},
        {"master": "IO_VSS", "pin": "VSS", "net_pattern": ["VSS"]}
      ],
      "ring_cells": [{"master": "POC_CELL", "count": )"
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
  cap2_stream.close();
  passed = check(cap2_text.find("right (DBU): line=180000 power=20000 signal=0 free=150000") != std::string::npos
                     && cap2_text.find("top (DBU): line=180000 power=20000 signal=0 free=150000") != std::string::npos
                     && cap2_text.find("left (DBU): line=180000 power=20000 signal=0 free=160000") != std::string::npos,
                 "checkCapacity must account for ring_cells on the freest sides")
           && passed;
  passed = check(design->get_instance_list()->find_instance("IO_RING_POC_CELL_0") != nullptr
                     && design->get_instance_list()->find_instance("IO_RING_POC_CELL_1") != nullptr,
                 "count=2 must create IO_RING_POC_CELL_0 and IO_RING_POC_CELL_1")
           && passed;

  // Pass 2: lowering count=1 must remove stale IO_RING_POC_CELL_1 and keep IO_RING_POC_CELL_0
  // immediately abutting the Right-edge power package at (180000, 30000) W.
  passed = run_pass(1) && passed;
  std::ifstream cap1_stream(capacity_path);
  const std::string cap1_text((std::istreambuf_iterator<char>(cap1_stream)), std::istreambuf_iterator<char>());
  cap1_stream.close();
  idb::IdbInstance* poc0 = design->get_instance_list()->find_instance("IO_RING_POC_CELL_0");
  passed = check(cap1_text.find("right (DBU): line=180000 power=20000 signal=0 free=150000") != std::string::npos
                     && cap1_text.find("top (DBU): line=180000 power=20000 signal=0 free=160000") != std::string::npos && poc0 != nullptr
                     && design->get_instance_list()->find_instance("IO_RING_POC_CELL_1") == nullptr,
                 "Lowering ring_cells count must delete excess IO_RING_* instances")
           && passed;
  if (poc0 != nullptr) {
    idb::IdbInstance* vdd_r = design->get_instance_list()->find_instance("IO_POWER_vdd_right_0");
    passed = check(poc0->get_coordinate()->get_x() == 180000 && poc0->get_coordinate()->get_y() >= 10000 && poc0->get_coordinate()->get_y() <= 180000
                       && poc0->get_orient() == idb::IdbOrient::kW_R90 && poc0->is_fixed(),
                   "IO_RING_POC_CELL_0 must be FIXED on the Right edge")
             && passed;
    passed = check(vdd_r != nullptr && vdd_r->get_coordinate()->get_y() >= 25000 && vdd_r->get_coordinate()->get_y() <= 165000,
                   "Right power group must be centered within the core projection window")
             && passed;
  }
  passed = check(design->get_io_pin_list()->find_pin("POC") == nullptr && design->get_io_pin_list()->get_pin_num() == 3,
                 "ring_cells must NOT export a top-level POC pin in PINS")
           && passed;

  const std::string def_path = directory + "/io_cell_ring_cells.def";
  passed = check(idb::DefWrite(&def).writeDb(def_path.c_str()), "ring_cells DEF export must succeed") && passed;
  std::ifstream def_stream(def_path);
  const std::string def_text((std::istreambuf_iterator<char>(def_stream)), std::istreambuf_iterator<char>());
  passed = check(def_text.find("IO_RING_POC_CELL_0 POC_CELL") != std::string::npos && def_text.find("IO_RING_POC_CELL_1") == std::string::npos
                     && def_text.find("- POC ( * POC )") != std::string::npos && def_text.find("( PIN POC )") == std::string::npos,
                 "DEF must contain IO_RING_POC_CELL_0 and SPECIALNET POC without top-level PIN POC")
           && passed;

  idb::IdbDefService reloaded(layout);
  if (check(idb::DefRead(&reloaded).createDb(def_path.c_str()), "ring_cells DEF round-trip must succeed")) {
    dmInst->set_idb_def_service(&reloaded);
    passed = run_pass(2) && passed;
    auto* rerun = reloaded.get_design();
    passed = check(rerun->get_instance_list()->find_instance("IO_RING_POC_CELL_1") != nullptr,
                   "Floorplanning the reloaded DEF must restore the second ring cell")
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

bool testCutObstructionAndResistanceImport()
{
  DataManager::initInst();
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  idb::IdbLayout* layout = lef.get_layout();
  layout->get_units()->set_microns_dbu(1000);
  auto* met5 = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->set_layer("MET5", "ROUTING"));
  layout->get_layers()->add_routing_layer(met5);
  met5->set_order(9);
  met5->set_direction(idb::IdbLayerDirection::kHorizontal);
  met5->set_min_width(100);
  met5->set_resistance(0.0914);
  auto* via4 = dynamic_cast<idb::IdbLayerCut*>(layout->get_layers()->set_layer("VIA4", "CUT"));
  layout->get_layers()->add_cut_layer(via4);
  via4->set_order(8);

  auto* blk = layout->get_cell_master_list()->set_cell_master("PLL_BLK");
  blk->set_type("BLOCK");
  blk->set_symmetry_R90(true);
  blk->set_width(20000);
  blk->set_height(10000);
  auto* obs = blk->add_obs();
  auto* obs_r = obs->add_obs_layer();
  auto* rs = new idb::IdbLayerShape();
  rs->set_type_rect();
  rs->set_layer(met5);
  rs->add_rect(0, 0, 20000, 10000);
  obs_r->set_shape(rs);
  auto* obs_c = obs->add_obs_layer();
  auto* cs = new idb::IdbLayerShape();
  cs->set_type_rect();
  cs->set_layer(via4);
  cs->add_rect(1000, 2000, 5000, 6000);
  obs_c->set_shape(cs);

  FPDM.getConfig().io_placer_mode = IOPlacerMode::kIOPin;
  FPI.wrapCellMasterMap();
  FPI.wrapRoutingLayerList();

  const auto& master = FPDM.getDatabase().get_cell_master_map().at("PLL_BLK");
  bool passed = check(master.get_obstruction_shapes().size() == 1 && master.get_obstruction_shapes().front().get_layer_name() == "MET5",
                      "Routing OBS list must keep routing-only contract");
  passed = check(master.get_symmetry_r90() && !master.get_symmetry_x() && !master.get_symmetry_y(), "Import must retain R90 alone") && passed;
  passed = check(master.get_cut_obstruction_shapes().size() == 1 && master.get_cut_obstruction_shapes().front().get_layer_name() == "VIA4",
                 "Cut OBS must be imported into CellMaster::get_cut_obstruction_shapes()")
           && passed;

  Instance inst;
  inst.set_name("u_pll");
  inst.set_master_name("PLL_BLK");
  inst.set_coord(100000, 50000);
  inst.set_width(20000);
  inst.set_height(10000);
  inst.set_orient(PlacementOrientation::kS);  // R180
  const auto placed_cuts = FPI.getPlacedShapes(inst, master.get_cut_obstruction_shapes());
  passed = check(placed_cuts.size() == 1 && placed_cuts.front().get_ll_x() == 115000 && placed_cuts.front().get_ur_x() == 119000
                     && placed_cuts.front().get_ll_y() == 54000 && placed_cuts.front().get_ur_y() == 58000,
                 "Placed cut OBS must transform accurately under R180")
           && passed;
  passed = check(FPDM.getDatabase().get_routing_layer_list().size() == 1
                     && std::abs(FPDM.getDatabase().get_routing_layer_list().front().get_resistance_per_sq() - 0.0914) < 1e-6,
                 "wrapRoutingLayerList must import LEF sheet resistance RPERSQ")
           && passed;

  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  FPInterface::destroyInst();
  return passed;
}

bool testPDNSourceModeConfig(const std::string& directory)
{
  const std::string path = directory + "/source_mode_config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  // Default omits source_mode -> kMesh.
  {
    auto config = makeTestConfig();
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    passed = check(FPDM.getConfig().pg_source_mode == PGSourceMode::kMesh, "Default pdn_generator.source_mode must be kMesh") && passed;
  }

  for (const auto& [name, expected] :
       std::vector<std::pair<std::string, PGSourceMode>>{{"mesh", PGSourceMode::kMesh}, {"io_pads", PGSourceMode::kIOPads}, {"external", PGSourceMode::kExternal}}) {
    auto config = makeTestConfig();
    config["pdn_generator"]["source_mode"] = name;
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    passed = check(FPDM.getConfig().pg_source_mode == expected, "pdn_generator.source_mode failed to parse: " + name) && passed;
  }

  for (const nlohmann::json& bad : {nlohmann::json("bogus"), nlohmann::json(123), nlohmann::json(true)}) {
    auto config = makeTestConfig();
    config["pdn_generator"]["source_mode"] = bad;
    std::ofstream(path) << config.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Invalid pdn_generator.source_mode must be rejected") && passed;
  }
  return passed;
}

bool testBondPadConfig(const std::string& directory)
{
  const std::string path = directory + "/bond_pad_config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  // Defaults when io_cell.bond_pad is omitted.
  {
    auto config = makeTestConfig();
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& bp = FPDM.getConfig().io_cell_bond_pad;
    passed = check(!bp.enable && !bp.spread_for_single_row && bp.exclude_instances.empty(), "Default io_cell.bond_pad config mismatch") && passed;
  }

  // Explicit values, including DEF-escaped bus-bit exclusion names.
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["bond_pad"]
        = {{"enable", true}, {"spread_for_single_row", true}, {"exclude_instances", {"u_vss_dummy_0", "u_pad\\[0\\]"}}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& bp = FPDM.getConfig().io_cell_bond_pad;
    passed = check(bp.enable && bp.spread_for_single_row && bp.exclude_instances.contains("u_vss_dummy_0")
                       && bp.exclude_instances.contains("u_pad[0]") && bp.exclude_instances.contains("u_pad\\[0\\]"),
                   "Explicit io_cell.bond_pad config failed to parse/unescape")
             && passed;
  }

  // Unknown key and invalid types must fail.
  for (const nlohmann::json& bad_bp : std::vector<nlohmann::json>{
           nlohmann::json({{"enable", true}, {"bogus", 1}}),
           nlohmann::json({{"enable", "yes"}}),
           nlohmann::json({{"spread_for_single_row", 1}}),
           nlohmann::json({{"exclude_instances", {""}}}),
           nlohmann::json({{"exclude_instances", "u_pad"}}),
       }) {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["bond_pad"] = bad_bp;
    std::ofstream(path) << config.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Invalid io_cell.bond_pad config must be rejected") && passed;
  }
  return passed;
}

bool testIOCellPowerConfig(const std::string& directory)
{
  const std::string path = directory + "/io_cell_power_config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  // Defaults when io_cell.power is omitted.
  {
    auto config = makeTestConfig();
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.io_cell_power_spacing_micron == 1000.0 && !cfg.io_cell_power_spacing_explicit && cfg.io_cell_power_max_signals_per_group == 16
                       && cfg.io_cell_power_min_groups_per_side == 1 && !cfg.io_cell_power_min_groups_explicit
                       && std::ranges::none_of(cfg.io_cell_power_groups_per_side, [](const auto& v) { return v.has_value(); }),
                   "Default io_cell.power config mismatch")
             && passed;
  }

  // Explicit scalar groups_per_side and bounds.
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"]
        = {{"target_group_spacing", 800.0}, {"max_signals_per_group", 12}, {"min_groups_per_side", 2}, {"groups_per_side", 3}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.io_cell_power_spacing_micron == 800.0 && cfg.io_cell_power_spacing_explicit && cfg.io_cell_power_max_signals_per_group == 12
                       && cfg.io_cell_power_min_groups_per_side == 2 && cfg.io_cell_power_min_groups_explicit
                       && cfg.io_cell_power_groups_per_side == std::array<std::optional<int32_t>, 4>{3, 3, 3, 3},
                   "Explicit scalar io_cell.power config mismatch")
             && passed;
  }

  // Object groups_per_side with "all" + per-edge override, and max_signals_per_group=0 (disabled).
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"]
        = {{"max_signals_per_group", 0}, {"groups_per_side", {{"all", 2}, {"bottom", 4}}}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.io_cell_power_max_signals_per_group == 0
                       && cfg.io_cell_power_groups_per_side == std::array<std::optional<int32_t>, 4>{4, 2, 2, 2},
                   "Object groups_per_side with 'all' + edge override mismatch")
             && passed;
  }

  // Partial edge object & empty object.
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"] = {{"groups_per_side", {{"top", 3}}}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(!cfg.io_cell_power_groups_per_side[0].has_value() && !cfg.io_cell_power_groups_per_side[1].has_value()
                       && cfg.io_cell_power_groups_per_side[2] == 3 && !cfg.io_cell_power_groups_per_side[3].has_value(),
                   "Partial groups_per_side object mismatch")
             && passed;
  }
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"] = {{"groups_per_side", nlohmann::json::object()}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(std::ranges::none_of(cfg.io_cell_power_groups_per_side, [](const auto& v) { return v.has_value(); }),
                   "Empty groups_per_side object must keep all sides automatic")
             && passed;
  }

  // Reject invalid keys, types, and out-of-range values.
  for (const nlohmann::json& bad_power : std::vector<nlohmann::json>{
           nlohmann::json({{"bogus", 1}}),
           nlohmann::json({{"max_signals_per_group", -1}}),
           nlohmann::json({{"max_signals_per_group", 1.5}}),
           nlohmann::json({{"max_signals_per_group", true}}),
           nlohmann::json({{"min_groups_per_side", 0}}),
           nlohmann::json({{"min_groups_per_side", false}}),
           nlohmann::json({{"groups_per_side", 0}}),
           nlohmann::json({{"groups_per_side", true}}),
           nlohmann::json({{"groups_per_side", "auto"}}),
           nlohmann::json({{"groups_per_side", {{"bogus", 2}}}}),
           nlohmann::json({{"groups_per_side", {{"bottom", 0}}}}),
       }) {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"] = bad_power;
    std::ofstream(path) << config.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Invalid io_cell.power config must be rejected: " + bad_power.dump()) && passed;
  }
  return passed;
}

bool testIOCellVssFillerConfig(const std::string& directory)
{
  const std::string path = directory + "/io_cell_vss_filler_config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  {
    auto config = makeTestConfig();
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& vf = FPDM.getConfig().io_cell_vss_filler;
    passed = check(!vf.enable && vf.master.empty() && vf.connect_to_core, "Default io_cell.vss_filler config mismatch") && passed;
  }

  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["vss_filler"] = {{"enable", true}, {"master", "PAD_VSS"}, {"connect_to_core", false}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& vf = FPDM.getConfig().io_cell_vss_filler;
    passed = check(vf.enable && vf.master == "PAD_VSS" && !vf.connect_to_core, "Explicit io_cell.vss_filler config mismatch") && passed;
  }

  for (const nlohmann::json& bad_vf : std::vector<nlohmann::json>{
           nlohmann::json("auto"),
           nlohmann::json({{"bogus", true}}),
           nlohmann::json({{"enable", "yes"}}),
           nlohmann::json({{"master", 123}}),
           nlohmann::json({{"connect_to_core", 1}}),
       }) {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["vss_filler"] = bad_vf;
    std::ofstream(path) << config.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Invalid io_cell.vss_filler config must be rejected: " + bad_vf.dump()) && passed;
  }
  return passed;
}

bool testMissingPDNKeysAndNullViaRulePitch(const std::string& directory)
{
  bool passed = true;
  const std::string path = directory + "/missing_pdn_keys.json";
  std::map<std::string, std::any> config_map{{"-config", path}};

  auto expect_reject = [&](nlohmann::json cfg, const std::string& label) {
    std::ofstream(path) << cfg.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Missing required PDN config key must throw cleanly: " + label) && passed;
  };

  {
    auto cfg = makeTestConfig();
    cfg["pdn_generator"]["global_connect"] = nlohmann::json::array({{{"net_name", "VDD"}, {"instance_pin_name", "VDD"}}});
    expect_reject(cfg, "global_connect[].is_power");
  }
  {
    auto cfg = makeTestConfig();
    cfg["pdn_generator"]["rail"] = nlohmann::json::array({{{"width_micron", 0.3}}});
    expect_reject(cfg, "rail[].routing_layer_name");
  }
  {
    auto cfg = makeTestConfig();
    cfg["pdn_generator"]["stripe"] = nlohmann::json::array({{{"width_micron", 1.0}, {"pitch_micron", 16.0}, {"offset_micron", 0.5}}});
    expect_reject(cfg, "stripe[].routing_layer_name");
  }
  {
    auto cfg = makeTestConfig();
    cfg["pdn_generator"]["connect_layers"] = nlohmann::json::array({{{"bottom_routing_layer_name", "M1"}}});
    expect_reject(cfg, "connect_layers[].top_routing_layer_name");
  }

  // getPGViaCutPitch must return {0, 0} safely when a cut layer has no VIARULE GENERATE.
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  auto* cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->set_layer("VIA_NO_RULE", "CUT"));
  passed = check(cut != nullptr && cut->get_via_rule() == nullptr, "Synthetic cut layer must lack via rule") && passed;
  const auto pitch = FPI.getPGViaCutPitch("VIA_NO_RULE");
  passed = check(pitch == std::make_pair(0, 0), "getPGViaCutPitch without VIARULE GENERATE must return {0, 0}") && passed;
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  FPInterface::destroyInst();
  return passed;
}

bool testIOCellInlineDefinitionAndLefDiscovery(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  DataManager::destroyInst();

  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);

  idb::IdbLayout* layout = lef.get_layout();
  layout->get_units()->set_microns_dbu(1000);
  layout->set_manufacture_grid(5);
  auto* site = layout->get_sites()->add_site_list("SITE");
  site->set_class(idb::IdbSiteClass::kCore);
  site->set_width(1000);
  site->set_height(1000);

  auto* corner_site = layout->get_sites()->add_site_list("CORNER_SITE");
  corner_site->set_class(idb::IdbSiteClass::kCorner);
  corner_site->set_width(10000);
  corner_site->set_height(10000);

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

  auto* corner = layout->get_cell_master_list()->set_cell_master("SYN_CORNER");
  corner->set_site(corner_site);
  corner->set_width(10000);
  corner->set_height(10000);

  auto* fill1 = layout->get_cell_master_list()->set_cell_master("SYN_FILL_1");
  fill1->set_type("PAD SPACER");
  fill1->set_width(1000);
  fill1->set_height(10000);

  auto* fill5 = layout->get_cell_master_list()->set_cell_master("SYN_FILL_5");
  fill5->set_type("PAD SPACER");
  fill5->set_width(5000);
  fill5->set_height(10000);

  auto* io_vdd = layout->get_cell_master_list()->set_cell_master("SYN_VDD");
  io_vdd->set_type("PAD");
  io_vdd->set_width(10000);
  io_vdd->set_height(10000);
  add_term_port(io_vdd, "VDD", idb::IdbConnectType::kPower);

  auto* io_vss = layout->get_cell_master_list()->set_cell_master("SYN_VSS");
  io_vss->set_type("PAD");
  io_vss->set_width(10000);
  io_vss->set_height(10000);
  add_term_port(io_vss, "VSS", idb::IdbConnectType::kGround);

  auto* sig_master = layout->get_cell_master_list()->set_cell_master("SYN_SIG");
  sig_master->set_type("PAD");
  sig_master->set_width(10000);
  sig_master->set_height(10000);
  add_term_port(sig_master, "PAD", idb::IdbConnectType::kSignal);

  auto* ana_master = layout->get_cell_master_list()->set_cell_master("SYN_ANA_SUP");
  ana_master->set_type("PAD");
  ana_master->set_width(10000);
  ana_master->set_height(10000);
  add_term_port(ana_master, "AVDD", idb::IdbConnectType::kPower);

  idb::IdbDesign* design = def.get_design();
  design->set_design_name("IO_CELL_INLINE_DEF");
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
    design->get_instance_list()->add_instance("u_ana_0")->set_cell_master(ana_master);
  }

  // Inline io_cell.definition omits corner, signal_masters, and filler_masters (all discovered from LEF).
  auto config = makeTestConfig();
  config["ifp"]["temp_directory_path"] = "inline_io_def";
  config["macro_placer"]["file_path"] = "";
  config["die_builder"]["die_size"] = {{"width_micron", 120.0}, {"height_micron", 120.0}};
  config["die_builder"]["margin"] = {{"left_micron", 15.0}, {"right_micron", 15.0}, {"top_micron", 15.0}, {"bottom_micron", 15.0}};
  config["io_placer"] = {
      {"mode", "io_cell"},
      {"io_cell",
       {{"mode", "auto"},
        {"definition",
         nlohmann::json::parse(R"({
           "power_groups": [{
             "members": [
               {"master": "SYN_VDD", "pin": "VDD", "net_pattern": ["VDD"], "source": {"layer": "MET4", "anchor_um": [5.0, 5.0]}},
               {"master": "SYN_VSS", "pin": "VSS", "net_pattern": ["VSS"], "source": {"layer": "MET4", "anchor_um": [5.0, 5.0]}}
             ]
           }],
           "pad_sources": [
             {"master": "SYN_ANA_SUP", "pin": "AVDD", "source": {"layer": "MET4", "anchor_um": [5.0, 5.0]}}
           ]
         })")}}},
  };
  config["phy_placer"]["well_tap"]["cell_name"] = "";
  config["phy_placer"]["side_endcap"] = {{"left_cell_name", ""}, {"right_cell_name", ""}};
  config["phy_placer"]["edge_endcap"] = nlohmann::json::object();
  config["phy_placer"]["boundary_tap"] = {{"rule_micron", 0.0}};
  config["pdn_generator"] = nlohmann::json::parse(R"({
    "core_power_net": "VDD",
    "core_ground_net": "VSS",
    "source_mode": "io_pads",
    "io_core_connect": {"enable": false},
    "global_connect": [
      {"net_name": "VDD", "instance_pin_name": "VDD", "is_power": true},
      {"net_name": "VSS", "instance_pin_name": "VSS", "is_power": false},
      {"net_name": "AVDD", "instance_pin_name": "AVDD", "is_power": true}
    ]
  })");
  const std::string config_path = directory + "/io_cell_inline_def_config.json";
  std::map<std::string, std::any> input_map{{"-config", config_path}};
  DataManager::initInst();
  bool modes_ok = true;
  for (const auto* mode : {"io_pin", "auto"}) {
    auto invalid = config;
    invalid["io_placer"]["mode"] = mode;
    if (std::string_view(mode) == "auto") {
      invalid["io_placer"].erase("io_cell");
    }
    std::ofstream(config_path) << invalid.dump();
    bool rejected = false;
    try {
      FPI.input(input_map);
    } catch (const std::runtime_error& error) {
      rejected = std::string(error.what()).find("unplaced CLASS PAD") != std::string::npos;
    }
    modes_ok = check(rejected, "Pin placement must reject unplaced pad instances") && modes_ok;
  }
  config["io_placer"]["mode"] = "auto";
  auto discovery = config;
  discovery["io_placer"]["io_cell"].erase("definition");
  discovery["pdn_generator"].erase("source_mode");
  std::ofstream(config_path) << discovery.dump();
  FPI.input(input_map);
  modes_ok = check(FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell
                       && FPDM.getConfig().io_cell_definition.at("power_members").size() == 2,
                   "Auto must discover the two unambiguous core supply pads") && modes_ok;
  DataManager::destroyInst();
  std::ofstream(config_path) << config.dump();
  FPI.initFP(input_map);
  modes_ok = check(FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell, "Auto must resolve unplaced pads before import") && modes_ok;
  FPI.runFP();
  FPI.destroyFP();

  bool passed = check(design->get_instance_list()->find_instance("IO_CORNER_BL") != nullptr
                          && design->get_instance_list()->find_instance("IO_CORNER_BL")->get_cell_master()->get_name() == "SYN_CORNER",
                      "Inline definition must auto-discover corner cell master from LEF");
  auto* u_sig = design->get_instance_list()->find_instance("u_sig_0");
  auto* u_ana = design->get_instance_list()->find_instance("u_ana_0");
  passed = check(u_sig != nullptr && u_sig->is_fixed() && u_ana != nullptr && u_ana->is_fixed(),
                 "Inline definition must auto-accept netlist CLASS PAD signal and analog supply instances")
           && passed;
  bool used_fill5 = false;
  for (auto* inst : design->get_instance_list()->get_instance_list()) {
    if (inst->get_cell_master() != nullptr && inst->get_cell_master()->get_name() == "SYN_FILL_5") {
      used_fill5 = true;
      break;
    }
  }
  passed = check(used_fill5, "Inline definition must auto-discover and prefer wider CLASS PAD SPACER fillers from LEF") && passed;

  std::ifstream ploc_stream(directory + "/inline_io_def/pdn_generator/power.ploc");
  const std::string ploc_text((std::istreambuf_iterator<char>(ploc_stream)), std::istreambuf_iterator<char>());
  passed = check(ploc_text.find("u_ana_0") != std::string::npos && ploc_text.find("AVDD") != std::string::npos,
                 "source_mode=io_pads must read pad_sources from inline io_cell.definition")
           && passed;

  DataManager::initInst();
  config["io_placer"]["mode"] = "io_pin";
  std::ofstream(config_path) << config.dump();
  FPI.input(input_map);
  passed = check(FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOPin, "Fixed imported pads must permit pin placement") && modes_ok && passed;
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);

  {
    auto bad_cfg = makeTestConfig();
    bad_cfg["io_placer"]["io_cell"]["definition"] = "not_an_object";
    std::ofstream(config_path) << bad_cfg.dump();
    bool threw = false;
    std::map<std::string, std::any> bad_map{{"-config", config_path}};
    try {
      FPI.wrapConfig(bad_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Non-object io_placer.io_cell.definition must be rejected") && passed;
  }
  return passed;
}

}  // namespace ifp

int main(int argc, char* argv[])
{
  if (argc != 2) {
    return EXIT_FAILURE;
  }
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  std::string directory = std::filesystem::absolute(argv[1]);
  ifp::DataManager::initInst();
  FPUTIL.createDir(directory);
  bool passed = ifp::testLegacyMacroConfig(directory);
  passed = ifp::testRingConfigValidation(directory) && passed;
  passed = ifp::testPDNSourceModeConfig(directory) && passed;
  passed = ifp::testBondPadConfig(directory) && passed;
  passed = ifp::testIOCellPowerConfig(directory) && passed;
  passed = ifp::testIOCellVssFillerConfig(directory) && passed;
  passed = ifp::testMissingPDNKeysAndNullViaRulePitch(directory) && passed;
  passed = ifp::testIOCellInlineDefinitionAndLefDiscovery(directory) && passed;
  passed = ifp::testIOCellSupplyNets(directory) && passed;
  passed = ifp::testIOCellUnplacedSignalPinExport(directory) && passed;
  passed = ifp::testIOCellPGPhysicalPinExport(directory) && passed;
  passed = ifp::testIOCellRingCellsExport(directory) && passed;
  passed = ifp::testInstanceSyncAndRouteHaloAndTracks(directory) && passed;
  passed = ifp::testMacroPlacementRoundTrip(directory) && passed;
  passed = ifp::testFailedRunCleanup() && passed;
  passed = ifp::testCutObstructionAndResistanceImport() && passed;
  ifp::Utility::destroyInst();
  ifp::Logger::destroyInst();
  return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
