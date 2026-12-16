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
#include "IdbViaMaster.h"
#include "LVSHeader.hpp"
#include "LVSInterface.hpp"
#include "NetlistData.hpp"
#include "PDNChecker.hpp"
#include "RoutingChecker.hpp"
#include "Utility.hpp"
#include "def_read.h"
#include "def_service.h"
#include "def_write.h"
#include "idm.h"
#include "lef_service.h"

namespace ilvs {

struct DataManagerTestAccess
{
  static void buildPhysicalGraph(DataManager& data_manager) { data_manager.buildPhysicalGraph(); }
};

}  // namespace ilvs

namespace {
void checkSpecialNetUse()
{
  using Type = idb::IdbConnectType;
  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  auto* m1 = layout.get_layers()->set_layer("M1", "ROUTING");
  auto* m2 = layout.get_layers()->set_layer("M2", "ROUTING");
  m1->set_order(1);
  m2->set_order(2);
  auto* via = layout.get_via_list()->add_via("V12")->get_instance();
  via->set_name("V12");
  via->set_type_fixed();
  via->get_bottom_layer_shape()->set_layer(m1);
  via->get_bottom_layer_shape()->add_rect(-50, -50, 50, 50);
  via->get_top_layer_shape()->set_layer(m2);
  via->get_top_layer_shape()->add_rect(-50, -50, 50, 50);
  auto* master = layout.get_cell_master_list()->set_cell_master("TAP");
  master->set_type(idb::CellMasterType::kCore);
  master->set_width(200);
  master->set_height(200);
  auto* term = master->add_term("P");
  auto* shape = term->add_port(nullptr)->add_layer_shape();
  shape->set_layer(m1);
  shape->add_rect(0, 0, 100, 100);

  const auto check = [&](Type lef_use, const char* def_use, bool same_name_rail, Type expected) {
    term->set_type(lef_use);
    idb::IdbDefService service(&layout);
    const auto path = std::filesystem::temp_directory_path() / "test_lvs_interface_special_use.def";
    std::ofstream(path) << "VERSION 5.8 ;\nDESIGN top ;\nUNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 4000 4000 ) ;\n"
                           "COMPONENTS 1 ;\n- U1 TAP + FIXED ( 1000 1000 ) N ;\nEND COMPONENTS\n"
                           "SPECIALNETS 1 ;\n- rail ( U1 P ) "
                        << def_use << " + FIXED M1 400 ( 1000 1050 ) ( 2000 * ) V12 ;\nEND SPECIALNETS\nEND DESIGN\n";
    assert(idb::DefRead(&service).createDb(path.c_str()));
    std::filesystem::remove(path);
    auto* design = service.get_design();
    if (same_name_rail) {
      design->createOrFindSpecialNet("rail", Type::kPower);
    }
    auto def = LVSI.wrapDefData(design);
    if (expected == Type::kNone) {
      assert(def.get_net_map().contains("rail"));
      assert(!def.get_pg_terminal_net_map().contains("U1/P"));
      return;
    }
    assert(!def.get_net_map().contains("rail"));
    assert(def.get_pg_terminal_net_map().at("U1/P") == "rail");
    assert(def.get_terminal_connect_type_map().at("U1/P") == (expected == Type::kPower ? ilvs::ConnectType::kPower : ilvs::ConnectType::kGround));

    idb::IdbDesign reference(&layout);
    reference.set_design_name("top");
    auto* inst = reference.createInstance("U1", "TAP");
    assert(reference.connectPinToNet(inst->get_pin_by_term("P"), reference.createOrFindNet("rail", expected)));
    ilvs::DataManager::initInst();
    auto& db = LVSDM.getDatabase();
    db.set_netlist_data(LVSI.wrapNetlistData(&reference));
    db.set_def_data(std::move(def));
    ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
    ilvs::EntityChecker::initInst();
    ilvs::RoutingChecker::initInst();
    ilvs::PDNChecker::initInst();
    LVSEC.check();
    LVSRC.check();
    LVSPC.check();
    assert(db.get_summary().ec_summary.violation_list.empty());
    assert(db.get_summary().rc_summary.violation_list.empty());
    assert(db.get_summary().pc_summary.violation_list.empty());
    ilvs::PDNChecker::destroyInst();
    ilvs::RoutingChecker::destroyInst();
    ilvs::EntityChecker::destroyInst();
    ilvs::DataManager::destroyInst();
    if (!same_name_rail) {
      // A signal IO alongside the PG instance terminal makes this a mixed set.
      auto* io = design->createOrFindIoPin("sense");
      io->set_term()->set_name("sense");
      io->get_term()->set_type(Type::kSignal);
      assert(design->connectPinToNet(io, design->get_net_list()->find_net("rail")));
      assert(LVSI.wrapDefData(design).get_net_map().contains("rail"));
    }
  };
  check(Type::kPower, "+ USE SIGNAL", false, Type::kNone);
  check(Type::kPower, "+ USE SIGNAL", true, Type::kNone);
  check(Type::kPower, "+ USE CLOCK", true, Type::kNone);
  check(Type::kPower, "+ USE ANALOG", true, Type::kNone);
  check(Type::kSignal, "", false, Type::kNone);
  check(Type::kPower, "", false, Type::kPower);
  check(Type::kGround, "", false, Type::kGround);
  check(Type::kSignal, "", true, Type::kPower);
}
}  // namespace

