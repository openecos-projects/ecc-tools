// SPDX-License-Identifier: MulanPSL-2.0

#include "RoutedViaFixture.h"

#include <algorithm>
#include <string_view>

#include "DataManager.hpp"
#include "RCXInterface.hpp"
#include "adapters/ircx/RCXInterfaceEccdb.h"

namespace eccdb::test {

TEST_F(RoutedViaFixture, RcxPreservesMulticutSignalVia)
{
  addRoute(false, 1, 1);
  auto& routing = design.routingStorage();
  const auto via_id = routing.findVia("MULTICUT");
  auto source = routing.via(via_id);
  const auto bottom = TechLayerId{tech.findLayer("M1").entity()};
  source.rectangles.front() = {bottom, {-30, -8, -8, 15}};
  source.rectangles.push_back({bottom, {8, -8, 24, 15}});
  routing.updateVia(via_id, std::move(source));
  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  RCXI.wrapDatabase();
  auto& nets = RCXDM.getDatabase().get_layout_data().get_net_list();
  ASSERT_EQ(nets.size(), 1);
  auto& vias = nets.front().get_via_list();
  ASSERT_EQ(vias.size(), 1);
  const auto& cut = vias.front().get_cut_layer_shape().get_shape();
  ASSERT_EQ(vias.front().get_additional_enclosures().size(), 1U);
  const auto& first = vias.front().get_bottom_layer_shape().get_shape();
  const auto& second = vias.front().get_additional_enclosures().front().get_shape();
  EXPECT_EQ(boost::polygon::yh(first), 192);
  EXPECT_EQ(boost::polygon::yl(second), 208);
  EXPECT_EQ(boost::polygon::xl(cut), 95);
  EXPECT_EQ(boost::polygon::xh(cut), 105);
  EXPECT_EQ(boost::polygon::yl(cut), 180);
  EXPECT_EQ(boost::polygon::yh(cut), 220);
  const auto& cuts = vias.front().get_cut_rects();
  ASSERT_EQ(cuts.size(), 2U);
  for (int32_t y : {180, 210}) {
    EXPECT_TRUE(std::ranges::any_of(cuts, [&](const auto& box) {
      return boost::polygon::xl(box) == 95 && boost::polygon::xh(box) == 105
             && boost::polygon::yl(box) == y && boost::polygon::yh(box) == y + 10;
    }));
  }
  EXPECT_FALSE(nets.front().needs_metal_contacts());
}

TEST_F(RoutedViaFixture, RcxMergesSpecialSignalRoutingAndKeepsSpecialOnlyClock)
{
  addRoute(false, 1, 1);
  const auto layer = TechRoutingLayerId{tech.findLayer("M1").entity()};
  for (const auto& net : {DesignNet{.name = "signal", .use = DesignSignalUse::kSignal},
                          DesignNet{.name = "clk", .use = DesignSignalUse::kClock}}) {
    const auto special = design.netlistStorage().createSpecialNet(net);
    static_cast<void>(design.routingStorage().appendNetShape(
        special, DesignNetRectangle{.layer = layer, .rectangle = {0, 0, 100, 20}}));
  }
  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  RCXI.wrapDatabase();
  auto& layout = RCXDM.getDatabase().get_layout_data();
  ASSERT_EQ(layout.get_net_list().size(), 2U);
  for (auto& net : layout.get_net_list()) {
    EXPECT_TRUE(net.has_special_routing());
    EXPECT_TRUE(net.needs_metal_contacts());
    EXPECT_EQ(net.get_patch_list().size(), 1U);
    EXPECT_EQ(net.get_via_list().size(), net.get_net_name() == "signal" ? 1U : 0U);
  }
  EXPECT_TRUE(layout.get_env_ground_shapes().empty());
  EXPECT_TRUE(layout.get_special_net().get_patch_list().empty());
}

TEST_F(RoutedViaFixture, RcxUsesRegularSupplyClassificationForSpecialOnlyPort)
{
  addRoute(false, 1, 1);
  auto& netlist = design.netlistStorage();
  static_cast<void>(netlist.createNet({.name = "rail", .use = DesignSignalUse::kPower}));
  const auto special = netlist.createSpecialNet({.name = "rail"});
  netlist.connect(netlist.createBlockTerm({.name = "PAD", .direction = DesignBlockTermDirection::kInput}), special);
  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  RCXI.wrapDatabase();
  EXPECT_TRUE(RCXDM.getDatabase().get_spef_name_data().get_port_name_list().empty());
  EXPECT_EQ(RCXDM.getDatabase().get_layout_data().get_net_list().size(), 1U);
}

TEST_F(RoutedViaFixture, RcxOrdersRegularEndpointsWithoutChangingWireGeometry)
{
  addRoute(false, 1, 1);
  const auto layer = TechRoutingLayerId{tech.findLayer("M1").entity()};
  RoutingService routing(context);
  auto& netlist = design.netlistStorage();
  const auto wire = routing.createWire({.net = netlist.findRegularNet("signal")});
  const auto horizontal = routing.createShape(wire, {.wire = wire, .layer = layer, .geometry = DesignRouteSegment{
      .begin = {.position = {300, 200}, .flags = DesignWirePointFlag::kHasExtension, .extension = 7},
      .end = {.position = {100, 200}, .flags = DesignWirePointFlag::kHasExtension, .extension = 3}}});
  static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = layer, .geometry = DesignRouteSegment{
      .begin = {.position = {100, 200}}, .end = {.position = {100, 50}}}}));
  const auto special = routing.createWire({.net = netlist.createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower})});
  static_cast<void>(routing.createShape(special, {.wire = special, .layer = layer, .flags = DesignWirePathFlag::kHasWidth,
      .geometry = DesignRouteSegment{.begin = {.position = {300, 500}}, .end = {.position = {100, 500}}}},
      DesignRouteShapeAttributes{.width = 40}));

  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  RCXI.wrapDatabase();
  auto& layout = RCXDM.getDatabase().get_layout_data();
  ASSERT_EQ(layout.get_net_list().size(), 1U);
  auto& segments = layout.get_net_list().front().get_segment_list();
  ASSERT_EQ(segments.size(), 2U);
  EXPECT_EQ(segments.front().get_start_point(), GTLPointInt(100, 200));
  EXPECT_EQ(segments.front().get_end_point(), GTLPointInt(300, 200));
  EXPECT_EQ(boost::polygon::xl(segments.front().get_shape()), 97);
  EXPECT_EQ(boost::polygon::xh(segments.front().get_shape()), 307);
  EXPECT_EQ(segments.back().get_start_point(), GTLPointInt(100, 50));
  EXPECT_EQ(segments.back().get_end_point(), GTLPointInt(100, 200));
  auto& supply = layout.get_special_net().get_segment_list();
  ASSERT_EQ(supply.size(), 1U);
  EXPECT_EQ(supply.front().get_start_point(), GTLPointInt(300, 500));
  EXPECT_EQ(supply.front().get_end_point(), GTLPointInt(100, 500));
  const auto stored = std::get<DesignRouteSegment>(design.routingStorage().shape(horizontal).geometry);
  EXPECT_EQ(stored.begin.position, (Point{300, 200}));
  EXPECT_EQ(stored.end.position, (Point{100, 200}));
}

