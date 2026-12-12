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

#include <fstream>
#include <iterator>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "def_read.h"
#include "def_write.h"
#include "idm.h"
#include "test_config_fixtures.hpp"
#include "verilog_write.h"

namespace ifp {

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
  auto* t4m2 = add_routing("T4M2", idb::IdbLayerDirection::kVertical, 400, 20000, 400000);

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
  add_term_rect(vdd_master, "VDD", t4m2, 1000, 1000, 9000, 9000, idb::IdbConnectType::kPower);

  auto* wide_sig = layout->get_cell_master_list()->set_cell_master("IO_SIG_WIDE");
  wide_sig->set_type("PAD");
  wide_sig->set_width(30000);
  wide_sig->set_height(30000);
  add_term_rect(wide_sig, "PAD", met5, 2000, 2000, 8000, 8000);
  add_term_rect(wide_sig, "PAD", t4m2, 2000, 1000, 28000, 27000);

  auto* narrow_sig = layout->get_cell_master_list()->set_cell_master("IO_SIG_NARROW");
  narrow_sig->set_type("PAD");
  narrow_sig->set_width(10000);
  narrow_sig->set_height(10000);
  add_term_rect(narrow_sig, "PAD", t4m2, 4800, 2000, 5200, 7000);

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
      stale_shape->set_layer(t4m2);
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
  auto* t4m2 = add_routing("T4M2", idb::IdbLayerDirection::kVertical, 2, 400, 20000, 400000);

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

  auto* pvdd = layout->get_cell_master_list()->set_cell_master("PVDD1");
  pvdd->set_type("PAD");
  pvdd->set_width(10000);
  pvdd->set_height(20000);
  // Non-core port is intentionally smaller than the CLASS CORE port on the same
  // layer to verify non-core port preference.
  add_term_port(pvdd, "VDD", met4, 1000, 2000, 9000, 8000, idb::IdbConnectType::kPower);
  add_term_port(pvdd, "VDD", met4, 0, 10000, 10000, 20000, idb::IdbConnectType::kPower, idb::IdbPortClass::kCore);

  auto* pvss = layout->get_cell_master_list()->set_cell_master("PVSS1");
  pvss->set_type("PAD");
  pvss->set_width(10000);
  pvss->set_height(20000);
  add_term_port(pvss, "VSS", met4, 0, 0, 10000, 10000, idb::IdbConnectType::kGround);
  add_term_port(pvss, "VSS", t4m2, 2000, 2000, 8000, 12000, idb::IdbConnectType::kGround);

  auto* sig_master = layout->get_cell_master_list()->set_cell_master("IO_SIG");
  sig_master->set_type("PAD");
  sig_master->set_width(10000);
  sig_master->set_height(20000);
  add_term_port(sig_master, "PAD", t4m2, 2000, 2000, 8000, 12000, idb::IdbConnectType::kSignal);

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
      {"master": "PVDD1", "pin": "VDD", "net_pattern": ["VDD"]},
      {"master": "PVSS1", "pin": "VSS", "net_pattern": ["VSS"]}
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

  passed = verify_pg_pin("VDD", "PVDD1", "MET4", idb::IdbConnectType::kPower, true) && passed;
  passed = verify_pg_pin("VSS", "PVSS1", "T4M2", idb::IdbConnectType::kGround, false) && passed;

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

}  // namespace ifp
