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
#include <algorithm>

#include "support/InterfaceFixture.hpp"
#include "topology/SpefTopologyBuilder.hh"

namespace ircx::test {

void checkExtraction()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.init();
  require(RCXDM.getDatabase().get_corner_data_list().size() == 1, "process corner was not loaded");
  RCXI.runRCX();
  const auto& resistance = RCXDM.getDatabase().get_rc_data().get_corner_net_resistance_list(ircx::CornerNetIdx(0, 0));
  // RPSQ 0.12 ohm/square, length 1 um, width 0.2 um: R = 0.6 ohm.
  require(resistance.size() == 1 && std::isfinite(resistance[0]) && std::abs(resistance[0] - 0.6) < 1e-10,
          "interface did not extract the expected wire resistance");
  RCXI.destroyRCX();

  std::ifstream spef(fixture.directory() / "output/spef_writer/interface_test_TYPICAL_25C.spef");
  require(spef.is_open(), "interface did not write the SPEF");
  bool found_design = false;
  bool found_resistance = false;
  for (std::string line; std::getline(spef, line);) {
    found_design |= line == "*DESIGN \"interface_test\"";
    if (line == "*RES") {
      int index = 0;
      std::string from, to;
      double value = 0.0;
      require(static_cast<bool>(spef >> index >> from >> to >> value), "missing SPEF resistor");
      require(index == 1 && from != to && std::isfinite(value) && std::abs(value - 0.6) < 1e-6,
              "SPEF resistor does not match the extracted wire");
      found_resistance = true;
    }
  }
  require(found_design && found_resistance, "SPEF is missing the design or resistance section");
}

void checkMultiCutVia()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.addMultiCutVia();
  fixture.init();
  auto& database = RCXDM.getDatabase();
  auto& vias = database.get_layout_data().get_net_list().front().get_via_list();
  require(vias.size() == 1 && vias.front().get_cut_rects().size() == 2, "multi-cut via was lost during layout import");
  RCXI.runRCX();
  auto edges = database.get_topo_pool().get_net_edge_list(0);
  const auto& resistance = database.get_rc_data().get_corner_net_resistance_list(ircx::CornerNetIdx(0, 0));
  require(edges.size() == 3 && resistance.size() == 3, "expected a wire and two parallel cut resistors");
  require(edges[1].get_start_node_idx() == edges[2].get_start_node_idx() && edges[1].get_end_node_idx() == edges[2].get_end_node_idx(),
          "cut resistors must connect the same top and bottom metal");
  require(std::abs(resistance[1] - 4.0) < 1e-10 && std::abs(resistance[2] - 4.0) < 1e-10, "cut resistance must exclude inter-cut space");
  RCXI.destroyRCX();
}

Segment addTouchingRoute(Net& net)
{
  Segment second = net.get_segment_list().at(0);
  const auto shape = second.get_shape();
  const auto start = second.get_start_point();
  const auto end = second.get_end_point();
  const auto width = gtl::yh(shape) - gtl::yl(shape);
  second.set_shape(GTLRectInt(gtl::xl(shape), gtl::yl(shape) + width, gtl::xh(shape), gtl::yh(shape) + width));
  second.set_start_point(GTLPointInt(start.x(), start.y() + width));
  second.set_end_point(GTLPointInt(end.x(), end.y() + width));
  net.get_segment_list().push_back(second);
  return second;
}

