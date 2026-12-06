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
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "DataManager.hpp"
#include "DefData.hpp"
#include "EntityChecker.hpp"
#include "IdbDesign.h"
#include "IdbLayout.h"
#include "IdbSite.h"
#include "LVSHeader.hpp"
#include "LVSInterface.hpp"
#include "NetlistData.hpp"
#include "RoutingChecker.hpp"
#include "Utility.hpp"
#include "def_service.h"
#include "def_write.h"
#include "idm.h"
#include "lef_service.h"

int main()
{
  assert(ilvs::Utility::getIOName("IN") == "PIN/IN");
  assert(ilvs::Utility::getInstancePinName("u0", "A") == "u0/A");
  assert(ilvs::Utility::isIOName("PIN/IN"));
  assert(ilvs::Utility::getIOPinName("PIN/IN") == "IN");
  assert(ilvs::Utility::getIOPinName("IN") == "IN");

  idb::IdbLayout layout;
  layout.initDie(10, 20, 1000, 2000);
  idb::IdbDesign design(&layout);
  design.set_design_name("top");
  idb::IdbPin* io_pin = design.createOrFindIoPin("IN");
  assert(io_pin != nullptr);
  io_pin->set_term()->set_name("IN");
  idb::IdbPin* power_io_pin = design.createOrFindIoPin("VDD");
  assert(power_io_pin != nullptr);
  power_io_pin->set_term()->set_name("VDD");
  power_io_pin->set_term()->set_type(idb::IdbConnectType::kPower);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u0");
  assert(instance != nullptr);
  idb::IdbPin* signal_pin = instance->addPin("A");
  idb::IdbPin* vdd_pin = instance->addPin("VDD");
  idb::IdbPin* vss_pin = instance->addPin("VSS");
  assert(signal_pin != nullptr);
  assert(vdd_pin != nullptr);
  assert(vss_pin != nullptr);
  signal_pin->set_term()->set_name("A");
  vdd_pin->set_term()->set_name("VDD");
  vss_pin->set_term()->set_name("VSS");

  idb::IdbNet* signal_net = design.createOrFindNet("n1");
  assert(signal_net != nullptr);
  assert(design.connectPinToNet(io_pin, signal_net));
  assert(design.connectPinToNet(signal_pin, signal_net));

  idb::IdbSpecialNet* vdd_net = design.createOrFindSpecialNet("VDD", idb::IdbConnectType::kPower);
  idb::IdbSpecialNet* vss_net = design.createOrFindSpecialNet("VSS", idb::IdbConnectType::kGround);
  assert(vdd_net != nullptr);
  assert(vss_net != nullptr);
  vdd_net->add_wildcard_instance_pin("VDD");
  vss_net->add_wildcard_instance_pin("VSS");

  idb::IdbLayer* metal5 = layout.get_layers()->set_layer("MET5", "ROUTING");
  assert(metal5 != nullptr);
  idb::IdbSpecialWire* vdd_wire = vdd_net->get_wire_list()->add_wire();
  idb::IdbSpecialWireSegment* io_wire = vdd_wire->add_segment();
  io_wire->set_layer(metal5);
  io_wire->set_route_width(1000);
  io_wire->set_shape_type(idb::IdbWireShapeType::kIoWire);
  io_wire->add_point(100, 200);
  io_wire->add_point(300, 200);
  io_wire->set_bounding_box();

  idb::IdbLayer substrate;
  substrate.set_type(idb::IdbLayerType::kLayerMasterslice);
  idb::IdbLayer metal;
  metal.set_type(idb::IdbLayerType::kLayerRouting);
  auto add_supply_pin = [&](const std::string& name, idb::IdbLayer* layer) {
    auto* pin = instance->addPin(name);
    pin->set_term()->set_name(name);
    auto* shape = new idb::IdbLayerShape();
    shape->set_layer(layer);
    shape->add_rect(0, 0, 10, 10);
    pin->get_port_box_list().push_back(shape);
    vdd_net->add_wildcard_instance_pin(name);
    return pin;
  };
  add_supply_pin("VNW", &substrate);
  add_supply_pin("UNKNOWN", nullptr);
  auto* mixed_pin = add_supply_pin("MIXED", &substrate);
  auto* metal_shape = new idb::IdbLayerShape();
  metal_shape->set_layer(&metal);
  metal_shape->add_rect(0, 0, 10, 10);
  mixed_pin->get_port_box_list().push_back(metal_shape);

  ilvs::NetlistData netlist_data = LVSI.wrapNetlistData(&design);
  assert(netlist_data.get_design_name() == "top");
  assert(netlist_data.get_io_terminal_name_list() == std::vector<std::string>({"PIN/IN", "PIN/VDD"}));
  assert(netlist_data.get_terminal_connect_type_map().at("PIN/VDD") == ilvs::ConnectType::kPower);
  assert(LVSUTIL.exist(netlist_data.get_instance_name_set(), std::string("u0")));
  assert(LVSUTIL.exist(netlist_data.get_net_map(), std::string("n1")));
  assert(netlist_data.get_net_map().at("n1").get_terminal_name_list() == std::vector<std::string>({"PIN/IN", "u0/A"}));
  assert(!LVSUTIL.exist(netlist_data.get_terminal_connect_type_map(), std::string("PIN/IN")));
  assert(!LVSUTIL.exist(netlist_data.get_terminal_connect_type_map(), std::string("u0/A")));
  assert(netlist_data.get_terminal_connect_type_map().at("u0/VDD") == ilvs::ConnectType::kPower);
  assert(netlist_data.get_terminal_connect_type_map().at("u0/VSS") == ilvs::ConnectType::kGround);

  ilvs::DefData def_data = LVSI.wrapDefData(&design);
  assert(def_data.get_design_name() == "top");
  assert(def_data.get_die().get_real_ll_x() == 10);
  assert(def_data.get_die().get_real_ll_y() == 20);
  assert(def_data.get_die().get_real_ur_x() == 1000);
  assert(def_data.get_die().get_real_ur_y() == 2000);
  assert(LVSUTIL.exist(def_data.get_net_map(), std::string("n1")));
  assert(def_data.get_terminal_connect_type_map().at("PIN/VDD") == ilvs::ConnectType::kPower);
  assert(!LVSUTIL.exist(def_data.get_terminal_connect_type_map(), std::string("PIN/IN")));
  assert(!LVSUTIL.exist(def_data.get_terminal_connect_type_map(), std::string("u0/A")));
  ilvs::PhysicalGraph& physical_graph = def_data.get_physical_graph();
  assert(physical_graph.get_net_routing_graph_list().size() == 3);
  assert(physical_graph.getNetRoutingGraph("n1") != nullptr);
  assert(physical_graph.getNetRoutingGraph("VDD") != nullptr);
  assert(physical_graph.getNetRoutingGraph("VSS") != nullptr);
  assert(physical_graph.get_power_instance_pin_net_map().at("u0/VDD") == "VDD");
  assert(physical_graph.get_ground_instance_pin_net_map().at("u0/VSS") == "VSS");
  ilvs::NetRoutingGraph* vdd_graph = physical_graph.getNetRoutingGraph("VDD");
  assert(vdd_graph != nullptr);
  bool found_io_wire = false;
  for (const ilvs::RoutingShape& routing_shape : vdd_graph->get_routing_shape_list()) {
    const ilvs::Shape& shape = routing_shape.get_shape();
    if (shape.get_ll_x() == 100 && shape.get_ll_y() == -300 && shape.get_ur_x() == 300 && shape.get_ur_y() == 700) {
      found_io_wire = true;
    }
  }
  assert(found_io_wire);

  assert(physical_graph.get_non_routing_supply_pin_net_map().at("u0/VNW") == "VDD");
  assert(physical_graph.get_non_routing_supply_pin_net_map().size() == 1);
  assert(physical_graph.get_power_instance_pin_net_map().count("u0/VNW") == 0);
  assert(physical_graph.get_power_instance_pin_net_map().at("u0/UNKNOWN") == "VDD");
  assert(physical_graph.get_power_instance_pin_net_map().at("u0/MIXED") == "VDD");
  assert(def_data.get_terminal_connect_type_map().at("u0/VNW") == ilvs::ConnectType::kPower);
  assert(vdd_net->get_instance_pin_list()->get_pin_list().empty());
  assert(vss_net->get_instance_pin_list()->get_pin_list().empty());
  assert(vdd_pin->get_special_net() == nullptr);
  assert(vss_pin->get_special_net() == nullptr);

  // Supply-role metadata follows LEF classes, not net/pin/instance spelling.
  auto* pad_site = layout.get_sites()->add_site_list("pad_site");
  pad_site->set_type_pad();
  auto* core_site = layout.get_sites()->add_site_list("core_site");
  core_site->set_type_core();
  for (const std::string name : {"pad", "pad_filler", "io_corner", "core_endcap"}) {
    auto* master = layout.get_cell_master_list()->set_cell_master(name);
    master->set_type(name == "pad"          ? idb::CellMasterType::kPad
                     : name == "pad_filler" ? idb::CellMasterType::kPadSpacer
                                            : idb::CellMasterType::kEndcapBottomLeft);
    master->set_site(name == "core_endcap" ? core_site : pad_site);
    auto* pad = design.get_instance_list()->add_instance(name);
    pad->set_cell_master(master);
    auto* pin = pad->addPin("VDD");
    pin->set_term()->set_name("VDD");
  }
  auto classified = LVSI.wrapDefData(&design);
  const std::set<std::string> expected_io = {"pad/VDD", "pad_filler/VDD", "io_corner/VDD"};
  assert(classified.get_physical_graph().get_io_supply_terminal_set() == expected_io);
  classified.get_physical_graph().resetDerivedData();
  assert(classified.get_physical_graph().get_io_supply_terminal_set() == expected_io);
  classified.get_physical_graph().reset();
  assert(classified.get_physical_graph().get_io_supply_terminal_set().empty());

  // Two independent IDB views: the reference netlist and the layout are
  // compared as separate designs, and the differences are reported. Matching
  // views report none, so a clean result comes from a real comparison.
  {
    ilvs::DataManager::initInst();
    ilvs::Database& database = LVSDM.getDatabase();
    database.reset();

    idb::IdbDesign netlist_design(&layout);
    netlist_design.set_design_name("top");
    idb::IdbPin* netlist_in = netlist_design.createOrFindIoPin("IN");
    netlist_in->set_term()->set_name("IN");
    idb::IdbInstance* netlist_u0 = netlist_design.get_instance_list()->add_instance("u0");
    idb::IdbPin* netlist_u0_a = netlist_u0->addPin("A");
    netlist_u0_a->set_term()->set_name("A");
    idb::IdbNet* netlist_n1 = netlist_design.createOrFindNet("n1");
    assert(netlist_design.connectPinToNet(netlist_in, netlist_n1));
    assert(netlist_design.connectPinToNet(netlist_u0_a, netlist_n1));

    idb::IdbDesign def_design(&layout);
    def_design.set_design_name("top");
    idb::IdbPin* def_in = def_design.createOrFindIoPin("IN");
    def_in->set_term()->set_name("IN");
    idb::IdbInstance* def_u0 = def_design.get_instance_list()->add_instance("u0");
    idb::IdbPin* def_u0_b = def_u0->addPin("B");
    def_u0_b->set_term()->set_name("B");
    idb::IdbNet* def_n1 = def_design.createOrFindNet("n1");
    assert(def_design.connectPinToNet(def_in, def_n1));
    assert(def_design.connectPinToNet(def_u0_b, def_n1));
    idb::IdbInstance* def_u1 = def_design.get_instance_list()->add_instance("u1");
    idb::IdbPin* def_u1_a = def_u1->addPin("A");
    def_u1_a->set_term()->set_name("A");

    database.set_netlist_data(LVSI.wrapNetlistData(&netlist_design));
    database.set_def_data(LVSI.wrapDefData(&def_design));
    ilvs::EntityChecker::initInst();
    LVSEC.check();
    ilvs::EntityChecker::destroyInst();

    ilvs::Summary& summary = database.get_summary();
    assert(summary.ec_summary.io_difference_num == 0);
    assert(summary.ec_summary.instance_difference_num == 1);
    assert(summary.ec_summary.net_difference_num == 1);
    bool found_terminal_mismatch = false;
    for (ilvs::Violation& violation : summary.ec_summary.violation_list) {
      if (violation.get_net_name() != "n1") {
        continue;
      }
      const std::vector<std::string>& terminal_name_list = violation.get_terminal_name_list();
      found_terminal_mismatch = LVSUTIL.exist(terminal_name_list, std::string("NETLIST/u0/A"))
          && LVSUTIL.exist(terminal_name_list, std::string("DEF/u0/B"));
    }
    assert(found_terminal_mismatch);

    database.set_def_data(LVSI.wrapDefData(&netlist_design));
    database.get_summary().reset();
    ilvs::EntityChecker::initInst();
    LVSEC.check();
    ilvs::EntityChecker::destroyInst();
    assert(database.get_summary().ec_summary.io_difference_num == 0);
    assert(database.get_summary().ec_summary.instance_difference_num == 0);
    assert(database.get_summary().ec_summary.net_difference_num == 0);
    ilvs::DataManager::destroyInst();
  }

  // One shared view would make the comparison vacuous: iLVS refuses it.
  {
    setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
    idb::IdbDefService* shared_service = new idb::IdbDefService(&layout);
    shared_service->get_design()->set_design_name("top");
    dmInst->set_idb_def_service(shared_service);
    dmInst->set_idb_verilog_service(shared_service);
    dmInst->get_config().set_def_path("shared.def");
    bool refused = false;
    try {
      LVSI.wrapDatabase();
    } catch (const std::runtime_error& error) {
      refused = std::string(error.what()).find("independent") != std::string::npos;
    }
    assert(refused);
    dmInst->set_idb_def_service(nullptr);
    dmInst->set_idb_verilog_service(nullptr);
    dmInst->get_config().set_def_path("");
    delete shared_service;
  }

  // Unplaced signal IO pins share routing shapes with a placed CLASS PAD pin on
  // the same net, while unplaced IO pins on CORE-only nets remain open.
  {
    idb::IdbLayout pad_layout;
    pad_layout.initDie(0, 0, 1000, 1000);
    auto* m4 = pad_layout.get_layers()->set_layer("MET4", "ROUTING");
    assert(m4 != nullptr);

    auto* pad_master = pad_layout.get_cell_master_list()->set_cell_master("PAD_SIG");
    pad_master->set_type(idb::CellMasterType::kPad);
    auto* core_master = pad_layout.get_cell_master_list()->set_cell_master("BUF");
    core_master->set_type(idb::CellMasterType::kCore);

    auto add_shaped_inst_pin = [&](idb::IdbInstance* inst, const std::string& pin_name, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
      auto* pin = inst->addPin(pin_name);
      pin->set_term()->set_name(pin_name);
      auto* shape = new idb::IdbLayerShape();
      shape->set_layer(m4);
      shape->add_rect(x0, y0, x1, y1);
      pin->get_port_box_list().push_back(shape);
      return pin;
    };

    // Case 1: unplaced signal IO pin + placed CLASS PAD pin -> clean (0 opens).
    {
      idb::IdbDesign pad_design(&pad_layout);
      pad_design.set_design_name("pad_clean");
      auto* io_in = pad_design.createOrFindIoPin("PAD_IN");
      io_in->set_term()->set_name("PAD_IN");
      io_in->set_term()->set_direction(idb::IdbConnectDirection::kInput);

      auto* u_pad = pad_design.get_instance_list()->add_instance("u_pad");
      u_pad->set_cell_master(pad_master);
      u_pad->set_status_fixed();
      u_pad->set_coodinate(100, 100);
      auto* pad_pin = add_shaped_inst_pin(u_pad, "PAD", 110, 110, 150, 150);

      auto* net = pad_design.createOrFindNet("PAD_IN");
      assert(pad_design.connectPinToNet(io_in, net));
      assert(pad_design.connectPinToNet(pad_pin, net));

      ilvs::DataManager::initInst();
      ilvs::RoutingChecker::initInst();
      LVSDM.getDatabase().reset();
      LVSDM.getDatabase().get_netlist_data() = LVSI.wrapNetlistData(&pad_design);
      LVSDM.getDatabase().get_def_data() = LVSI.wrapDefData(&pad_design);
      const auto* graph = LVSDM.getDatabase().get_def_data().get_physical_graph().getNetRoutingGraph("PAD_IN");
      assert(graph != nullptr);
      assert(graph->get_terminal_shape_idx_map().at("PIN/PAD_IN") == graph->get_terminal_shape_idx_map().at("u_pad/PAD"));
      LVSRC.check();
      assert(LVSDM.getDatabase().get_summary().rc_summary.open_net_num == 0);
      ilvs::RoutingChecker::destroyInst();
      ilvs::DataManager::destroyInst();
    }

    // Case 2: unplaced signal IO pin + placed CLASS CORE pin (no PAD) -> still open (1 open).
    // Case 3: unplaced signal IO pin + placed CLASS PAD pin + unwired CORE pin -> still open (1 open).
    {
      idb::IdbDesign open_design(&pad_layout);
      open_design.set_design_name("pad_and_core_opens");

      auto* io_core = open_design.createOrFindIoPin("CORE_IN");
      io_core->set_term()->set_name("CORE_IN");
      io_core->set_term()->set_direction(idb::IdbConnectDirection::kInput);
      auto* u_buf0 = open_design.get_instance_list()->add_instance("u_buf0");
      u_buf0->set_cell_master(core_master);
      u_buf0->set_status_placed();
      u_buf0->set_coodinate(200, 200);
      auto* buf0_a = add_shaped_inst_pin(u_buf0, "A", 210, 210, 220, 220);
      auto* net_core = open_design.createOrFindNet("CORE_IN");
      assert(open_design.connectPinToNet(io_core, net_core));
      assert(open_design.connectPinToNet(buf0_a, net_core));

      auto* io_multi = open_design.createOrFindIoPin("MULTI_IO");
      io_multi->set_term()->set_name("MULTI_IO");
      io_multi->set_term()->set_direction(idb::IdbConnectDirection::kInOut);
      auto* u_pad = open_design.get_instance_list()->add_instance("u_pad");
      u_pad->set_cell_master(pad_master);
      u_pad->set_status_fixed();
      u_pad->set_coodinate(100, 100);
      auto* pad_pin = add_shaped_inst_pin(u_pad, "PAD", 110, 110, 150, 150);
      auto* u_buf1 = open_design.get_instance_list()->add_instance("u_buf1");
      u_buf1->set_cell_master(core_master);
      u_buf1->set_status_placed();
      u_buf1->set_coodinate(400, 400);
      auto* buf1_a = add_shaped_inst_pin(u_buf1, "A", 410, 410, 420, 420);
      auto* net_multi = open_design.createOrFindNet("MULTI_IO");
      assert(open_design.connectPinToNet(io_multi, net_multi));
      assert(open_design.connectPinToNet(pad_pin, net_multi));
      assert(open_design.connectPinToNet(buf1_a, net_multi));

      ilvs::DataManager::initInst();
      ilvs::RoutingChecker::initInst();
      LVSDM.getDatabase().reset();
      LVSDM.getDatabase().get_netlist_data() = LVSI.wrapNetlistData(&open_design);
      LVSDM.getDatabase().get_def_data() = LVSI.wrapDefData(&open_design);
      const auto* core_graph = LVSDM.getDatabase().get_def_data().get_physical_graph().getNetRoutingGraph("CORE_IN");
      assert(core_graph != nullptr);
      assert(core_graph->get_terminal_shape_idx_map().count("PIN/CORE_IN") == 0);
      LVSRC.check();
      assert(LVSDM.getDatabase().get_summary().rc_summary.open_net_num == 2);
      ilvs::RoutingChecker::destroyInst();
      ilvs::DataManager::destroyInst();
    }

    // Abstract LEF export omits empty PORT blocks on unplaced signal IO pins.
    {
      idb::IdbLefService lef_service;
      lef_service.get_layout()->get_units()->set_microns_dbu(1000);
      lef_service.get_layout()->initDie(0, 0, 10000, 10000);
      auto* m1 = dynamic_cast<idb::IdbLayerRouting*>(lef_service.get_layout()->get_layers()->set_layer("MET1", "ROUTING"));
      assert(m1 != nullptr);
      lef_service.get_layout()->get_layers()->add_routing_layer(m1);
      m1->set_order(0);
      m1->set_direction(idb::IdbLayerDirection::kHorizontal);
      idb::IdbDefService def_service(lef_service.get_layout());
      idb::IdbDesign* lef_design = def_service.get_design();
      lef_design->set_design_name("PAD_MACRO");
      lef_design->get_units()->set_microns_dbu(1000);
      auto* sig_pin = lef_design->createOrFindIoPin("sig_unplaced");
      sig_pin->set_as_io();
      auto* term = sig_pin->set_term(nullptr);
      term->set_name("sig_unplaced");
      term->set_direction(idb::IdbConnectDirection::kInput);
      term->set_type(idb::IdbConnectType::kSignal);

      const auto lef_path = std::filesystem::temp_directory_path() / "test_lvs_interface_unplaced_pin.lef";
      assert(idb::DefWrite(&def_service, idb::DefWriteType::kLef).writeDb(lef_path.c_str()));
      std::ifstream lef_stream(lef_path);
      const std::string lef_text((std::istreambuf_iterator<char>(lef_stream)), std::istreambuf_iterator<char>());
      std::filesystem::remove(lef_path);
      const auto pin_pos = lef_text.find("PIN sig_unplaced");
      const auto end_pos = lef_text.find("END sig_unplaced", pin_pos == std::string::npos ? 0 : pin_pos);
      assert(pin_pos != std::string::npos && end_pos != std::string::npos);
      assert(lef_text.substr(pin_pos, end_pos - pin_pos).find("PORT") == std::string::npos);
    }
  }

  ilvs::LVSInterface::destroyInst();
  return 0;
}