TEST_F(RoutedViaFixture, RcxRejectsDiagonalSpecialRouteInsteadOfFillingItsBoundingBox)
{
  addRoute(true, 1, 1);
  const auto supply = design.netlistStorage().findSpecialNet("VDD");
  const auto bottom = TechRoutingLayerId{tech.findLayer("M1").entity()};
  RoutingService routing(context);
  const auto wire = routing.createWire({.net = supply});
  static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = bottom, .flags = DesignWirePathFlag::kHasWidth,
      .geometry = DesignRouteSegment{.begin = {.position = {0, 0}}, .end = {.position = {100, 100}}}},
      DesignRouteShapeAttributes{.width = 40}));
  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  EXPECT_THROW(RCXI.wrapDatabase(), std::invalid_argument);
}

TEST_F(RoutedViaFixture, RcxMarksNonDefaultRoutingForMetalContactDetection)
{
  addRoute(false, 1, 1);
  const auto layer = TechLayerId{tech.findLayer("M1").entity()};
  const auto rule = design.routingStorage().createNonDefaultRule(
      DesignNonDefaultRule{.name = "RULE", .layer_rules = {{.layer = layer, .width = 80}}});
  auto& netlist = design.netlistStorage();
  const auto id = netlist.findRegularNet("signal");
  auto value = netlist.net(id);
  value.design_non_default_rule = rule;
  value.flags |= DesignNetFlag::kHasNonDefaultRule;
  netlist.updateNet(id, std::move(value));
  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  RCXI.wrapDatabase();
  auto& nets = RCXDM.getDatabase().get_layout_data().get_net_list();
  ASSERT_EQ(nets.size(), 1U);
  EXPECT_TRUE(nets.front().needs_metal_contacts());
  EXPECT_FALSE(nets.front().has_special_routing());
}