void checkTouchingRoutes()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.init();
  auto& database = RCXDM.getDatabase();
  auto& layout = database.get_layout_data();
  auto& net = layout.get_net_list().at(0);
  Segment second = addTouchingRoute(net);
  const auto start = net.get_segment_list().front().get_start_point();
  const auto end = net.get_segment_list().front().get_end_point();
  auto& names = database.get_spef_name_data();
  const std::array<std::pair<const char*, GTLPointInt>, 4> terminals{{
      {"lower_in", start}, {"lower_out", end}, {"upper_in", second.get_start_point()}, {"upper_out", second.get_end_point()}}};
  for (std::size_t i = 0; i < terminals.size(); ++i) {
    const auto& [name, point] = terminals[i];
    const Direction direction = i % 2 == 0 ? Direction::kInput : Direction::kOutput;
    Pin pin;
    pin.set_pin_name(name);
    pin.set_direction(direction);
    LayerShape port;
    port.set_layer_idx(second.get_layer_idx());
    port.set_shape(GTLRectInt(point.x() - 20, point.y() - 20, point.x() + 20, point.y() + 20));
    pin.get_layer_shape_list().push_back(port);
    net.get_pin_list().push_back(pin);
    names.get_port_name_list().emplace_back(name);
    names.get_port_direction_list().push_back(direction);
  }
  RCXDM.getConfig().report_geometry = true;
  RCXI.runRCX();

  const auto path = fixture.directory() / "output/spef_writer/interface_test_TYPICAL_25C.spef";
  spef::SpefReader reader;
  require(reader.read(path.string()), "cannot read same-net contact SPEF");
  reader.expandName();
  const auto& extracted = reader.getSpefFile()->nets.at(0);
  std::set<std::string> port_names;
  for (const auto& conn : extracted.conns) {
    if (conn.conn_type == spef::ConnectionType::kExternal) port_names.insert(conn.pin_port_name);
  }
  require(port_names == std::set<std::string>{"lower_in", "lower_out", "upper_in", "upper_out"}, "same-net contact lost a port");
  require(extracted.ress.size() == 3, "touching routes should have one conductor and two port connections");
  std::vector<double> values;
  for (const auto& res : extracted.ress) values.push_back(res.res_or_cap);
  std::sort(values.begin(), values.end());
  requireNear(values[0], .001);
  requireNear(values[1], .001);
  requireNear(values[2], .3);

  TopoPool replay;
  require(run_rcx_from_topology::SpefTopologyBuilder(replay).build(layout, database.get_layer_table(), path.string(), true),
          "cannot replay the same-net contacts exported by iRCX");
  require(replay.get_net_edge_list(0).size() == 3, "replay lost same-net connections");
  require(std::ranges::count_if(replay.get_net_edge_list(0), &TopoEdge::get_is_contact) == 2,
          "replay turned electrical connections into physical wire");
  RCXI.destroyRCX();
}

void checkDuplicateContacts()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.init();
  auto& database = RCXDM.getDatabase();
  auto& net = database.get_layout_data().get_net_list().front();
  Segment second = addTouchingRoute(net);
  const auto start = net.get_segment_list().front().get_start_point();
  const auto end = net.get_segment_list().front().get_end_point();
  const auto layer = second.get_layer_idx();

  Segment crossbar;
  crossbar.set_layer_idx(layer);
  crossbar.set_start_point(start);
  crossbar.set_end_point(second.get_start_point());
  crossbar.set_shape(GTLRectInt(start.x() - 20, start.y(), start.x() + 20, second.get_start_point().y()));
  net.get_segment_list().push_back(crossbar);

  for (const auto& point : {end, second.get_end_point()}) {
    Via via;
    via.set_via_name("V12");
    via.set_point(point);
    LayerShape enclosure;
    enclosure.set_layer_idx(layer);
    enclosure.set_shape(GTLRectInt(point.x() - 20, point.y() - 110, point.x() + 20, point.y() + 110));
    via.set_top_layer_shape(enclosure);
    enclosure.set_layer_idx(layer + 1);
    enclosure.set_shape(GTLRectInt(point.x() - 20, point.y() - 20, point.x() + 20, point.y() + 20));
    via.set_cut_layer_shape(enclosure);
    enclosure.set_layer_idx(layer + 2);
    via.set_bottom_layer_shape(enclosure);
    net.get_via_list().push_back(via);
  }

  TopoBuilder::initInst();
  RCXTB.build();
  TopoBuilder::destroyInst();
  auto& pool = database.get_topo_pool();
  const auto edges = pool.get_net_edge_list(0);
  require(edges.size() == 5, "touching routes have duplicate electrical connections");
  require(std::ranges::count_if(edges, &TopoEdge::get_is_contact) == 1, "expected a contact only at the end without a crossbar");
  require(std::ranges::count_if(edges, &TopoEdge::get_is_via) == 2, "contact de-duplication lost the vias");
  require(std::ranges::count_if(edges, &TopoEdge::get_is_wire) == 2, "expected one merged route and the original crossbar");
}

