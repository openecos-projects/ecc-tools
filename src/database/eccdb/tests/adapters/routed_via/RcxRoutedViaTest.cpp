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
  EXPECT_EQ(boost::polygon::xl(cut), 95);
  EXPECT_EQ(boost::polygon::xh(cut), 105);
  EXPECT_EQ(boost::polygon::yl(cut), 180);
  EXPECT_EQ(boost::polygon::yh(cut), 220);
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