TEST_F(RoutedViaFixture, RcxDoesNotGroundSignalPinsConnectedBySpecialNetWildcard)
{
  addRoute(false, 1, 1);
  auto& netlist = design.netlistStorage();
  const auto layer = TechLayerId{tech.findLayer("M1").entity()};
  const auto master = library.cellMasterStorage().createCellMaster({.name = "CELL", .width = 100, .height = 80});
  const auto add_pin = [&](const char* name, int x) {
    const auto term = library.masterTermStorage().createMasterTerm(
        master, {.name = name, .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kSignal});
    static_cast<void>(library.masterPortStorage().createMasterPort(term,
        {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{x, 2, x + 10, 6}}}}}}));
  };
  add_pin("A", 1);
  add_pin("B", 21);
  add_pin("C", 41);
  const auto instance = netlist.createInstance({.name = "load", .master = master, .origin = {2000, 3000},
      .orientation = DesignOrientation::kN, .placement_status = DesignPlacementStatus::kPlaced});
  const auto signal = netlist.findRegularNet("signal");
  const auto special = netlist.createSpecialNet({.name = "signal", .use = DesignSignalUse::kSignal});
  const auto power = netlist.createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower});
  netlist.addSpecialNetWildcard(special, "A");
  netlist.addSpecialNetWildcard(power, "B");
  netlist.connect(netlist.findInstanceTerm(instance, "B"), signal);
  const auto explicit_pin = netlist.findInstanceTerm(instance, "C");
  netlist.connect(explicit_pin, signal);
  netlist.connect(explicit_pin, power);

  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  RCXI.wrapDatabase();
  auto& layout = RCXDM.getDatabase().get_layout_data();
  const auto has_pin = [](const auto& shapes, int x) {
    return std::ranges::any_of(shapes, [&](const auto& shape) {
      const auto& box = shape.get_shape();
      return boost::polygon::xl(box) == x && boost::polygon::yl(box) == 3002;
    });
  };
  for (const int x : {2001, 2021, 2041}) {
    EXPECT_TRUE(has_pin(layout.get_density_metal_shapes(), x));
  }
  EXPECT_FALSE(has_pin(layout.get_env_ground_shapes(), 2001));
  EXPECT_FALSE(has_pin(layout.get_env_ground_shapes(), 2021));
  EXPECT_TRUE(has_pin(layout.get_env_ground_shapes(), 2041));
}

TEST_F(RoutedViaFixture, RcxProjectsSharedMasterPortsAtIndependentInstanceOrientations)
{
  addRoute(false, 1, 1);
  const auto m1 = TechLayerId{tech.findLayer("M1").entity()};
  const auto m2 = TechLayerId{tech.findLayer("M2").entity()};
  const auto master = library.cellMasterStorage().createCellMaster({.name = "SHARED", .width = 100, .height = 80});
  const auto term = library.masterTermStorage().createMasterTerm(
      master, {.name = "A", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kSignal});
  const std::vector<Point> points{{20, 20}, {40, 20}, {40, 30}, {30, 30}, {30, 60}, {20, 60}};
  const auto port = library.masterPortStorage().createMasterPort(term,
      {.layer_clauses = {{.layer = m1, .geometry = {.rects = {{1, 2, 11, 6}}}}, {.layer = m2, .geometry = {.polygons = {Polygon{points}}}}}});
  auto& netlist = design.netlistStorage();
  const auto net = netlist.findRegularNet("signal");
  const auto north = netlist.createInstance({.name = "north", .master = master, .origin = {2000, 3000},
      .orientation = DesignOrientation::kN, .placement_status = DesignPlacementStatus::kPlaced});
  const auto west = netlist.createInstance({.name = "west", .master = master, .origin = {4000, 5000},
      .orientation = DesignOrientation::kW, .placement_status = DesignPlacementStatus::kPlaced});
  netlist.connect(netlist.findInstanceTerm(north, term), net);
  netlist.connect(netlist.findInstanceTerm(west, term), net);
  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  RCXI.wrapDatabase();
  auto& nets = RCXDM.getDatabase().get_layout_data().get_net_list();
  ASSERT_EQ(nets.size(), 1U);
  auto& pins = nets.front().get_pin_list();
  ASSERT_EQ(pins.size(), 2U);
  const auto m1_index = RCXDM.getDatabase().get_layer_table().get_design_name_to_idx_map().at("M1");
  const auto expect = [&](std::string_view name, Rect rectangle) {
    auto pin = std::find_if(pins.begin(), pins.end(), [&](auto& candidate) { return candidate.get_pin_name() == name; });
    ASSERT_NE(pin, pins.end());
    const auto& shapes = pin->get_layer_shape_list();
    EXPECT_EQ(shapes.size(), 3U);
    EXPECT_TRUE(std::ranges::any_of(shapes, [&](const auto& shape) {
      const auto& box = shape.get_shape();
      return shape.get_layer_idx() == m1_index && boost::polygon::xl(box) == rectangle.ll_x
             && boost::polygon::yl(box) == rectangle.ll_y && boost::polygon::xh(box) == rectangle.ur_x
             && boost::polygon::yh(box) == rectangle.ur_y;
    }));
  };
  expect("north:A", {2001, 3002, 2011, 3006});
  expect("west:A", {4074, 5001, 4078, 5011});
  const auto& source = library.masterPortStorage().masterPort(port);
  EXPECT_EQ(source.layer_clauses.front().geometry.rects, (std::vector<Rect>{{1, 2, 11, 6}}));
  EXPECT_EQ(source.layer_clauses[1].geometry.polygons.front().points, points);
}