void checkFacingWalls()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.addNet("n1", 1205);
  fixture.addNet("n2", 1420);
  std::ofstream(fixture.directory() / "typical.itf")
      << "HALF_NODE_SCALE_FACTOR=.9\nCONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 CAPACITIVE_ONLY_ETCH=-.009 }\n";
  {
    // The 5 nm and 15 nm drawn gaps close by 13.5 nm and 4.5 nm.
    // The two walls of the middle wire must use different lookup widths.
    std::ofstream table(fixture.directory() / "typical.captab");
    auto sample = [&](double width, int low, int high) {
      table << "P M1 SUBSTRATE - " << width << '\n';
      for (double l : {-1., .00001}) for (double r : {-1., .00001})
        table << l << ' ' << r << ' ' << low + high << ' ' << (l < 0 ? 0 : high) << ' ' << (r < 0 ? 0 : high)
              << ' ' << low << ' ' << high << '\n';
    };
    sample(.2125, 1, 2);
    sample(.2175, 3, 4);
    sample(.22, 5, 6);
  }
  fixture.init();
  RCXI.runRCX();
  auto& rc = RCXDM.getDatabase().get_rc_data();
  const double ground[] = {5 + 2, 1 + 4, 3 + 6};
  for (int net = 0; net < 3; ++net) {
    requireNear(rc.get_corner_net_ground_capacitance_list({0, net}).at(0), 1.2 * ground[net]);
    requireNear(rc.get_corner_net_resistance_list({0, net}).at(0), .6);
  }
  std::vector<double> coupling;
  for (const auto& item : rc.get_merged_coupling_capacitance_map()) coupling.push_back(item.second.at(0));
  std::sort(coupling.begin(), coupling.end());
  require(coupling.size() == 2, "closed gaps changed the coupling topology");
  requireNear(coupling[0], 1.2 * 2);
  requireNear(coupling[1], 1.2 * 4);
  RCXI.destroyRCX();
}

void checkSameNetJog(bool flush)
{
  InterfaceFixture fixture;
  fixture.prepare();
  std::ofstream(fixture.directory() / "typical.itf")
      << "CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 CAPACITIVE_ONLY_ETCH=-.009 }\n";
  std::ofstream(fixture.directory() / "typical.captab")
      << "P M1 SUBSTRATE - .218\n-1 -1 1 0 0\n-1 .2 2 0 3\n.2 -1 2 3 0\n.2 .2 3 3 3\n";
  fixture.init();
  auto& db = RCXDM.getDatabase();
  auto& segments = db.get_layout_data().get_net_list().front().get_segment_list();
  // The vertical leg fills the 5 nm gap between the two horizontal end extensions.
  const auto layer = segments.front().get_layer_idx();
  if (flush) segments.front().set_shape({900, 900, 2000, 1100});
  auto append = [&](GTLPointInt start, GTLPointInt end, GTLRectInt shape) {
    auto& segment = segments.emplace_back();
    segment.set_layer_idx(layer);
    segment.set_start_point(start);
    segment.set_end_point(end);
    segment.set_shape(shape);
  };
  append({2000, 1000}, {2000, 1205}, {1900, 900, 2100, 1305});
  append({2000, 1205}, {3000, 1205}, {flush ? 2000 : 1900, 1105, 3100, 1305});
  RCXI.runRCX();

  auto& rc = db.get_rc_data();
  const auto& resistance = rc.get_corner_net_resistance_list({0, 0});
  require(resistance.size() == 3, "jog lost a resistive leg");
  requireNear(resistance[1], .12 * .205 / .2);
  require(rc.get_merged_coupling_capacitance_map().empty(), "jog produced self coupling");
  const auto& ground = rc.get_corner_net_ground_capacitance_list({0, 0});
  // The same metal contour must give the same capacitance with flush ends.
  requireNear(ground.at(0), 1.2);
  requireNear(ground.at(1), .405);
  requireNear(ground.at(2), 1.2);
  RCXI.destroyRCX();
}

