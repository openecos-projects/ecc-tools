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
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "checker/check_connection.h"

#include <cassert>
#include <memory>

#include "IdbNet.h"
#include "IdbViaMaster.h"
#include "IdbLayer.h"

void testMixedConnectivity()
{
  idb::IdbLayerRouting m1;
  m1.set_name("M1");
  m1.set_order(1);
  m1.set_width(100);
  idb::IdbLayerRouting m2;
  m2.set_order(3);
  m2.set_width(100);
  idb::IdbPin in;
  idb::IdbPin out;
  in.set_pin_name("IN");
  out.set_pin_name("OUT");
  idb::IdbNetList nets;
  auto& net = *nets.add_net("mixed");
  auto add_pin = [&](idb::IdbPin& pin, int x, int y) {
    auto shape = std::make_unique<idb::IdbLayerShape>();
    shape->set_layer(&m1);
    shape->add_rect(x - 2, y - 2, x + 2, y + 2);
    pin.get_port_box_list().push_back(shape.release());
    net.add_io_pin(&pin);
  };
  add_pin(in, 100, 290);
  add_pin(out, 3000, 100);
  assert(net.get_pin_number() == 2);
  auto* special = net.get_special_wire_list()->add_wire()->add_segment();
  special->set_layer(&m1);
  special->set_route_width(400);
  special->add_point(100, 100);
  special->add_point(2000, 100);
  auto* regular = net.get_wire_list()->add_wire()->add_segment();
  regular->set_layer(&m1);
  regular->add_point(2050, 100);
  regular->add_point(3000, 100);
  auto connected = [&]() { return idm::CheckNet(&net).checkNetConnection() == idm::CheckInfo::kConnected; };
  assert(net.checkConnection() && connected());
  auto* stripe = nets.add_net("decoration", idb::IdbConnectType::kSignal);
  stripe->set_has_special_def_section();
  auto* metal = stripe->get_special_wire_list()->add_wire()->add_segment();
  metal->set_layer(&m1);
  metal->set_route_width(400);
  metal->add_point(100, 800);
  metal->add_point(2000, 800);
  assert(idm::CheckNet(stripe).checkNetConnection() == idm::CheckInfo::kNone);
  assert(nets.checkConnection());
  regular->get_point_start()->set_xy(2051, 100);
  assert(!net.checkConnection() && !connected());
  assert(!nets.checkConnection());

  auto& rule = nets.get_non_default_rules()["wide"];
  rule.name = "wide";
  rule.layers.push_back({"M1", 200, {}, 180, 125});
  net.set_non_default_rule_name("wide");
  regular->get_point_start()->set_xy(2125, 100);
  assert(net.checkConnection() && connected());
  regular->get_point_start()->set_xy(2126, 100);
  assert(!net.checkConnection() && !connected());
  regular->get_point_start()->set_xy(2051, 100);
  regular->set_taper();
  assert(!net.checkConnection() && !connected());
  regular->set_taper_rule_name("missing");
  assert(!net.checkConnection() && !connected());
  regular->set_taper_rule_name("");
  net.set_non_default_rule_name("");
  auto* patch = net.get_special_wire_list()->add_wire()->add_segment();
  patch->set_is_rect(true);
  patch->set_delta_rect(1999, 80, 2002, 120);
  patch->set_layer(&m2);
  assert(!net.checkConnection() && !connected());
  patch->set_layer(&m1);
  assert(net.checkConnection() && connected());

  regular->set_layer(&m2);
  out.get_port_box_list().front()->set_layer(&m2);
  assert(!net.checkConnection() && !connected());
  idb::IdbLayerCut cut;
  cut.set_order(2);
  auto via = std::make_unique<idb::IdbVia>();
  auto* master = via->get_instance();
  master->set_type_fixed();
  for (const auto& [name, layer] : std::vector<std::pair<std::string, idb::IdbLayer*>>{{"M1", &m1}, {"C1", &cut}, {"M2", &m2}}) {
    auto* fixed = master->add_fixed(name);
    fixed->set_layer(layer);
    fixed->add_rect(-5, -5, 5, 5);
  }
  master->set_via_shape();
  via->set_coordinate(2000, 100);
  assert(via->get_bottom_layer_shape().get_layer() == &m1);
  assert(via->get_top_layer_shape().get_layer() == &m2);
  auto* bridge = net.get_special_wire_list()->add_wire()->add_segment();
  bridge->set_is_via(true);
  bridge->set_via(via.release());
  assert(net.checkConnection() && connected());
  bridge->get_via()->set_coordinate(2000, 700);
  assert(!net.checkConnection() && !connected());
  bridge->get_via()->set_coordinate(1600, -200);
  assert(bridge->set_via_array({3, 2, 200, 300}));
  assert(net.checkConnection() && connected());  // far member (2000,100) only
  bridge->get_via()->set_coordinate(1800, 100);
  assert(bridge->set_via_array({2, 1, 400, 0}));
  assert(!net.checkConnection() && !connected());  // distinct members touch separate pin components
  auto* arm = net.get_special_wire_list()->add_wire()->add_segment();
  arm->set_layer(&m1);
  arm->set_polygon({{1900, 10}, {2220, 10}, {2220, 120}, {2180, 120}, {2180, 50}, {1900, 50}});
  assert(net.checkConnection() && connected());
}

int main()
{
  testMixedConnectivity();
  idm::NetGraph graph;
  graph.set_id(0);

  graph.add_vertex(42);
  assert(graph.get_vertex_num() == 1);
  assert(graph.get_edge_num() == 0);
  assert(!graph.has_ring());

  graph.add_edge(42, 100);
  graph.add_edge(100, 7);
  assert(graph.get_vertex_num() == 3);
  assert(graph.get_edge_num() == 2);
  assert(!graph.has_ring());

  graph.add_edge(7, 42);
  assert(graph.get_edge_num() == 3);
  assert(graph.has_ring());

  return 0;
}