TEST_F(RoutedViaFixture, RcxCombinesOwnerPolygonAndViaDensityWithCompactWire)
{
  addRoute(true, 2, 3);
  const auto supply = addSpecialNetSourceGeometry();
  const auto polygon_points = std::get<DesignNetPolygon>(design.routingStorage().netShapes(supply)[1].shape).points;
  ircx::DataManager::initInst();
  struct Cleanup
  {
    ~Cleanup() { RCXI.abortRCX(); }
  } cleanup;
  adapters::bindRcxSource(RCXI, &context);
  RCXI.wrapDatabase();
  const auto& density = RCXDM.getDatabase().get_layout_data().get_density_metal_shapes();
  const auto& layer_indices = RCXDM.getDatabase().get_layer_table().get_design_name_to_idx_map();
  const auto m1_index = layer_indices.at("M1");
  const auto m2_index = layer_indices.at("M2");
  auto& layout = RCXDM.getDatabase().get_layout_data();
  EXPECT_TRUE(layout.get_net_list().empty());
  EXPECT_EQ(layout.get_special_net().get_patch_list().size(), 3U);
  EXPECT_EQ(layout.get_special_net().get_via_list().size(), 8U);
  EXPECT_EQ(std::ranges::count_if(layout.get_env_ground_shapes(), [&](const auto& shape) {
    return shape.get_layer_idx() == layer_indices.at("V1");
  }), 16);
  const auto has = [&](int32_t layer_index, Rect expected) {
    return std::ranges::any_of(density, [&](const auto& shape) {
      const auto& box = shape.get_shape();
      return shape.get_layer_idx() == layer_index && boost::polygon::xl(box) == expected.ll_x
             && boost::polygon::yl(box) == expected.ll_y && boost::polygon::xh(box) == expected.ur_x
             && boost::polygon::yh(box) == expected.ur_y;
    });
  };
  EXPECT_TRUE(has(m1_index, {0, 0, 100, 20}));
  EXPECT_TRUE(has(m1_index, {85, 170, 108, 224}));
  EXPECT_TRUE(has(m1_index, {985, 1970, 1008, 2024}));
  EXPECT_TRUE(has(m1_index, {1285, 2370, 1308, 2424}));
  int64_t polygon_area = 0;
  bool fills_notch = false;
  for (const auto& shape : density) {
    const auto& box = shape.get_shape();
    if (shape.get_layer_idx() != m2_index || boost::polygon::xl(box) < 2000 || boost::polygon::xh(box) > 2040) continue;
    polygon_area += int64_t{boost::polygon::xh(box) - boost::polygon::xl(box)}
                    * (boost::polygon::yh(box) - boost::polygon::yl(box));
    fills_notch |= boost::polygon::xl(box) < 2030 && boost::polygon::xh(box) > 2030
                   && boost::polygon::yl(box) < 40 && boost::polygon::yh(box) > 40;
  }
  EXPECT_EQ(polygon_area, 1600);
  EXPECT_FALSE(fills_notch);
  EXPECT_EQ(std::get<DesignNetPolygon>(design.routingStorage().netShapes(supply)[1].shape).points, polygon_points);
}

}  // namespace eccdb::test