void checkMergedRouteLoop()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.init();
  auto& database = RCXDM.getDatabase();
  auto& segments = database.get_layout_data().get_net_list().front().get_segment_list();
  const auto layer = segments.front().get_layer_idx();
  segments.clear();
  for (const int32_t row : {1000, 1200}) {
    Segment horizontal;
    horizontal.set_layer_idx(layer);
    horizontal.set_start_point(GTLPointInt(1000, row));
    horizontal.set_end_point(GTLPointInt(1200, row));
    horizontal.set_shape(GTLRectInt(980, row - 100, 1220, row + 100));
    segments.push_back(horizontal);
  }
  for (const int32_t column : {1000, 1200}) {
    Segment vertical;
    vertical.set_layer_idx(layer);
    vertical.set_start_point(GTLPointInt(column, 1000));
    vertical.set_end_point(GTLPointInt(column, 1200));
    vertical.set_shape(GTLRectInt(column - 100, 980, column + 100, 1220));
    segments.push_back(vertical);
  }

  TopoBuilder::initInst();
  RCXTB.build();
  TopoBuilder::destroyInst();
  auto& pool = database.get_topo_pool();
  const auto edges = pool.get_net_edge_list(0);
  require(std::ranges::count_if(edges, &TopoEdge::get_is_wire) == 2, "expected two merged conductors");
  require(std::ranges::count_if(edges, &TopoEdge::get_is_contact) == 2, "merging transverse routes lost a corner connection");
}

void checkDensityMetal()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.addDensityMetal();
  fixture.init();
  const auto& shapes = RCXDM.getDatabase().get_layout_data().get_density_metal_shapes();
  require(shapes.size() == 19, "pins, via landings, special path legs, and fills must reach density geometry");
  std::set<int32_t> starts;
  bool horizontal=false,vertical=false,patch=false,patched_wire=false;
  for (const auto& shape : shapes) {
    if (gtl::yl(shape.get_shape())>0) {
      horizontal |= shape.get_shape()==GTLRectInt(3000,950,4050,1050);
      vertical |= shape.get_shape()==GTLRectInt(3950,950,4050,2025);
      patch |= shape.get_shape()==GTLRectInt(5000,3000,5100,3100);
      patched_wire |= shape.get_shape()==GTLRectInt(3000,2950,4000,3050);
      continue;
    }
    require(gtl::xh(shape.get_shape()) - gtl::xl(shape.get_shape()) == 100, "pin rectangles were replaced by a bounding box");
    starts.insert(gtl::xl(shape.get_shape()));
  }
  require(starts == std::set<int32_t>{0, 200, 400, 600, 800, 1000, 1200, 1400, 1600, 1800, 2000, 2200, 2400, 2600, 2800},
          "density geometry has incorrect database coordinates");
  require(horizontal && vertical,"every special route leg and endpoint extension must survive a via-marked path");
  require(patch && patched_wire,"a patch and route body in one special path must both survive");
  RCXI.wrapDensityMetal();
  require(shapes.size() == 19, "rebuilding the physical shape snapshot must not accumulate stale rectangles");
  RCXI.destroyRCX();
}

void checkViaAtInteriorRoutePoint()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.init();
  auto& database = RCXDM.getDatabase();
  auto& net = database.get_layout_data().get_net_list().front();
  const auto layer = net.get_segment_list().front().get_layer_idx();
  Via via;
  via.set_point(GTLPointInt(1500, 1000));
  via.set_via_name("V12");
  via.set_bottom_layer_shape(LayerShape(layer, GTLRectInt(1450, 950, 1550, 1050)));
  via.set_cut_layer_shape(LayerShape(layer + 1, GTLRectInt(1480, 980, 1520, 1020)));
  via.set_top_layer_shape(LayerShape(layer + 2, GTLRectInt(1450, 950, 1550, 1050)));
  net.get_via_list().push_back(std::move(via));

  TopoBuilder::initInst();
  RCXTB.build();
  TopoBuilder::destroyInst();
  auto& pool = database.get_topo_pool();
  const auto edges = pool.get_net_edge_list(0);
  require(edges.size() == 3, "a via on the interior of the route must split it into two edges");
  require(edges[2].get_is_via() && edges[0].get_is_wire() && edges[1].get_is_wire(), "split route or via missing");
  require(edges[0].get_end_node_idx() == edges[1].get_start_node_idx()
              && edges[0].get_end_node_idx() == edges[2].get_end_node_idx(),
          "the via and both routed edges must share the layer node");
  require(gtl::xh(edges[0].get_shape()) == 1500 && gtl::xl(edges[1].get_shape()) == 1500,
          "splitting introduced a gap or counted metal twice at the via");
}