int main()
{
  checkSpecialNetUse();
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

  // Logical supply connections may coexist with the wildcard physical rails.
  assert(design.connectPinToNet(vdd_pin, design.createOrFindNet("VDD", idb::IdbConnectType::kPower)));
  assert(design.connectPinToNet(vss_pin, design.createOrFindNet("VSS", idb::IdbConnectType::kGround)));
  auto dual = LVSI.wrapDefData(&design);
  assert(dual.get_physical_graph().get_power_instance_pin_net_map() == physical_graph.get_power_instance_pin_net_map());
  assert(dual.get_physical_graph().get_ground_instance_pin_net_map() == physical_graph.get_ground_instance_pin_net_map());
  assert(dual.get_physical_graph().get_net_routing_graph_list().size() == 3);

  // Explicit non-PG SPECIALNETS routing must take precedence over LEF-only supply inference.
  auto* control = design.createOrFindNet("control", idb::IdbConnectType::kSignal);
  control->set_has_special_def_section();
  auto* tap = instance->addPin("TAP");
  tap->set_term()->set_name("TAP");
  tap->get_term()->set_type(idb::IdbConnectType::kPower);
  assert(design.connectPinToNet(tap, control));
  assert(!LVSI.wrapDefData(&design).get_physical_graph().get_power_instance_pin_net_map().contains("u0/TAP"));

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
      found_terminal_mismatch = LVSUTIL.exist(terminal_name_list, std::string("NETLIST/u0/A")) && LVSUTIL.exist(terminal_name_list, std::string("DEF/u0/B"));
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
      LVSI.initLVS({});
    } catch (const std::runtime_error& error) {
      refused = std::string(error.what()).find("independent") != std::string::npos;
    }
    assert(refused);
    dmInst->set_idb_def_service(nullptr);
    dmInst->set_idb_verilog_service(nullptr);
    dmInst->get_config().set_def_path("");
    delete shared_service;
    unsetenv("ECC_LOGGER_THROW_ON_ERROR");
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

      // Even if access geometry is present, an unplaced pad cannot lend it to the IO pin.
      u_pad->set_status_unplaced();
      LVSDM.getDatabase().get_def_data() = LVSI.wrapDefData(&pad_design);
      LVSRC.check();
      const auto& rc_summary = LVSDM.getDatabase().get_summary().rc_summary;
      assert(rc_summary.open_net_num == 1);
      assert(rc_summary.violation_list.front().get_violation_type() == ilvs::ViolationType::kRoutingOpen);
      assert(rc_summary.violation_list.front().get_net_name() == "PAD_IN");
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

    // Case 4: tightened CLASS PAD borrowing:
    // - core-facing PAD pin (lower routing layer or PORT CLASS CORE) must NOT lend shapes;
    // - wired PAD+CORE net with an unplaced top-level IO pin must still report open;
    // - multiple portless IO pins on 1 PAD net must NOT share 1 pad to hide an open;
    // - crystal PAD with 2 top-metal external bondpads (XIN/XOUT) and 1-to-1 nets remains clean.
    {
      idb::IdbLayout strict_pad_layout;
      strict_pad_layout.initDie(0, 0, 2000, 2000);
      auto* m2 = dynamic_cast<idb::IdbLayerRouting*>(strict_pad_layout.get_layers()->set_layer("MET2", "ROUTING"));
      auto* tm = dynamic_cast<idb::IdbLayerRouting*>(strict_pad_layout.get_layers()->set_layer("T4M2", "ROUTING"));
      assert(m2 != nullptr && tm != nullptr);
      m2->set_order(1);
      m2->set_width(100);
      tm->set_order(6);
      tm->set_width(1000);

      auto* pbmux_master = strict_pad_layout.get_cell_master_list()->set_cell_master("PBMUX");
      pbmux_master->set_type(idb::CellMasterType::kPad);
      auto* xtal_master = strict_pad_layout.get_cell_master_list()->set_cell_master("PWE_XTAL");
      xtal_master->set_type(idb::CellMasterType::kPad);
      auto* buf_master = strict_pad_layout.get_cell_master_list()->set_cell_master("BUF_CORE");
      buf_master->set_type(idb::CellMasterType::kCore);

      auto add_layered_pin = [](idb::IdbInstance* inst, const std::string& pin_name, idb::IdbLayer* layer, idb::IdbConnectDirection dir, int32_t x0, int32_t y0,
                                int32_t x1, int32_t y1) {
        auto* pin = inst->addPin(pin_name);
        pin->set_term()->set_name(pin_name);
        pin->get_term()->set_direction(dir);
        auto* shape = new idb::IdbLayerShape();
        shape->set_layer(layer);
        shape->add_rect(x0, y0, x1, y1);
        pin->get_port_box_list().push_back(shape);
        return pin;
      };

      idb::IdbDesign strict_design(&strict_pad_layout);
      strict_design.set_design_name("strict_pad_borrowing");

      // Net A: portless IO connected ONLY to core-side u_pad0/OE (MET2 < T4M2 of u_pad0/PAD) -> open!
      auto* u_pad0 = strict_design.get_instance_list()->add_instance("u_pad0");
      u_pad0->set_cell_master(pbmux_master);
      u_pad0->set_status_fixed();
      add_layered_pin(u_pad0, "PAD", tm, idb::IdbConnectDirection::kInput, 100, 100, 200, 200);
      auto* pad0_oe = add_layered_pin(u_pad0, "OE", m2, idb::IdbConnectDirection::kInput, 110, 110, 130, 130);
      auto* io_bad_oe = strict_design.createOrFindIoPin("BAD_OE");
      io_bad_oe->set_term()->set_name("BAD_OE");
      io_bad_oe->get_term()->set_direction(idb::IdbConnectDirection::kInput);
      auto* net_bad_oe = strict_design.createOrFindNet("BAD_OE");
      assert(strict_design.connectPinToNet(io_bad_oe, net_bad_oe));
      assert(strict_design.connectPinToNet(pad0_oe, net_bad_oe));

      // Net B: portless IO on a wired internal net (u_pad0/C wired to u_buf/A on MET2) -> open!
      auto* pad0_c = add_layered_pin(u_pad0, "C", m2, idb::IdbConnectDirection::kOutput, 300, 300, 320, 320);
      auto* u_buf = strict_design.get_instance_list()->add_instance("u_buf");
      u_buf->set_cell_master(buf_master);
      u_buf->set_status_placed();
      auto* buf_a = add_layered_pin(u_buf, "A", m2, idb::IdbConnectDirection::kInput, 500, 300, 520, 320);
      auto* io_unplaced_dbg = strict_design.createOrFindIoPin("UNPLACED_DBG");
      io_unplaced_dbg->set_term()->set_name("UNPLACED_DBG");
      io_unplaced_dbg->get_term()->set_direction(idb::IdbConnectDirection::kOutput);
      auto* net_wired_core = strict_design.createOrFindNet("WIRED_CORE");
      assert(strict_design.connectPinToNet(io_unplaced_dbg, net_wired_core));
      assert(strict_design.connectPinToNet(pad0_c, net_wired_core));
      assert(strict_design.connectPinToNet(buf_a, net_wired_core));
      auto* core_wire = net_wired_core->get_wire_list()->add_wire()->add_segment();
      core_wire->set_layer(m2);
      core_wire->add_point(310, 310);
      core_wire->add_point(510, 310);

      // Net C: 2 portless IO pins on 1 PAD external pin -> open!
      auto* u_pad1 = strict_design.get_instance_list()->add_instance("u_pad1");
      u_pad1->set_cell_master(pbmux_master);
      u_pad1->set_status_fixed();
      auto* pad1_pad = add_layered_pin(u_pad1, "PAD", tm, idb::IdbConnectDirection::kInput, 600, 100, 700, 200);
      auto* io_dup1 = strict_design.createOrFindIoPin("DUP1");
      io_dup1->set_term()->set_name("DUP1");
      io_dup1->get_term()->set_direction(idb::IdbConnectDirection::kInput);
      auto* io_dup2 = strict_design.createOrFindIoPin("DUP2");
      io_dup2->set_term()->set_name("DUP2");
      io_dup2->get_term()->set_direction(idb::IdbConnectDirection::kOutput);
      auto* net_dup = strict_design.createOrFindNet("DUP_IO");
      assert(strict_design.connectPinToNet(io_dup1, net_dup));
      assert(strict_design.connectPinToNet(io_dup2, net_dup));
      assert(strict_design.connectPinToNet(pad1_pad, net_dup));

      // Nets D & E: crystal oscillator CLASS PAD with XIN & XOUT on T4M2 and XC on MET2 -> both clean!
      auto* u_xtal = strict_design.get_instance_list()->add_instance("u_xtal");
      u_xtal->set_cell_master(xtal_master);
      u_xtal->set_status_fixed();
      auto* xtal_xin = add_layered_pin(u_xtal, "XIN", tm, idb::IdbConnectDirection::kInput, 800, 100, 900, 200);
      auto* xtal_xout = add_layered_pin(u_xtal, "XOUT", tm, idb::IdbConnectDirection::kInput, 1000, 100, 1100, 200);
      add_layered_pin(u_xtal, "XC", m2, idb::IdbConnectDirection::kOutput, 810, 300, 830, 320);
      auto* io_xin = strict_design.createOrFindIoPin("XTAL_IN");
      io_xin->set_term()->set_name("XTAL_IN");
      io_xin->get_term()->set_direction(idb::IdbConnectDirection::kInput);
      auto* io_xout = strict_design.createOrFindIoPin("XTAL_OUT");
      io_xout->set_term()->set_name("XTAL_OUT");
      io_xout->get_term()->set_direction(idb::IdbConnectDirection::kOutput);
      auto* net_xin = strict_design.createOrFindNet("XTAL_IN");
      auto* net_xout = strict_design.createOrFindNet("XTAL_OUT");
      assert(strict_design.connectPinToNet(io_xin, net_xin));
      assert(strict_design.connectPinToNet(xtal_xin, net_xin));
      assert(strict_design.connectPinToNet(io_xout, net_xout));
      assert(strict_design.connectPinToNet(xtal_xout, net_xout));

      ilvs::DataManager::initInst();
      ilvs::RoutingChecker::initInst();
      LVSDM.getDatabase().reset();
      LVSDM.getDatabase().get_netlist_data() = LVSI.wrapNetlistData(&strict_design);
      LVSDM.getDatabase().get_def_data() = LVSI.wrapDefData(&strict_design);
      const auto& pg = LVSDM.getDatabase().get_def_data().get_physical_graph();
      assert(pg.getNetRoutingGraph("BAD_OE")->get_terminal_shape_idx_map().count("PIN/BAD_OE") == 0);
      assert(pg.getNetRoutingGraph("WIRED_CORE")->get_terminal_shape_idx_map().count("PIN/UNPLACED_DBG") == 0);
      assert(pg.getNetRoutingGraph("DUP_IO")->get_terminal_shape_idx_map().count("PIN/DUP1") == 0);
      assert(pg.getNetRoutingGraph("DUP_IO")->get_terminal_shape_idx_map().count("PIN/DUP2") == 0);
      assert(pg.getNetRoutingGraph("XTAL_IN")->get_terminal_shape_idx_map().count("PIN/XTAL_IN") == 1);
      assert(pg.getNetRoutingGraph("XTAL_OUT")->get_terminal_shape_idx_map().count("PIN/XTAL_OUT") == 1);
      LVSRC.check();
      assert(LVSDM.getDatabase().get_summary().rc_summary.open_net_num == 3);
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

  // Regular NETS with power/ground roles and Verilog constant supply nets must not
  // pollute signal net maps, while preserving physical PG supply metadata.
  {
    idb::IdbLayout pg_layout;
    pg_layout.initDie(0, 0, 1000, 1000);
    auto* m1 = pg_layout.get_layers()->set_layer("MET1", "ROUTING");
    assert(m1 != nullptr);

    // 1) Verilog constant supply nets (__ecc_verilog_constant_0/_1) + explicit PG netlist.
    idb::IdbDesign v_design(&pg_layout);
    v_design.set_design_name("pg_filter_top");
    auto* io_out_const = v_design.createOrFindIoPin("OUT_CONST");
    io_out_const->set_term()->set_name("OUT_CONST");
    io_out_const->get_term()->set_direction(idb::IdbConnectDirection::kOutput);
    io_out_const->get_term()->set_type(idb::IdbConnectType::kSignal);
    auto* io_vdd_untyped = v_design.createOrFindIoPin("VDD_EXT");
    io_vdd_untyped->set_term()->set_name("VDD_EXT");
    io_vdd_untyped->get_term()->set_direction(idb::IdbConnectDirection::kInOut);
    io_vdd_untyped->get_term()->set_type(idb::IdbConnectType::kSignal);

    auto* u0 = v_design.get_instance_list()->add_instance("u0");
    auto* u0_a = u0->addPin("A");
    u0_a->set_term()->set_name("A");
    u0_a->get_term()->set_type(idb::IdbConnectType::kSignal);
    auto* u0_vdd = u0->addPin("VDD");
    u0_vdd->set_term()->set_name("VDD");
    u0_vdd->get_term()->set_type(idb::IdbConnectType::kPower);
    auto* u0_vdd_bad = u0->addPin("VDD_BAD");
    u0_vdd_bad->set_term()->set_name("VDD_BAD");
    u0_vdd_bad->get_term()->set_type(idb::IdbConnectType::kPower);

    auto* const0 = v_design.createOrFindNet("__ecc_verilog_constant_0", idb::IdbConnectType::kGround);
    auto* const1 = v_design.createOrFindNet("__ecc_verilog_constant_1", idb::IdbConnectType::kPower);
    assert(v_design.connectPinToNet(io_out_const, const0));
    auto* vdd_wire_net = v_design.createOrFindNet("VDD_EXT", idb::IdbConnectType::kSignal);
    assert(v_design.connectPinToNet(io_vdd_untyped, vdd_wire_net));
    assert(v_design.connectPinToNet(u0_vdd, vdd_wire_net));
    auto* mixed_bad_net = v_design.createOrFindNet("n_mixed_bad", idb::IdbConnectType::kSignal);
    assert(v_design.connectPinToNet(u0_a, mixed_bad_net));
    assert(v_design.connectPinToNet(u0_vdd_bad, mixed_bad_net));
    (void) const1;

    ilvs::NetlistData wrapped_v = LVSI.wrapNetlistData(&v_design);
    assert(!LVSUTIL.exist(wrapped_v.get_net_map(), std::string("__ecc_verilog_constant_0")));
    assert(!LVSUTIL.exist(wrapped_v.get_net_map(), std::string("__ecc_verilog_constant_1")));
    assert(!LVSUTIL.exist(wrapped_v.get_net_map(), std::string("VDD_EXT")));
    assert(LVSUTIL.exist(wrapped_v.get_net_map(), std::string("n_mixed_bad")));
    assert(!LVSUTIL.exist(wrapped_v.get_terminal_connect_type_map(), std::string("PIN/OUT_CONST")));
    assert(wrapped_v.get_terminal_connect_type_map().at("PIN/VDD_EXT") == ilvs::ConnectType::kPower);
    assert(wrapped_v.get_terminal_connect_type_map().at("u0/VDD") == ilvs::ConnectType::kPower);

    // 2) DEF regular NETS with + USE POWER / + USE GROUND.
    idb::IdbDesign d_design(&pg_layout);
    d_design.set_design_name("pg_filter_top");
    auto* def_io_vdd = d_design.createOrFindIoPin("VDD_REG");
    def_io_vdd->set_term()->set_name("VDD_REG");
    auto* d_u0 = d_design.get_instance_list()->add_instance("u0");
    auto* d_u0_vdd = d_u0->addPin("VDD");
    d_u0_vdd->set_term()->set_name("VDD");
    auto* shape = new idb::IdbLayerShape();
    shape->set_layer(m1);
    shape->add_rect(0, 0, 20, 20);
    d_u0_vdd->get_port_box_list().push_back(shape);
    auto* d_vdd_reg = d_design.createOrFindNet("VDD_REG", idb::IdbConnectType::kPower);
    assert(d_design.connectPinToNet(def_io_vdd, d_vdd_reg));
    assert(d_design.connectPinToNet(d_u0_vdd, d_vdd_reg));

    ilvs::DefData wrapped_d = LVSI.wrapDefData(&d_design);
    assert(!LVSUTIL.exist(wrapped_d.get_net_map(), std::string("VDD_REG")));
    assert(wrapped_d.get_terminal_connect_type_map().at("PIN/VDD_REG") == ilvs::ConnectType::kPower);
    assert(wrapped_d.get_terminal_connect_type_map().at("u0/VDD") == ilvs::ConnectType::kPower);
    assert(wrapped_d.get_physical_graph().get_power_net_name_set().count("VDD_REG") == 1);
    assert(wrapped_d.get_physical_graph().get_power_instance_pin_net_map().at("u0/VDD") == "VDD_REG");
    const auto* vdd_reg_graph = wrapped_d.get_physical_graph().getNetRoutingGraph("VDD_REG");
    assert(vdd_reg_graph != nullptr);
    assert(vdd_reg_graph->get_driver_terminal_name().empty());
  }

  {
    idb::IdbLayout layout;
    for (const auto* master_name : {"NAND2", "NOR2"}) {
      auto* master = layout.get_cell_master_list()->set_cell_master(master_name);
      master->add_term("VDD")->set_type(idb::IdbConnectType::kPower);
    }
    idb::IdbDesign netlist(&layout);
    idb::IdbDesign def(&layout);
    auto* vdd_a = netlist.createOrFindNet("VDD_A", idb::IdbConnectType::kPower);
    auto* vdd_b = def.createOrFindSpecialNet("VDD_B", idb::IdbConnectType::kPower);
    for (const auto* name : {"U1", "U2", "U3"}) {
      auto* netlist_inst = netlist.createInstance(name, "NAND2");
      auto* def_inst = def.createInstance(name, name == std::string_view("U1") ? "NOR2" : "NAND2");
      if (name != std::string_view("U3")) {
        assert(netlist.connectPinToNet(netlist_inst->get_pin_list()->find_pin("VDD"), vdd_a));
      }
      if (name != std::string_view("U2")) {
        assert(def.connectPinToSpecialNet(def_inst->get_pin_list()->find_pin("VDD"), vdd_b));
      }
    }
    assert(netlist.connectPinToNet(netlist.createOrFindIoPin("VDD"), vdd_a));
    assert(def.connectPinToSpecialNet(def.createOrFindIoPin("VDD"), vdd_b));

    ilvs::DataManager::initInst();
    ilvs::EntityChecker::initInst();
    auto& database = LVSDM.getDatabase();
    database.set_netlist_data(LVSI.wrapNetlistData(&netlist));
    database.set_def_data(LVSI.wrapDefData(&def));
    LVSEC.check();
    const auto& summary = database.get_summary().ec_summary;
    assert(summary.instance_difference_num == 1 && summary.net_difference_num == 1);
    assert(summary.violation_list.size() == 2);
    const auto& master = summary.violation_list[0];
    assert(master.get_violation_type() == ilvs::ViolationType::kInstance);
    assert(master.get_instance_name() == "U1");
    assert(master.get_terminal_name_list() == std::vector<std::string>({"NETLIST/NAND2", "DEF/NOR2"}));
    const auto& pg = summary.violation_list[1];
    assert(pg.get_violation_type() == ilvs::ViolationType::kNet);
    assert(pg.get_net_name() == "VDD_A");
    assert(pg.get_terminal_name_list() == std::vector<std::string>({"NETLIST/U1/VDD", "DEF/U1/VDD:VDD_B", "NETLIST/U2/VDD"}));

    database.get_def_data().get_pg_terminal_net_map().clear();
    LVSEC.check();
    assert(summary.net_difference_num == 0);
    ilvs::EntityChecker::destroyInst();
    ilvs::DataManager::destroyInst();
  }

  // Geometry extraction fixes: diagonal IdbRect initialization, inverted rect normalization,
  // SPECIALNETS wire+via/width=0/flush/polyline, regular wire virtual/multi-point/wire+RECT,
  // pin internal vias, and multi-rect/empty via shapes.
  {
    idb::IdbRect diag_rect(100, 300, 200, 150, 40);
    assert(diag_rect.get_low_x() == 80 && diag_rect.get_low_y() == 130 && diag_rect.get_high_x() == 220 && diag_rect.get_high_y() == 320);

    idb::IdbLayout geom_layout;
    geom_layout.initDie(0, 0, 10000, 10000);
    auto* gm1 = dynamic_cast<idb::IdbLayerRouting*>(geom_layout.get_layers()->set_layer("MET1", "ROUTING"));
    auto* gm2 = dynamic_cast<idb::IdbLayerRouting*>(geom_layout.get_layers()->set_layer("MET2", "ROUTING"));
    assert(gm1 != nullptr && gm2 != nullptr);
    gm1->set_order(0);
    gm1->set_width(100);
    gm2->set_order(1);
    gm2->set_width(200);

    // Via master with 2 disjoint bottom rects and 1 top rect, plus an empty via master.
    auto* split_via_master = new idb::IdbViaMaster();
    split_via_master->set_name("VIA12_SPLIT");
    split_via_master->set_type_fixed();
    split_via_master->get_bottom_layer_shape()->set_layer(gm1);
    split_via_master->get_bottom_layer_shape()->add_rect(-200, -50, -100, 50);
    split_via_master->get_bottom_layer_shape()->add_rect(100, -50, 200, 50);
    split_via_master->get_top_layer_shape()->set_layer(gm2);
    split_via_master->get_top_layer_shape()->add_rect(-50, -50, 50, 50);
    auto* layout_via = geom_layout.get_via_list()->add_via("VIA12_SPLIT");
    layout_via->set_instance(split_via_master);

    auto* empty_via_master = new idb::IdbViaMaster();
    empty_via_master->set_name("VIA_EMPTY");
    empty_via_master->set_type_fixed();
    empty_via_master->get_bottom_layer_shape()->set_layer(gm1);
    empty_via_master->get_top_layer_shape()->set_layer(gm2);
    auto* empty_via = new idb::IdbVia();
    empty_via->set_instance(empty_via_master);

    idb::IdbDefService def_service(&geom_layout);
    const auto def_path = std::filesystem::temp_directory_path() / "test_lvs_interface_geom.def";
    {
      std::ofstream out(def_path);
      out << "VERSION 5.8 ;\n"
             "DESIGN geom_top ;\n"
             "UNITS DISTANCE MICRONS 1000 ;\n"
             "DIEAREA ( 0 0 ) ( 10000 10000 ) ;\n"
             "COMPONENTS 0 ;\n"
             "END COMPONENTS\n"
             "SPECIALNETS 5 ;\n"
             "  - bridge + FIXED MET1 100 ( 7600 7600 ) VIA12_SPLIT DO 2 BY 2 STEP 600 600\n"
             "    + FIXED + MASK 2 + POLYGON MET1 ( 6000 5900 ) ( 8120 5900 ) ( 8120 8250 ) ( 7900 8250 ) ( 7900 6100 ) ( 6000 6100 ) ;\n"
             "  - notch + RECT MET1 ( 6500 6300 ) ( 6800 6700 ) ;\n"
             "  - decoration + FIXED MET1 400 ( 1250 7401 ) ( 1750 * ) ;\n"
             "  - clk + USE CLOCK + ROUTED MET1 400 ( 1000 7000 ) ( 2000 * )\n"
             "    + RECT MET1 ( 3000 6800 ) ( 3100 7200 ) + VIA VIA12_SPLIT W ( 3100 7000 ) ;\n"
             "  - VDD + USE POWER\n"
             "    + ROUTED MET2 0 ( 1000 1000 150 ) ( 3000 1000 ) VIA12_SPLIT\n"
             "      NEW MET1 100 + SHAPE RING ( 0 0 ) ( 400 0 ) ( 400 400 ) ;\n"
             "END SPECIALNETS\n"
             "NETS 4 ;\n"
             "  - clk + USE CLOCK + ROUTED MET1 ( 2000 7000 ) ( 3000 * ) ;\n"
             "  - VDD + USE POWER ;\n"
             "  - n_virt\n"
             "    + ROUTED MET1 ( 100 500 ) ( 300 500 ) VIRTUAL ( 2000 500 ) ( 2200 500 ) RECT ( -20 -20 20 20 ) ;\n"
             "  - n_pin_via ;\n"
             "END NETS\n"
             "END DESIGN\n";
    }
    idb::DefRead reader(&def_service);
    assert(reader.createDb(def_path.c_str()));
    std::filesystem::remove(def_path);

    idb::IdbDesign* g_design = def_service.get_design();
    auto* u_pin_via = g_design->get_instance_list()->add_instance("u_pv");
    auto* p_out = u_pin_via->addPin("Y");
    p_out->set_term()->set_name("Y");
    p_out->get_term()->set_direction(idb::IdbConnectDirection::kOutput);
    auto* p_m1_shape = new idb::IdbLayerShape();
    p_m1_shape->set_layer(gm1);
    p_m1_shape->add_rect(4900, 5050, 4800, 4950);
    p_out->get_port_box_list().push_back(p_m1_shape);
    auto* internal_via = layout_via->clone();
    internal_via->set_coordinate(5000, 5000);
    p_out->get_via_list().push_back(internal_via);
    p_out->get_via_list().push_back(empty_via);

    auto* u_sink = g_design->get_instance_list()->add_instance("u_sink");
    auto* p_in = u_sink->addPin("A");
    p_in->set_term()->set_name("A");
    p_in->get_term()->set_direction(idb::IdbConnectDirection::kInput);
    auto* sink_m2_shape = new idb::IdbLayerShape();
    sink_m2_shape->set_layer(gm2);
    sink_m2_shape->add_rect(5200, 4950, 5300, 5050);
    p_in->get_port_box_list().push_back(sink_m2_shape);

    auto* n_pin_via = g_design->get_net_list()->find_net("n_pin_via");
    assert(n_pin_via != nullptr);
    assert(g_design->connectPinToNet(p_out, n_pin_via));
    assert(g_design->connectPinToNet(p_in, n_pin_via));
    auto* pv_wire = n_pin_via->get_wire_list()->add_wire();
    auto* pv_seg = pv_wire->add_segment();
    pv_seg->set_layer(gm2);
    pv_seg->add_point(5000, 5000);
    pv_seg->add_point(5250, 5000);

    auto* clk = g_design->get_net_list()->find_net("clk");
    auto add_clock_pin = [&](idb::IdbInstance* instance, const char* name, int x, idb::IdbConnectDirection direction) {
      auto* pin = instance->addPin(name);
      pin->set_term()->set_name(name);
      pin->get_term()->set_direction(direction);
      auto* shape = new idb::IdbLayerShape();
      shape->set_layer(gm1);
      shape->add_rect(x - 25, 6975, x + 25, 7025);
      pin->get_port_box_list().push_back(shape);
      assert(g_design->connectPinToNet(pin, clk));
    };
    add_clock_pin(u_pin_via, "CLKOUT", 1000, idb::IdbConnectDirection::kOutput);
    add_clock_pin(u_sink, "CLKIN", 3000, idb::IdbConnectDirection::kInput);
    auto* bridge = g_design->get_net_list()->find_net("bridge");
    for (bool sink : {false, true}) {
      auto* pin = (sink ? u_sink : u_pin_via)->addPin("ARRAY");
      pin->set_term()->set_name("ARRAY");
      pin->get_term()->set_direction(sink ? idb::IdbConnectDirection::kInput : idb::IdbConnectDirection::kOutput);
      auto* shape = new idb::IdbLayerShape();
      shape->set_layer(sink ? gm2 : gm1);
      const int c = sink ? 8200 : 6000;
      shape->add_rect(c - 20, c - 20, c + 20, c + 20);
      pin->get_port_box_list().push_back(shape);
      assert(g_design->connectPinToNet(pin, bridge));
    }

    ilvs::DataManager::initInst();
    ilvs::RoutingChecker::initInst();
    LVSDM.getDatabase().reset();
    LVSDM.getDatabase().get_netlist_data() = LVSI.wrapNetlistData(g_design);
    LVSDM.getDatabase().get_def_data() = LVSI.wrapDefData(g_design);

    const auto& pin_graph = *LVSDM.getDatabase().get_def_data().get_physical_graph().getNetRoutingGraph("n_pin_via");
    const auto& pin_shape = pin_graph.get_routing_shape_list().at(pin_graph.get_terminal_shape_idx_map().at("u_pv/Y").front()).get_shape();
    assert((std::tuple{pin_shape.get_layer_idx(), pin_shape.get_ll_x(), pin_shape.get_ll_y(), pin_shape.get_ur_x(), pin_shape.get_ur_y()}
            == std::tuple{gm1->get_id(), 4800, 4950, 4900, 5050}));

    const auto* vdd_g = LVSDM.getDatabase().get_def_data().get_physical_graph().getNetRoutingGraph("VDD");
    assert(vdd_g != nullptr);
    // VDD has: MET2 wire (850..3000, 900..1100), RING leg1 (0..450, -50..50), RING leg2 (350..450, -50..400),
    // plus VIA12_SPLIT at (3000, 1000) -> 2 bottom MET1 rects (2800..2900 & 3100..3200) and 1 top MET2 rect (2950..3050).
    bool has_met2_wire_with_via = false;
    bool has_ring_leg2 = false;
    bool has_trailing_via_top = false;
    int split_bottom_count = 0;
    for (const auto& rs : vdd_g->get_routing_shape_list()) {
      const auto& s = rs.get_shape();
      if (s.get_ll_x() == 850 && s.get_ll_y() == 900 && s.get_ur_x() == 3000 && s.get_ur_y() == 1100) {
        has_met2_wire_with_via = true;
      }
      if (s.get_ll_x() == 350 && s.get_ll_y() == -50 && s.get_ur_x() == 450 && s.get_ur_y() == 400) {
        has_ring_leg2 = true;
      }
      if (s.get_ll_x() == 2950 && s.get_ll_y() == 950 && s.get_ur_x() == 3050 && s.get_ur_y() == 1050) {
        has_trailing_via_top = true;
      }
      if ((s.get_ll_x() == 2800 && s.get_ur_x() == 2900) || (s.get_ll_x() == 3100 && s.get_ur_x() == 3200)) {
        ++split_bottom_count;
      }
    }
    assert(has_met2_wire_with_via);
    assert(has_ring_leg2);
    assert(has_trailing_via_top);
    assert(split_bottom_count == 2);

    const auto* virt_g = LVSDM.getDatabase().get_def_data().get_physical_graph().getNetRoutingGraph("n_virt");
    assert(virt_g != nullptr);
    // n_virt must have exactly 3 shapes: wire1 (50..350), wire2 (1950..2250), and trailing patch at (2200, 500) -> (2180..2220, 480..520),
    // with NO metal bridging the VIRTUAL jump (300 -> 2000).
    assert(virt_g->get_routing_shape_list().size() == 3);
    bool has_end_patch = false;
    for (const auto& rs : virt_g->get_routing_shape_list()) {
      const auto& s = rs.get_shape();
      assert(!(s.get_ll_x() <= 1000 && s.get_ur_x() >= 1000));
      if (s.get_ll_x() == 2180 && s.get_ll_y() == 480 && s.get_ur_x() == 2220 && s.get_ur_y() == 520) {
        has_end_patch = true;
      }
    }
    assert(has_end_patch);

    LVSRC.check();
    // n_pin_via connects u_pv/Y (MET1 + internal VIA12_SPLIT) -> MET2 wire -> u_sink/A (MET2) with 0 opens!
    assert(LVSDM.getDatabase().get_summary().rc_summary.open_net_num == 0);

    auto& db = LVSDM.getDatabase();
    const auto& graph = db.get_def_data().get_physical_graph();
    const auto* stripe = graph.getNetRoutingGraph("decoration");
    assert(stripe && stripe->get_routing_shape_list().size() == 1);
    assert(!db.get_def_data().get_net_map().contains("decoration"));
    assert(db.get_def_data().get_net_map().contains("n_virt"));  // Ordinary NETS remain subject to logical checks.
    assert(graph.get_power_instance_pin_net_map().empty() && graph.get_ground_instance_pin_net_map().empty());
    assert(graph.get_power_net_name_set().size() == 1 && graph.get_power_net_name_set().contains("VDD"));
    const auto* clock_graph = graph.getNetRoutingGraph("clk");
    assert(clock_graph && clock_graph->get_via_shape_idx_pair_list().size() == 2);
    assert(clock_graph->get_routing_shape_list().size() == 8);  // 2 pins, 2 wires, RECT and 3 rotated landings
    const auto check_clock = [&] {
      db.get_def_data() = LVSI.wrapDefData(g_design);
      ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
      LVSRC.check();
    };
    check_clock();
    const auto& routing = db.get_summary().rc_summary;
    assert(routing.violation_list.empty());
    auto* array = bridge->get_special_wire_list()->find_wire(0)->get_segment(0);
    assert(bridge->checkConnection() && array->set_via_array({2, 1, 600, 600}));
    check_clock();
    assert(routing.short_net_num == 0 && routing.open_net_num == 1);
    assert(routing.violation_list.front().get_net_name() == "bridge");
    assert(array->set_via_array({2, 2, 600, 600}));
    check_clock();
    assert(routing.violation_list.empty());
    // A 2W regular clock touches the probe at y=7100. A TAPER leaves 50 DBU.
    auto& wide = g_design->get_non_default_rules()["W2S2"];
    wide.name = "W2S2";
    wide.layers.push_back({"MET1", 200, {}, 180, 120});
    clk->set_non_default_rule_name("W2S2");
    auto* regular = clk->get_wire_list()->find_wire(0)->get_segment_list().at(0);
    auto* ndr_probe = g_design->get_net_list()->find_net("decoration")->get_special_wire_list()->find_wire(0)->get_segment(0);
    ndr_probe->get_point_start()->set_xy(2350, 7301);
    ndr_probe->get_point_second()->set_xy(2750, 7301);
    check_clock();
    assert(routing.violation_list.empty());
    ndr_probe->get_point_start()->set_xy(2350, 7300);
    ndr_probe->get_point_second()->set_xy(2750, 7300);
    check_clock();
    assert(routing.open_net_num == 0 && routing.short_net_num == 1);
    regular->set_taper();
    check_clock();
    assert(routing.violation_list.empty());
    regular->set_taper(false);
    clk->set_non_default_rule_name("");
    // Closing the 1 DBU gap must still short the pinless stripe to clk.
    auto* decoration = g_design->get_net_list()->find_net("decoration");
    auto* segment = decoration->get_special_wire_list()->find_wire(0)->get_segment(0);
    segment->get_point_start()->set_xy(1250, 7400);
    segment->get_point_second()->set_xy(1750, 7400);
    check_clock();
    assert(routing.short_net_num == 1);
    assert(routing.violation_list.front().get_related_net_name_list() == std::vector<std::string>({"clk", "decoration"}));
    decoration->clear_special_wire_list();
    auto* other = g_design->createOrFindNet("other");
    auto* probe = other->get_wire_list()->add_wire()->add_segment();
    probe->set_layer(gm1);
    probe->add_point(1250, 7250);
    probe->add_point(1750, 7250);
    check_clock();
    assert(routing.open_net_num == 0 && routing.short_net_num == 1);
    assert(routing.violation_list.front().get_violation_type() == ilvs::ViolationType::kRoutingShort);
    assert(routing.violation_list.front().get_related_net_name_list() == std::vector<std::string>({"clk", "other"}));
    clk->clear_special_wire_list();
    check_clock();
    assert(routing.short_net_num == 0 && routing.open_net_num == 1);
    assert(routing.violation_list.front().get_violation_type() == ilvs::ViolationType::kRoutingOpen);
    assert(routing.violation_list.front().get_net_name() == "clk");
    assert(routing.violation_list.front().get_terminal_name_list() == std::vector<std::string>{"u_sink/CLKIN"});
    auto* restored = clk->get_special_wire_list()->add_wire()->add_segment();
    restored->set_layer(gm1);
    restored->set_route_width(400);
    restored->add_point(1000, 7000);
    restored->add_point(2000, 7000);
    other->clear_wire_list();

    n_pin_via->set_has_unmodeled_def_routing(true);
    g_design->get_net_list()->find_net("n_virt")->set_has_unmodeled_def_routing(true);
    auto* n_single = g_design->createOrFindNet("n_single");
    assert(g_design->connectPinToNet(g_design->createOrFindIoPin("SINGLE"), n_single));
    n_single->set_has_unmodeled_def_routing(true);
    LVSDM.getDatabase().get_def_data() = LVSI.wrapDefData(g_design);
    LVSRC.check();
    const auto& rc_summary = LVSDM.getDatabase().get_summary().rc_summary;
    assert(rc_summary.open_net_num == 3);
    std::map<std::string, std::vector<std::string>> open_terminals;
    for (const auto& violation : rc_summary.violation_list) {
      assert(violation.get_violation_type() == ilvs::ViolationType::kRoutingOpen);
      open_terminals.emplace(violation.get_net_name(), violation.get_terminal_name_list());
    }
    assert(
        (open_terminals
         == std::map<std::string, std::vector<std::string>>{{"n_pin_via", {"u_sink/A"}}, {"n_single", {"PIN/SINGLE"}}, {"n_virt", {"UNMODELED_DEF_ROUTING"}}}));
    ilvs::RoutingChecker::destroyInst();
    ilvs::DataManager::destroyInst();
  }

  // Robustness & toolkit safety checks: Logger reopen/close/thread-safety, Utility::createDirByFile,
  // ECC_LOGGER_THROW_ON_ERROR exception cleanup, termless get_driving_pin, and OpenMP max-thread preservation.
  {
    const auto temp_root = std::filesystem::temp_directory_path() / "test_lvs_robustness";
    LVSUTIL.removeDir(temp_root.string());
    const auto nested_log_a = temp_root / "nested" / "a.log";
    const auto nested_log_b = temp_root / "nested" / "b.log";
    LVSUTIL.createDirByFile(nested_log_a.string());
    LVSUTIL.createDirByFile("bare_filename_without_parent.log");
    assert(std::filesystem::is_directory(temp_root / "nested"));

    ilvs::Logger::initInst();
    LVSLOG.openLogFileStream(nested_log_a.string());
    LVSLOG.info(ilvs::Loc::current(), "first stream line");
    LVSLOG.openLogFileStream(nested_log_b.string());
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
      workers.emplace_back([i]() { LVSLOG.info(ilvs::Loc::current(), "thread log ", i); });
    }
    for (auto& w : workers) {
      w.join();
    }
    LVSLOG.closeLogFileStream();
    // Logging after closeLogFileStream() must buffer safely instead of dereferencing a dangling pointer.
    LVSLOG.info(ilvs::Loc::current(), "after close stream");
    ilvs::Logger::destroyInst();
    assert(std::filesystem::exists(nested_log_a));
    assert(std::filesystem::exists(nested_log_b));

    // Termless pins in IdbNet::get_driving_pin() must not segfault.
    idb::IdbLayout termless_layout;
    termless_layout.initDie(0, 0, 100, 100);
    idb::IdbDesign termless_design(&termless_layout);
    termless_design.set_design_name("termless");
    auto* termless_io = termless_design.createOrFindIoPin("NO_TERM_IO");
    auto* u_termless = termless_design.get_instance_list()->add_instance("u_no_term");
    auto* termless_inst_pin = u_termless->addPin("A");
    auto* termless_net = termless_design.createOrFindNet("n_termless");
    assert(termless_design.connectPinToNet(termless_io, termless_net));
    assert(termless_design.connectPinToNet(termless_inst_pin, termless_net));
    assert(termless_net->get_driving_pin() == termless_io);

    // Initializing and running LVS must preserve the process-wide OpenMP setting.
    omp_set_num_threads(2);
    const int before_omp = omp_get_max_threads();
    idb::IdbDefService netlist_service(&termless_layout);
    idb::IdbDefService def_service(&termless_layout);
    netlist_service.get_design()->set_design_name("top");
    def_service.get_design()->set_design_name("top");
    dmInst->set_idb_verilog_service(&netlist_service);
    dmInst->set_idb_def_service(&def_service);
    dmInst->get_config().set_def_path("top.def");
    const auto run_dir = temp_root / "init_success";
    const auto report_dir = run_dir / "lvs_reporter";
    const auto unrelated = run_dir / "caller_data" / "keep.txt";
    std::filesystem::create_directories(unrelated.parent_path());
    std::ofstream(unrelated) << "caller data";
    std::filesystem::create_directories(report_dir);
    for (const auto* name : {"ilvs.rpt", "ilvs.json", "ilvs.gdisplay", "ilvs.rpt.tmp", "ilvs.json.tmp", "ilvs.gdisplay.tmp", "ilvs.gdisplay.tmp.123.4"}) {
      std::ofstream(report_dir / name) << "stale";
    }
    const std::map<std::string, std::any> config = {{"-temp_directory_path", run_dir.string()}, {"-thread_number", int32_t(16)}};
    LVSI.initLVS(config);
    assert(LVSDM.getConfig().thread_number == 16);
    assert(omp_get_max_threads() == before_omp);
    assert(std::filesystem::exists(unrelated));
    assert(!std::filesystem::exists(report_dir / "ilvs.json"));
    LVSI.runLVS();
    assert(omp_get_max_threads() == before_omp);

    // A failed report publish must leave no JSON completion marker, including on repeated runs.
    const auto display_path = report_dir / "ilvs.gdisplay";
    for (const auto& blocked_path : {report_dir / "ilvs.rpt", display_path}) {
      std::filesystem::remove(blocked_path);
      std::filesystem::create_directory(blocked_path);
      setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
      bool caught_publish_error = false;
      try {
        LVSI.runLVS();
      } catch (const std::runtime_error&) {
        caught_publish_error = true;
      }
      unsetenv("ECC_LOGGER_THROW_ON_ERROR");
      assert(caught_publish_error);
      assert(!std::filesystem::exists(report_dir / "ilvs.json"));
      for (const auto& entry : std::filesystem::directory_iterator(report_dir)) {
        assert(entry.path().filename().string().find(".tmp") == std::string::npos);
      }
      std::filesystem::remove(blocked_path);
    }
    LVSI.initLVS(config);
    LVSI.runLVS();
    LVSI.destroyLVS();
    LVSI.destroyLVS();
    std::string contents;
    std::getline(std::ifstream(unrelated), contents);
    assert(contents == "caller data");
    std::ifstream json_file(report_dir / "ilvs.json");
    assert(nlohmann::json::parse(json_file).at("violations").empty());
    std::getline(std::ifstream(report_dir / "ilvs.rpt"), contents);
    assert(contents == "iLVS Report");
    assert(std::filesystem::file_size(display_path) > 40);
    for (const auto& entry : std::filesystem::directory_iterator(report_dir)) {
      assert(entry.path().filename().string().find(".tmp") == std::string::npos);
    }
    // Under ECC_LOGGER_THROW_ON_ERROR, failed getInputFileStream and initLVS must throw and clean up singletons.
    setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
    bool caught_stream_err = false;
    try {
      (void) LVSUTIL.getInputFileStream((temp_root / "missing_file.txt").string());
    } catch (const std::runtime_error&) {
      caught_stream_err = true;
    }
    assert(caught_stream_err);
    ilvs::Logger::destroyInst();

    // The directory was created successfully, but the occupied output path prevents initialization from completing.
    const auto blocked_json = report_dir / "ilvs.json";
    std::filesystem::remove(blocked_json);
    std::filesystem::create_directory(blocked_json);
    bool caught_init_err = false;
    try {
      LVSI.initLVS(config);
    } catch (const std::runtime_error&) {
      caught_init_err = true;
    }
    assert(caught_init_err);
    assert(!ilvs::DataManager::hasInst() && !ilvs::Logger::hasInst());
    assert(std::filesystem::is_directory(blocked_json));
    LVSI.destroyLVS();
    std::filesystem::remove(blocked_json);
    LVSI.initLVS(config);
    LVSI.runLVS();
    LVSI.destroyLVS();
    unsetenv("ECC_LOGGER_THROW_ON_ERROR");
    dmInst->set_idb_verilog_service(nullptr);
    dmInst->set_idb_def_service(nullptr);
    dmInst->get_config().set_def_path("");

    LVSUTIL.removeDir(temp_root.string());
  }

  // Escaped BUSBITCHARS normalization: Innovus-style escaped brackets in Verilog (\P\[0\]_reg_p) align with DEF (P[0]_reg_p),
  // non-bus literal backslashes (u\0) remain untouched, and colliding names (dup\[0\] + dup[0]) are never silently merged.
  {
    idb::IdbLayout esc_layout;
    esc_layout.initDie(0, 0, 1000, 1000);
    auto* esc_master = esc_layout.get_cell_master_list()->set_cell_master("BUF_ESC");
    auto* term_a = esc_master->add_term("A");
    term_a->set_direction(idb::IdbConnectDirection::kInput);
    term_a->set_type(idb::IdbConnectType::kSignal);
    auto* term_y = esc_master->add_term("Y");
    term_y->set_direction(idb::IdbConnectDirection::kOutput);
    term_y->set_type(idb::IdbConnectType::kSignal);

    idb::IdbDesign nl_design(&esc_layout);
    nl_design.set_design_name("esc_top");
    auto* nl_io = nl_design.createOrFindIoPin(R"(Count\[0\])");
    nl_io->set_term();
    nl_io->get_term()->set_name(R"(Count\[0\])");
    nl_io->get_term()->set_direction(idb::IdbConnectDirection::kOutput);
    nl_io->get_term()->set_type(idb::IdbConnectType::kSignal);
    nl_io->set_as_io();
    auto* nl_inst_bus = nl_design.createInstance(R"(P\[0\]_reg_p)", "BUF_ESC");
    auto* nl_inst_lit = nl_design.createInstance(R"(u\0)", "BUF_ESC");
    auto* nl_net_bus = nl_design.createOrFindNet(R"(P\[0\]_reg_p_D)");
    auto* nl_net_shared = nl_design.createOrFindNet("net9");
    assert(nl_design.connectPinToNet(nl_inst_bus->get_pin("Y"), nl_net_bus));
    assert(nl_design.connectPinToNet(nl_io, nl_net_bus));
    assert(nl_design.connectPinToNet(nl_inst_bus->get_pin("A"), nl_net_shared));
    assert(nl_design.connectPinToNet(nl_inst_lit->get_pin("Y"), nl_net_shared));

    idb::IdbDesign def_design(&esc_layout);
    def_design.set_design_name("esc_top");
    auto* def_io = def_design.createOrFindIoPin("Count[0]");
    def_io->set_term();
    def_io->get_term()->set_name("Count[0]");
    def_io->get_term()->set_direction(idb::IdbConnectDirection::kOutput);
    def_io->get_term()->set_type(idb::IdbConnectType::kSignal);
    def_io->set_as_io();
    auto* def_inst_bus = def_design.createInstance("P[0]_reg_p", "BUF_ESC");
    auto* def_inst_lit = def_design.createInstance(R"(u\0)", "BUF_ESC");
    auto* def_net_bus = def_design.createOrFindNet("P[0]_reg_p_D");
    auto* def_net_shared = def_design.createOrFindNet("net9");
    assert(def_design.connectPinToNet(def_inst_bus->get_pin("Y"), def_net_bus));
    assert(def_design.connectPinToNet(def_io, def_net_bus));
    assert(def_design.connectPinToNet(def_inst_bus->get_pin("A"), def_net_shared));
    assert(def_design.connectPinToNet(def_inst_lit->get_pin("Y"), def_net_shared));

    ilvs::DataManager::initInst();
    LVSDM.getDatabase().get_netlist_data() = LVSI.wrapNetlistData(&nl_design, def_design.get_bus_bit_chars());
    LVSDM.getDatabase().get_def_data() = LVSI.wrapDefData(&def_design, def_design.get_bus_bit_chars());
    LVSDM.getDatabase().get_netlist_data().normalize();
    LVSDM.getDatabase().get_def_data().normalize();
    assert(LVSDM.getDatabase().get_netlist_data().get_instance_name_set().count("P[0]_reg_p") == 1);
    assert(LVSDM.getDatabase().get_netlist_data().get_instance_name_set().count(R"(u\0)") == 1);

    ilvs::EntityChecker::initInst();
    LVSEC.check();
    ilvs::EntityChecker::destroyInst();
    const auto& ec_ok = LVSDM.getDatabase().get_summary().ec_summary;
    assert(ec_ok.io_difference_num == 0);
    assert(ec_ok.instance_difference_num == 0);
    assert(ec_ok.net_difference_num == 0);
    ilvs::DataManager::destroyInst();

    // Collision guard: if both dup\[0\] and dup[0] exist in the same netlist, neither is merged.
    idb::IdbDesign col_nl_design(&esc_layout);
    col_nl_design.set_design_name("col_top");
    assert(col_nl_design.createInstance(R"(dup\[0\])", "BUF_ESC") != nullptr);
    assert(col_nl_design.createInstance("dup[0]", "BUF_ESC") != nullptr);
    assert(col_nl_design.createOrFindNet(R"(n_dup\[0\])") != nullptr);
    assert(col_nl_design.createOrFindNet("n_dup[0]") != nullptr);

    ilvs::NetlistData col_nl = LVSI.wrapNetlistData(&col_nl_design);
    assert(col_nl.get_instance_name_set().size() == 2);
    assert(col_nl.get_instance_name_set().count(R"(dup\[0\])") == 1);
    assert(col_nl.get_instance_name_set().count("dup[0]") == 1);
    assert(col_nl.get_net_map().size() == 2);
    assert(col_nl.get_net_map().count(R"(n_dup\[0\])") == 1);
    assert(col_nl.get_net_map().count("n_dup[0]") == 1);

    // Custom BUSBITCHARS "<>": only \< and \> are unescaped; \[ and \] remain literal.
    idb::IdbDesign custom_def(&esc_layout);
    custom_def.set_design_name("custom_bus");
    custom_def.get_bus_bit_chars()->setLeftDelimiter('<');
    custom_def.get_bus_bit_chars()->setRightDelimter('>');
    idb::IdbDesign custom_nl(&esc_layout);
    custom_nl.set_design_name("custom_bus");
    assert(custom_nl.createInstance(R"(u_bus\<0\>)", "BUF_ESC") != nullptr);
    assert(custom_nl.createInstance(R"(u_lit\[0\])", "BUF_ESC") != nullptr);
    ilvs::NetlistData custom_nl_wrapped = LVSI.wrapNetlistData(&custom_nl, custom_def.get_bus_bit_chars());
    assert(custom_nl_wrapped.get_instance_name_set().count("u_bus<0>") == 1);
    assert(custom_nl_wrapped.get_instance_name_set().count(R"(u_lit\[0\])") == 1);
  }

  {
    idb::IdbDesign lazy_design(&layout);
    lazy_design.set_design_name("lazy_pg");
    auto* master = layout.get_cell_master_list()->set_cell_master("PG_CELL");
    master->set_width(100);
    master->set_height(100);
    auto* pg = master->add_term("VDD");
    pg->set_type(idb::IdbConnectType::kPower);
    auto* shape = pg->add_port()->add_layer_shape();
    shape->set_layer(metal5);
    shape->add_rect(5, 5, 20, 20);
    auto* inst = lazy_design.createInstance("lazy", master, idb::IdbInstanceType::kNetlist, idb::IdbPlacementStatus::kPlaced, idb::IdbOrient::kN_R0, 100, 100);
    auto* special = lazy_design.createOrFindSpecialNet("VDD", idb::IdbConnectType::kPower);
    special->add_wildcard_instance_pin("VDD");
    assert(inst != nullptr && inst->get_existing_pin_list()->get_pin_num() == 0);
    auto physical = LVSI.wrapDefData(&lazy_design);
    assert(physical.get_physical_graph().get_power_instance_pin_net_map().at("lazy/VDD") == "VDD");
    assert(inst->find_existing_pin("VDD") != nullptr);
    assert(special->get_instance_pin_list()->get_pin_num() == 0);
  }

  // Placed cell master LEF OBS shapes are wrapped with same-cell PIN ports carved out.
  {
    idb::IdbLayout obs_layout;
    obs_layout.initDie(0, 0, 1000, 1000);
    auto* m1 = obs_layout.get_layers()->set_layer("MET1", "ROUTING");
    m1->set_id(1);
    auto* m2 = obs_layout.get_layers()->set_layer("MET2", "ROUTING");
    m2->set_id(2);
    auto* master = obs_layout.get_cell_master_list()->set_cell_master("MACRO_OBS");
    master->set_width(100);
    master->set_height(100);
    auto* term = master->add_term(nullptr);
    term->set_name("A");
    auto* port = term->add_port(nullptr);
    auto* pin_shape = port->add_layer_shape();
    pin_shape->set_layer(m1);
    pin_shape->add_rect(20, 20, 40, 40);
    auto* via_master = new idb::IdbViaMaster();
    via_master->set_type_fixed();
    via_master->get_bottom_layer_shape()->set_layer(m1);
    via_master->get_bottom_layer_shape()->add_rect(-5, -5, 5, 5);
    via_master->get_top_layer_shape()->set_layer(m2);
    via_master->get_top_layer_shape()->add_rect(-5, -5, 5, 5);
    auto* port_via = new idb::IdbVia();
    port_via->set_instance(via_master);
    port_via->set_coordinate(70, 70);
    port->add_via(port_via);
    auto* obs = master->add_obs(nullptr);
    auto* obs_layer = obs->add_obs_layer(nullptr);
    obs_layer->get_shape()->set_layer(m1);
    obs_layer->get_shape()->add_rect(0, 0, 100, 100);

    idb::IdbDesign obs_design(&obs_layout);
    obs_design.set_design_name("obs_top");
    auto* placed = obs_design.createInstance("u_placed", "MACRO_OBS");
    placed->set_status_placed();
    placed->set_orient(idb::IdbOrient::kN_R0, false);
    placed->set_coodinate(100, 200);
    assert(obs_design.connectPinToNet(placed->get_pin_list()->find_pin("A"), obs_design.createOrFindNet("pin_access")));
    auto* unplaced = obs_design.createInstance("u_unplaced", "MACRO_OBS");
    unplaced->set_status_unplaced();

    ilvs::DefData obs_def = LVSI.wrapDefData(&obs_design);
    const auto& obs_shapes = obs_def.get_physical_graph().get_obstacle_shape_list();
    assert(!obs_shapes.empty());
    const auto overlaps = [](const ilvs::Shape& shape, int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y) {
      return std::max(shape.get_ll_x(), ll_x) < std::min(shape.get_ur_x(), ur_x) && std::max(shape.get_ll_y(), ll_y) < std::min(shape.get_ur_y(), ur_y);
    };
    for (const auto& item : obs_shapes) {
      assert(obs_def.get_physical_graph().get_obs_instance_name(item.obs_instance_id) == "u_placed");
      assert(!overlaps(item.shape, 120, 220, 140, 240));
      assert(!overlaps(item.shape, 165, 265, 175, 275));
    }
  }

  // A foreign wire crossing a placed cell's unconnected signal pin is a short, even without LEF OBS.
  {
    idb::IdbLayout layout;
    layout.initDie(0, 0, 1000, 1000);
    auto* m1 = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("MET1", "ROUTING"));
    m1->set_id(1);
    m1->set_width(10);
    auto* master = layout.get_cell_master_list()->set_cell_master("NO_OBS");
    master->set_width(100);
    master->set_height(100);
    for (const auto* name : {"A", "VDD"}) {
      auto* term = master->add_term(name);
      term->set_type(name == std::string_view("A") ? idb::IdbConnectType::kSignal : idb::IdbConnectType::kPower);
      auto* shape = term->add_port(nullptr)->add_layer_shape();
      shape->set_layer(m1);
      const int32_t x = term->is_pdn() ? 60 : 20;
      shape->add_rect(x, 20, x + 20, 40);
    }

    idb::IdbDesign design(&layout);
    auto* instance = design.createInstance("U0", "NO_OBS");
    instance->set_status_placed();
    instance->set_orient(idb::IdbOrient::kN_R0, false);
    instance->set_coodinate(100, 200);
    auto* wire = design.createOrFindNet("foreign")->get_wire_list()->add_wire()->add_segment();
    wire->set_layer(m1);
    wire->add_point(110, 230);
    wire->add_point(190, 230);

    ilvs::DataManager::initInst();
    auto& database = LVSDM.getDatabase();
    database.get_def_data() = LVSI.wrapDefData(&design);
    ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
    const auto& graph = database.get_def_data().get_physical_graph();
    const auto& markers = graph.get_short_marker_list();
    assert(markers.size() == 1);
    const auto& marker = markers.front();
    assert(marker.first_net_id == graph.getNetId("foreign"));
    assert(marker.second_net_id == -1);
    assert(graph.get_obs_instance_name(marker.obs_instance_id) == "U0");
    assert(marker.bounds.get_ll_x() == 120 && marker.bounds.get_ur_x() == 140);
    ilvs::DataManager::destroyInst();
  }

  ilvs::LVSInterface::destroyInst();
  return 0;
}