void checkPinToViaContact()
{
  for (const int32_t gap : {0, 10}) {
    InterfaceFixture fixture;
    fixture.prepare();
    fixture.init();
    auto& database = RCXDM.getDatabase();
    auto& net = database.get_layout_data().get_net_list().front();
    const auto layer = net.get_segment_list().front().get_layer_idx();
    Pin pin;
    pin.set_pin_name("landing");
    pin.get_layer_shape_list().emplace_back(layer, GTLRectInt(1900, 900, 2100, 1100));
    net.get_pin_list().push_back(std::move(pin));
    Via via;
    via.set_via_name("V12");
    via.set_point(GTLPointInt(2200 + gap, 1000));
    via.set_bottom_layer_shape(LayerShape(layer, GTLRectInt(2100 + gap, 900, 2300 + gap, 1100)));
    via.set_cut_layer_shape(LayerShape(layer + 1, GTLRectInt(2180 + gap, 980, 2220 + gap, 1020)));
    via.set_top_layer_shape(LayerShape(layer + 2, GTLRectInt(2160 + gap, 960, 2240 + gap, 1040)));
    net.get_via_list().push_back(std::move(via));

    TopoBuilder::initInst();
    RCXTB.build();
    TopoBuilder::destroyInst();
    auto& pool = database.get_topo_pool();
    const auto edges = pool.get_net_edge_list(0);
    if (gap > 0) {
      require(edges.size() == 2, "a separated pin and via enclosure cannot conduct");
      continue;
    }
    require(edges.size() == 3, "touching pin and via enclosure must contribute one conducting edge");
    require(edges[1].get_is_wire() && edges[1].get_shape() == GTLRectInt(2000, 900, 2200, 1100), "connection must stay in the existing metal");
    require(edges[0].get_end_node_idx() == edges[1].get_start_node_idx() && edges[1].get_end_node_idx() == edges[2].get_end_node_idx(),
            "the new metal edge must connect the existing terminal to the via");
  }
}

void checkViaEnclosureFace()
{
  for (const int32_t gap : {0, 1}) {
    InterfaceFixture fixture;
    fixture.prepare();
    fixture.init();
    auto& database = RCXDM.getDatabase();
    auto& net = database.get_layout_data().get_net_list().front();
    const auto layer = net.get_segment_list().front().get_layer_idx();
    for (const int32_t x : {2200, 2400 + gap}) {
      Via via;
      via.set_via_name("V12");
      via.set_point(GTLPointInt(x, 2000));
      via.set_bottom_layer_shape(LayerShape(layer, GTLRectInt(x - 100, 1950, x + 100, 2050)));
      via.set_cut_layer_shape(LayerShape(layer + 1, GTLRectInt(x - 20, 1980, x + 20, 2020)));
      via.set_top_layer_shape(LayerShape(layer + 2, GTLRectInt(x - 30, 1970, x + 30, 2030)));
      net.get_via_list().push_back(std::move(via));
    }

    TopoBuilder::initInst();
    RCXTB.build();
    TopoBuilder::destroyInst();
    auto& pool = database.get_topo_pool();
    const auto edges = pool.get_net_edge_list(0);
    if (gap > 0) {
      require(edges.size() == 3, "via enclosures with a positive gap must not conduct");
      continue;
    }
    require(edges.size() == 4, "via enclosures with a shared face must contribute one conducting edge");
    require(edges[1].get_is_wire() && edges[1].get_shape() == GTLRectInt(2200, 1950, 2400, 2050),
            "the connection must lie within the two enclosures");
    require(edges[1].get_start_node_idx() == edges[2].get_end_node_idx() && edges[1].get_end_node_idx() == edges[3].get_end_node_idx(),
            "the wire must connect the two vias on the touching layer");
  }
}

void checkOffsetPinToViaContact()
{
  for (const int32_t shift : {0, -40}) {
    InterfaceFixture fixture;
    fixture.prepare();
    fixture.init();
    auto& database = RCXDM.getDatabase();
    auto& net = database.get_layout_data().get_net_list().front();
    const auto layer = net.get_segment_list().front().get_layer_idx();
    Pin pin;
    pin.set_pin_name("offset_landing");
    pin.get_layer_shape_list().emplace_back(layer, GTLRectInt(1880, 975, 2120, 1300));
    net.get_pin_list().push_back(std::move(pin));
    const auto x = 1850 + shift;
    Via via;
    via.set_via_name("V12");
    via.set_point(GTLPointInt(x, 1150));
    via.set_bottom_layer_shape(LayerShape(layer, GTLRectInt(x - 50, 1100, x + 50, 1200)));
    via.set_cut_layer_shape(LayerShape(layer + 1, GTLRectInt(x - 20, 1130, x + 20, 1170)));
    via.set_top_layer_shape(LayerShape(layer + 2, GTLRectInt(x - 30, 1120, x + 30, 1180)));
    net.get_via_list().push_back(std::move(via));

    TopoBuilder::initInst();
    RCXTB.build();
    TopoBuilder::destroyInst();
    auto& pool = database.get_topo_pool();
    const auto edges = pool.get_net_edge_list(0);
    if (shift != 0) {
      require(edges.size() == 2, "a separated offset terminal and via enclosure cannot conduct");
      continue;
    }
    require(edges.size() == 4, "the offset terminal and via enclosure must connect through their shared metal");
    const auto& tap = edges[1];
    const auto& stem = edges[2];
    require(tap.get_shape() == GTLRectInt(1850, 1100, 2000, 1200) && stem.get_shape() == GTLRectInt(1880, 1000, 2120, 1150),
            "the two legs must stay inside the placed pin and via geometries");
    require(edges[0].get_end_node_idx() == stem.get_start_node_idx() && stem.get_end_node_idx() == tap.get_end_node_idx()
                && tap.get_start_node_idx() == edges[3].get_end_node_idx(),
            "the offset connection must join the original terminal and via");
  }
}

void checkTopoRebuildAndPinOnlySpan()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.addNet("n1", 3000);
  fixture.init();
  auto& database = RCXDM.getDatabase();

  // 1. Rebuilding TopoBuilder twice on a multi-net design must keep all node indices valid and stable.
  TopoBuilder::initInst();
  RCXTB.build();
  const auto first_nodes_0 = database.get_topo_pool().get_net_node_list(0).size();
  const auto first_nodes_1 = database.get_topo_pool().get_net_node_list(1).size();
  RCXTB.build();
  TopoBuilder::destroyInst();
  auto& pool = database.get_topo_pool();
  require(pool.get_net_node_list(0).size() == first_nodes_0 && pool.get_net_node_list(1).size() == first_nodes_1
              && pool.get_node_pool().size() == first_nodes_0 + first_nodes_1,
          "rebuilding TopoBuilder changed multi-net node counts");
  const auto total_nodes = static_cast<int32_t>(pool.get_node_pool().size());
  for (int32_t net_idx = 0; net_idx < 2; ++net_idx) {
    for (const auto& edge : pool.get_net_edge_list(net_idx)) {
      require(edge.get_start_node_idx() >= 0 && edge.get_start_node_idx() < total_nodes
                  && edge.get_end_node_idx() >= 0 && edge.get_end_node_idx() < total_nodes,
              "rebuilding TopoBuilder left out-of-range edge node indices");
    }
  }

  // 2. Pin-only net: a disconnected wider same-layer pin shape must not shorten the narrow shape's span,
  //    whereas a touching wider same-layer pin shape must shorten the crossing end by half width.
  auto& net0 = database.get_layout_data().get_net_list().at(0);
  const auto layer = net0.get_segment_list().front().get_layer_idx();
  for (const bool touching : {false, true}) {
    net0.get_segment_list().clear();
    net0.get_via_list().clear();
    net0.get_pin_list().clear();
    Pin pin;
    pin.set_pin_name("p_span");
    pin.get_layer_shape_list().emplace_back(layer, GTLRectInt(0, 0, 1000, 100));
    if (touching) {
      pin.get_layer_shape_list().emplace_back(layer, GTLRectInt(-100, -100, 100, 200));
    } else {
      pin.get_layer_shape_list().emplace_back(layer, GTLRectInt(-100, 500, 100, 900));
    }
    net0.get_pin_list().push_back(std::move(pin));

    TopoBuilder::initInst();
    RCXTB.build();
    TopoBuilder::destroyInst();
    auto nodes = database.get_topo_pool().get_net_node_list(0);
    bool has_x0 = false;
    bool has_x50 = false;
    for (auto& node : nodes) {
      if (node.get_point() == GTLPointInt(0, 50)) {
        has_x0 = true;
      }
      if (node.get_point() == GTLPointInt(50, 50)) {
        has_x50 = true;
      }
    }
    if (touching) {
      require(!has_x0 && has_x50, "touching wider same-layer shape failed to shorten pin crossing end");
    } else {
      require(has_x0 && !has_x50, "disconnected wider same-layer shape falsely shortened pin span");
    }
  }

  // 3. Independent R/C initialization: re-running CapExtractor must not double-accumulate,
  //    re-running ResExtractor must not erase previously extracted ground or coupling
  //    capacitance, and resistance-only extraction must leave RCData valid for SPEFWriter.
  {
    InterfaceFixture rc_fixture;
    rc_fixture.prepare();
    {
      std::ofstream captab(rc_fixture.directory() / "typical.captab", std::ios::trunc);
      captab << "P M1 SUBSTRATE - .2\n"
             << "-1 -1 0.10 0 0\n"
             << "-1 .2 0.08 0 0.05\n"
             << ".2 -1 0.08 0.05 0\n"
             << ".2 .2 0.06 0.05 0.05\n";
    }
    rc_fixture.addNet("n1", 1400);
    rc_fixture.init();
    RCXI.runRCX();
    auto& rc = RCXDM.getDatabase().get_rc_data();
    const double initial_res = rc.get_corner_net_resistance_list({0, 0}).at(0);
    const double initial_cap = rc.get_corner_net_ground_capacitance_list({0, 0}).at(0);
    const auto initial_coupling = rc.get_merged_coupling_capacitance_map();
    require(initial_res > 0.0, "expected positive resistance for R/C re-run test");
    require(initial_cap > 0.0, "expected positive ground capacitance for R/C re-run test");
    require(!initial_coupling.empty() && initial_coupling.begin()->second.at(0) > 0.0,
            "expected positive coupling capacitance for R/C re-run test");

    CapExtractor::initInst();
    RCXCE.extract();
    CapExtractor::destroyInst();
    require(rc.get_corner_net_ground_capacitance_list({0, 0}).at(0) == initial_cap,
            "re-running CapExtractor changed ground capacitance");
    require(rc.get_merged_coupling_capacitance_map() == initial_coupling,
            "re-running CapExtractor changed coupling capacitance");
    require(rc.get_corner_net_resistance_list({0, 0}).at(0) == initial_res,
            "re-running CapExtractor altered resistance");

    ResExtractor::initInst();
    RCXRE.extract();
    ResExtractor::destroyInst();
    require(rc.get_corner_net_resistance_list({0, 0}).at(0) == initial_res,
            "re-running ResExtractor changed resistance");
    require(rc.get_corner_net_ground_capacitance_list({0, 0}).at(0) == initial_cap,
            "re-running ResExtractor wiped ground capacitance");
    require(rc.get_merged_coupling_capacitance_map() == initial_coupling,
            "re-running ResExtractor wiped coupling capacitance");
    RCXI.destroyRCX();

    // Resistance-only extraction before SPEFWriter must keep capacitance pools safely initialized.
    InterfaceFixture res_only_fixture;
    res_only_fixture.prepare();
    res_only_fixture.init();
    TopoBuilder::initInst();
    RCXTB.build();
    TopoBuilder::destroyInst();
    EnvBuilder::initInst();
    RCXEB.build();
    EnvBuilder::destroyInst();
    VarProcessor::initInst();
    RCXVP.process();
    VarProcessor::destroyInst();
    ResExtractor::initInst();
    RCXRE.extract();
    ResExtractor::destroyInst();
    SPEFWriter::initInst();
    RCXSW.write();
    SPEFWriter::destroyInst();
    require(std::filesystem::exists(res_only_fixture.directory() / "output/spef_writer/interface_test_TYPICAL_25C.spef"),
            "resistance-only extraction followed by SPEFWriter failed to write SPEF");
    RCXI.destroyRCX();
  }
}

void checkMissingDatabase(bool has_lef, bool has_def, bool retry = false)
{
  InterfaceFixture fixture;
  fixture.prepare(has_lef, has_def);
  bool rejected = false;
  try {
    fixture.init();
  } catch (const std::runtime_error& error) {
    const std::string message = error.what();
    require(message.find("LEF") != std::string::npos && message.find("DEF") != std::string::npos,
            "missing database must identify the required LEF/DEF input");
    rejected = true;
  }
  require(rejected, "interface accepted an uninitialized database");
  require(!std::filesystem::exists(fixture.directory() / "output"), "invalid input created extraction output");
  if (retry) {
    fixture.connectDatabase();
    fixture.init();
    require(RCXDM.getDatabase().get_corner_data_list().size() == 1, "retry after missing database duplicated process corners");
    RCXI.runRCX();
    RCXI.destroyRCX();
  }
}

}  // namespace ircx::test

int main(int argc, char** argv)
{
  using namespace ircx::test;
  try {
    require(setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1) == 0, "cannot enable exception error reporting");
    for (const char* name : {"IRCX_PATTERN_GRID", "IRCX_MULTI_OUTPUT"}) unsetenv(name);
    const std::string scenario = argc > 1 ? argv[1] : "extract";
    if (scenario == "extract") {
      checkExtraction();
    } else if (scenario == "interior_via") {
      checkViaAtInteriorRoutePoint();
      checkViaEnclosureFace();
    } else if (scenario == "pin_via_contact") {
      checkPinToViaContact();
      checkOffsetPinToViaContact();
      checkTopoRebuildAndPinOnlySpan();
    } else if (scenario == "touching_routes") {
      checkTouchingRoutes();
      checkDuplicateContacts();
      checkMergedRouteLoop();
    } else if (scenario == "grid_same_net_jog" || scenario == "grid_flush_jog") {
      checkSameNetJog(scenario == "grid_flush_jog");
    } else if (scenario == "grid_facing_walls") {
      checkFacingWalls();
    } else if (scenario == "grid_partitioned_etch") {
      checkPartitionedCapacitance();
    } else if (scenario == "grid_capacitive_etch" || scenario == "grid_invalid_resistive_etch"
               || scenario == "grid_invalid_capacitive_width" || scenario == "grid_closed_capacitive_gap"
               || scenario == "grid_expanding_resistive_etch" || scenario == "grid_scaled_geometry" || scenario == "grid_invalid_taper") {
      checkGridGeometry(scenario);
    } else if (scenario.starts_with("captab_")) {
      checkPatternGridInput(scenario.substr(7));
    } else if (scenario == "multicut") {
      checkMultiCutVia();
    } else if (scenario == "density_metal") {
      checkDensityMetal();
    } else if (scenario == "missing_database") {
      checkMissingDatabase(false, false);
    } else if (scenario == "missing_lef") {
      checkMissingDatabase(false, true);
    } else if (scenario == "missing_def") {
      checkMissingDatabase(true, false);
    } else if (scenario == "retry_after_missing_database") {
      checkMissingDatabase(false, false, true);
    } else if (scenario == "spef_gzip") {
      checkGzipSpef();
    } else if (scenario == "spef_escaping") {
      checkSpefEscaping();
    } else if (scenario == "spef_writer_sections") {
      checkSpefWriter(false);
    } else if (scenario == "spef_writer_names") {
      checkSpefWriter(true);
    } else {
      throw std::runtime_error("unknown interface test scenario: " + scenario);
    }
    std::cout << "PASS: " << scenario << '\n';
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
