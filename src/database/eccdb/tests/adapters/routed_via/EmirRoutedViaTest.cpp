// SPDX-License-Identifier: MulanPSL-2.0

#include "RoutedViaFixture.h"

#include <algorithm>
#include <limits>
#include <string_view>

#include "adapters/iemir/EMIRInterfaceEccdb.h"

namespace eccdb::test {

namespace {

const iemir::PhysicalNet& netNamed(const iemir::Design& design, const std::string& name)
{
  const auto* net = design.findNet(name);
  if (!net) throw std::runtime_error("Missing projected supply net " + name);
  return *net;
}

Rect wireBounds(const iemir::WireSegment& segment)
{
  const auto width = segment.width;
  if (segment.start.y == segment.end.y) {
    const auto low_y = segment.start.y - width / 2;
    return {std::min(segment.start.x, segment.end.x), low_y,
            std::max(segment.start.x, segment.end.x), low_y + width};
  }
  const auto low_x = segment.start.x - width / 2;
  return {low_x, std::min(segment.start.y, segment.end.y), low_x + width,
          std::max(segment.start.y, segment.end.y)};
}

class EmirGeometryTest : public RoutedViaFixture
{
 protected:
  void SetUp() override
  {
    addRoute(true, 1, 1);
  }

  TechViaMasterId createPolygonVia()
  {
    return tech.viaMasterStorage().createFixedViaMaster({.name = "POLYGON_TECH", .resistance = 2.5},
        {.bottom_layer = TechRoutingLayerId{tech.findLayer("M1").entity()},
         .bottom_geometry = {.polygons = {Polygon{{{-30, -10}, {30, -10}, {30, 10}, {-30, 10}}}}},
         .cut_layer = TechCutLayerId{tech.findLayer("V1").entity()},
         .cut_geometry = {.polygons = {Polygon{cut_points}}},
         .top_layer = TechRoutingLayerId{tech.findLayer("M2").entity()},
         .top_geometry = {.polygons = {Polygon{{{-20, 0}, {0, -12}, {20, 0}, {0, 12}}}}}});
  }

  void expectPin(const iemir::PhysicalNet& net, std::string_view name, TechLayerId layer, Rect bounds)
  {
    auto& pins = net.pin_shapes;
    const auto found = std::ranges::find_if(pins, [&](auto& pin) {
      return pin.pin_name == name && pin.layer_id == static_cast<int32_t>(layer.packed())
             && pin.box.low_x == bounds.ll_x && pin.box.low_y == bounds.ll_y
             && pin.box.high_x == bounds.ur_x && pin.box.high_y == bounds.ur_y;
    });
    ASSERT_NE(found, pins.end()) << name;
    EXPECT_EQ(found->center.x, (int64_t{bounds.ll_x} + bounds.ur_x) / 2);
    EXPECT_EQ(found->center.y, (int64_t{bounds.ll_y} + bounds.ur_y) / 2);
  }

  const std::vector<Point> cut_points{{0, 0}, {8, 0}, {8, 4}, {4, 4}, {4, 8}, {0, 8}};
};

}  // namespace

TEST_F(RoutedViaFixture, EmirExpandsRotatedPowerViaArray)
{
  addRoute(true, 2, 3);
  const auto projected = adapters::extractEmirDesign(context);
  auto& vias = netNamed(projected, "VDD").vias;
  ASSERT_EQ(vias.size(), 6);
  for (size_t i = 0; i < vias.size(); ++i) {
    auto& via = vias[i];
    const auto x = 100 + 300 * static_cast<int>(i % 3);
    const auto y = 200 + 400 * static_cast<int>(i / 3);
    EXPECT_EQ(via.location.x, x);
    EXPECT_EQ(via.location.y, y);
    EXPECT_TRUE(via.has_explicit_landing_geometry);
    EXPECT_EQ(via.bottom_boxes, (std::vector<iemir::Rect>{{-15, -30, 8, 24}}));
    EXPECT_EQ(via.top_boxes, (std::vector<iemir::Rect>{{-15, -25, 8, 24}}));
    EXPECT_EQ(via.cut_count, 2);
    EXPECT_EQ(via.cut_box.high_x - via.cut_box.low_x, 10);
    EXPECT_EQ(via.cut_box.high_y - via.cut_box.low_y, 40);
  }
}

TEST_F(RoutedViaFixture, EmirCombinesWireAndOwnerGeometryWithoutMixingNetSerials)
{
  addRoute(true, 2, 3);
  const auto supply = addSpecialNetSourceGeometry();
  const auto ground = design.netlistStorage().createSpecialNet({.name = "VSS", .use = DesignSignalUse::kGround});
  const auto m1 = TechRoutingLayerId{tech.findLayer("M1").entity()};
  const auto ground_id = design.routingStorage().appendNetShape(
      ground, DesignNetRectangle{.layer = m1, .rectangle = {3000, 0, 3100, 20}});
  EXPECT_EQ(ground_id, design.routingStorage().netShapes(supply).front().id);
  const auto polygon_points = std::get<DesignNetPolygon>(design.routingStorage().netShapes(supply)[1].shape).points;
  const auto projected = adapters::extractEmirDesign(context);
  ASSERT_EQ(projected.nets.size(), 2U);
  auto& power = netNamed(projected, "VDD");
  ASSERT_EQ(power.wires.size(), 3U);
  auto& rectangle = power.wires.front();
  EXPECT_EQ(rectangle.layer_name, "M1");
  EXPECT_EQ(rectangle.start.x, 0);
  EXPECT_EQ(rectangle.start.y, 10);
  EXPECT_EQ(rectangle.end.x, 100);
  EXPECT_EQ(rectangle.end.y, 10);
  EXPECT_EQ(rectangle.width, 20);
  int64_t polygon_area = 0;
  for (auto& segment : power.wires) {
    if (segment.layer_name != "M2") continue;
    const auto bounds = wireBounds(segment);
    polygon_area += bounds.area();
    EXPECT_FALSE(bounds.contains(Point{2030, 40}, false));
  }
  EXPECT_EQ(polygon_area, 1600);
  auto& vias = power.vias;
  ASSERT_EQ(vias.size(), 8U);
  EXPECT_EQ(vias[6].location.x, 1000);
  EXPECT_EQ(vias[6].location.y, 2000);
  EXPECT_EQ(vias[7].location.x, 1300);
  EXPECT_EQ(vias[7].location.y, 2400);
  for (auto& via : vias) {
    EXPECT_EQ(via.cut_count, 2);
    EXPECT_EQ(via.cut_box.high_x - via.cut_box.low_x, 10);
    EXPECT_EQ(via.cut_box.high_y - via.cut_box.low_y, 40);
  }
  auto& ground_wires = netNamed(projected, "VSS").wires;
  ASSERT_EQ(ground_wires.size(), 1U);
  EXPECT_EQ(ground_wires.front().start.x, 3000);
  EXPECT_TRUE(netNamed(projected, "VSS").vias.empty());
  EXPECT_EQ(std::get<DesignNetPolygon>(design.routingStorage().netShapes(supply)[1].shape).points, polygon_points);
  const auto& source = std::get<DesignNetRectangle>(design.routingStorage().netShapes(supply).front().shape);
  EXPECT_EQ(source.route_status, DesignWireStatus::kFixed);
  EXPECT_EQ(source.mask, 1U);
}

TEST_F(EmirGeometryTest, KeepsConcaveCoverageForBothPolygonWindingsAndClosure)
{
  auto& routing = design.routingStorage();
  const auto layer = TechRoutingLayerId{tech.findLayer("M1").entity()};
  const std::vector<Point> points{{0, 0}, {40, 0}, {40, 20}, {20, 20}, {20, 60}, {0, 60}};
  std::vector<std::pair<DesignNetId, std::vector<Point>>> sources;
  for (int index = 0; index < 4; ++index) {
    auto ordered = points;
    if ((index & 1) != 0) std::ranges::reverse(ordered);
    if ((index & 2) != 0) ordered.push_back(ordered.front());
    const auto net = design.netlistStorage().createSpecialNet(
        {.name = "polygon" + std::to_string(index), .use = DesignSignalUse::kPower});
    static_cast<void>(routing.appendNetShape(net, DesignNetPolygon{.layer = layer, .points = ordered}));
    sources.emplace_back(net, ordered);
  }
  const auto epoch = routing.geometryEpoch();
  const auto projected = adapters::extractEmirDesign(context);
  for (const auto& [net, ordered] : sources) {
    const auto& name = design.netlistStorage().net(net).name;
    ASSERT_NE(projected.findNet(name), nullptr) << name;
    auto& segments = netNamed(projected, name).wires;
    ASSERT_EQ(segments.size(), 2U);
    int64_t area = 0;
    for (auto& segment : segments) {
      EXPECT_EQ(segment.layer_name, "M1");
      const auto bounds = wireBounds(segment);
      area += bounds.area();
      EXPECT_FALSE(bounds.contains(Point{30, 40}, false));
    }
    EXPECT_EQ(area, 1600);
    EXPECT_EQ(std::get<DesignNetPolygon>(routing.netShapes(net).front().shape).points, ordered);
  }
  EXPECT_EQ(routing.geometryEpoch(), epoch);
}

TEST_F(EmirGeometryTest, RejectsNonManhattanSpecialNetPolygonWithoutChangingSource)
{
  const auto net = design.netlistStorage().findSpecialNet("VDD");
  const std::vector<Point> points{{0, 10}, {10, 0}, {20, 10}, {10, 20}};
  auto& routing = design.routingStorage();
  static_cast<void>(routing.appendNetShape(net,
      DesignNetPolygon{.layer = TechRoutingLayerId{tech.findLayer("M1").entity()}, .points = points}));
  const auto epoch = routing.geometryEpoch();
  EXPECT_THROW(static_cast<void>(adapters::extractEmirDesign(context)), std::invalid_argument);
  EXPECT_EQ(std::get<DesignNetPolygon>(routing.netShapes(net).front().shape).points, points);
  EXPECT_EQ(routing.geometryEpoch(), epoch);
}

TEST_F(EmirGeometryTest, RejectsPolygonWhoseSegmentWidthExceedsInt32)
{
  const auto net = design.netlistStorage().findSpecialNet("VDD");
  constexpr auto low = std::numeric_limits<int32_t>::min();
  constexpr auto high = std::numeric_limits<int32_t>::max();
  static_cast<void>(design.routingStorage().appendNetShape(net,
      DesignNetPolygon{.layer = TechRoutingLayerId{tech.findLayer("M1").entity()},
                       .points = {{low, low}, {high, low}, {high, high}, {low, high}}}));
  EXPECT_THROW(static_cast<void>(adapters::extractEmirDesign(context)), std::overflow_error);
}

TEST_F(EmirGeometryTest, CountsOriginalPolygonCutsOnceWithExactAreaAndOrientedBounds)
{
  const auto tech_via = createPolygonVia();
  const auto bottom = TechLayerId{tech.findLayer("M1").entity()};
  const auto cut = TechLayerId{tech.findLayer("V1").entity()};
  const auto top = TechLayerId{tech.findLayer("M2").entity()};
  auto reversed_cut = cut_points;
  std::ranges::reverse(reversed_cut);
  reversed_cut.push_back(reversed_cut.front());
  const auto design_via = RoutingService(context).createVia({.name = "POLYGON_DESIGN", .polygons = {
      {bottom, {{-30, -10}, {30, -10}, {30, 10}, {-30, 10}}}, {cut, reversed_cut},
      {top, {{-20, 0}, {0, -12}, {20, 0}, {0, 12}}}}});
  const auto net = design.netlistStorage().findSpecialNet("VDD");
  static_cast<void>(design.routingStorage().appendNetShape(net, DesignNetVia{
      .tech_via = tech_via, .origins = {{1000, 2000}}, .orientation = DesignOrientation::kW}));
  static_cast<void>(design.routingStorage().appendNetShape(net, DesignNetVia{
      .design_via = design_via, .origins = {{2000, 3000}}, .orientation = DesignOrientation::kS}));
  const auto projected = adapters::extractEmirDesign(context);
  auto& vias = netNamed(projected, "VDD").vias;
  ASSERT_EQ(vias.size(), 3U);
  for (auto& via : vias) {
    if (via.name == "MULTICUT") continue;
    EXPECT_EQ(via.bottom_layer_name, "M1");
    EXPECT_EQ(via.top_layer_name, "M2");
    EXPECT_EQ(via.cut_layer_name, "V1");
    EXPECT_EQ(via.cut_count, 1);
    EXPECT_DOUBLE_EQ(via.cut_area_um2, 48.0 / 1000000.0);
    EXPECT_EQ(via.cut_box.low_x, -8);
    EXPECT_EQ(via.cut_box.high_x, 0);
    if (via.name == "POLYGON_TECH") {
      EXPECT_EQ(via.cut_box.low_y, 0);
      EXPECT_EQ(via.cut_box.high_y, 8);
    } else {
      EXPECT_EQ(via.cut_box.low_y, -8);
      EXPECT_EQ(via.cut_box.high_y, 0);
    }
  }
  EXPECT_EQ(tech.viaMasterStorage().geometry(tech_via).cut_geometry.polygons.front().points, cut_points);
  EXPECT_EQ(design.routingStorage().via(design_via).polygons[1].points, reversed_cut);
}

TEST_F(EmirGeometryTest, PreservesPolygonOnlyPinClausesAcrossPlacedOrientations)
{
  const auto bottom = TechLayerId{tech.findLayer("M1").entity()};
  const auto top = TechLayerId{tech.findLayer("M2").entity()};
  const auto master = library.cellMasterStorage().createCellMaster({.name = "PG_CELL", .width = 100, .height = 80});
  const auto term = library.masterTermStorage().createMasterTerm(master, {.name = "VDD", .use = LibraryMasterTermUse::kPower});
  const std::vector<Point> points{{1, 2}, {21, 2}, {21, 6}, {11, 6}, {11, 16}, {1, 16}};
  const auto port = library.masterPortStorage().createMasterPort(term, {.layer_clauses = {
      {.layer = bottom, .geometry = {.polygons = {Polygon{points}}}}, {.layer = bottom, .geometry = {.rects = {{30, 20, 40, 30}, {60, 20, 70, 30}}}},
      {.layer = top, .geometry = {.polygons = {Polygon{{{50, 10}, {60, 20}, {50, 30}, {40, 20}}}}}}}});
  auto& netlist = design.netlistStorage();
  const auto net = netlist.findSpecialNet("VDD");
  const auto north = netlist.createInstance({.name = "north", .master = master, .origin = {2000, 3000},
      .orientation = DesignOrientation::kN, .placement_status = DesignPlacementStatus::kPlaced});
  const auto west = netlist.createInstance({.name = "west", .master = master, .origin = {4000, 5000},
      .orientation = DesignOrientation::kW, .placement_status = DesignPlacementStatus::kPlaced});
  netlist.connect(netlist.findInstanceTerm(north, term), net);
  netlist.connect(netlist.findInstanceTerm(west, term), net);
  const auto projected = adapters::extractEmirDesign(context);
  auto& power = netNamed(projected, "VDD");
  ASSERT_EQ(power.pin_shapes.size(), 10U);
  EXPECT_EQ(projected.instance_name_to_id.at("north"), north.packed());
  EXPECT_EQ(projected.instance_id_to_name.at(west.packed()), "west");
  EXPECT_TRUE(power.pin_has_geometry.at({north.packed(), "VDD"}));
  EXPECT_TRUE(power.pin_has_geometry.at({west.packed(), "VDD"}));
  expectPin(power, "VDD", bottom, {2060, 3020, 2070, 3030});
  for (const auto& shape : power.pin_shapes) {
    if (shape.layer_id != static_cast<int32_t>(bottom.packed()) || shape.instance_id != north.packed()) continue;
    const auto contains = [&](int x, int y) {
      return shape.box.low_x <= x && x <= shape.box.high_x && shape.box.low_y <= y && y <= shape.box.high_y;
    };
    EXPECT_FALSE(contains(2050, 3025));  // Gap between rectangles in the same layer clause.
    EXPECT_FALSE(contains(2018, 3014));  // Concave corner of the L-shaped pin.
  }
  expectPin(power, "VDD", bottom, {2030, 3020, 2040, 3030});
  expectPin(power, "VDD", top, {2040, 3010, 2060, 3030});
  expectPin(power, "VDD", bottom, {4050, 5060, 4060, 5070});
  expectPin(power, "VDD", bottom, {4050, 5030, 4060, 5040});
  expectPin(power, "VDD", top, {4050, 5040, 4070, 5060});
  EXPECT_EQ(library.masterPortStorage().masterPort(port).layer_clauses.front().geometry.polygons.front().points, points);
}

TEST_F(EmirGeometryTest, PreservesGeneratedCutArrayForTechnologyResistanceLookup)
{
  const auto bottom = TechRoutingLayerId{tech.findLayer("M1").entity()};
  const auto cut = TechCutLayerId{tech.findLayer("V1").entity()};
  const auto top = TechRoutingLayerId{tech.findLayer("M2").entity()};
  const auto rule = tech.viaRuleGenerateStorage().createViaRuleGenerate(
      {.name = "GENERATED_RULE"}, {.layer = bottom},
      {.layer = cut, .flags = TechViaRuleGenerateCutLayerFlag::kHasRect | TechViaRuleGenerateCutLayerFlag::kHasSpacing,
       .cut_rect = {-2, -2, 2, 2}, .spacing_x = 8, .spacing_y = 8}, {.layer = top});
  const auto generated = RoutingService(context).createVia({.name = "GENERATED_RESISTANCE", .flags = DesignViaFlag::kGenerated,
      .generated = {.via_rule = rule, .bottom_layer = bottom, .cut_layer = cut, .top_layer = top,
                    .flags = DesignGeneratedViaFlag::kHasRowCol, .cut_size_x = 4, .cut_size_y = 4,
                    .cut_spacing_x = 4, .cut_spacing_y = 4, .row_count = 1, .column_count = 2}});
  const auto net = design.netlistStorage().findSpecialNet("VDD");
  static_cast<void>(design.routingStorage().appendNetShape(net, DesignNetVia{
      .design_via = generated, .origins = {{1000, 2000}}}));
  const auto projected = adapters::extractEmirDesign(context);
  auto& vias = netNamed(projected, "VDD").vias;
  const auto found = std::ranges::find_if(vias, [](auto& via) { return via.name == "GENERATED_RESISTANCE"; });
  ASSERT_NE(found, vias.end());
  EXPECT_EQ(found->cut_count, 2);
  EXPECT_DOUBLE_EQ(found->cut_area_um2, 32.0 / 1000000.0);
}

TEST_F(EmirGeometryTest, ProjectsPolygonViaPinsWithoutTreatingTopDefPinsAsSources)
{
  const auto tech_via = createPolygonVia();
  const auto bottom = TechLayerId{tech.findLayer("M1").entity()};
  const auto cut = TechLayerId{tech.findLayer("V1").entity()};
  const auto top = TechLayerId{tech.findLayer("M2").entity()};
  const auto design_via = RoutingService(context).createVia({.name = "PIN_DESIGN", .polygons = {
      {bottom, {{-30, -10}, {30, -10}, {30, 10}, {-30, 10}}}, {cut, cut_points},
      {top, {{-20, 0}, {0, -12}, {20, 0}, {0, 12}}}}});
  const auto master = library.cellMasterStorage().createCellMaster({.name = "VIA_CELL", .width = 100, .height = 80});
  const auto term = library.masterTermStorage().createMasterTerm(master, {.name = "VDD", .use = LibraryMasterTermUse::kPower});
  static_cast<void>(library.masterPortStorage().createMasterPort(term, {.vias = {{tech_via, {10, 20}}}}));
  auto& netlist = design.netlistStorage();
  const auto net = netlist.findSpecialNet("VDD");
  const auto instance = netlist.createInstance({.name = "via_only", .master = master, .origin = {1000, 2000},
      .orientation = DesignOrientation::kW, .placement_status = DesignPlacementStatus::kPlaced});
  netlist.connect(netlist.findInstanceTerm(instance, term), net);
  const std::vector<Point> io_points{{0, 0}, {20, 0}, {20, 10}, {10, 10}, {10, 20}, {0, 20}};
  const auto io = netlist.createBlockTerm({.name = "PAD", .use = DesignSignalUse::kPower},
      {{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
        .placement_status = DesignPlacementStatus::kPlaced, .origin = {3000, 4000}, .orientation = DesignOrientation::kS,
        .polygons = {{bottom, io_points}}, .vias = {{.design_via = design_via, .origin = {40, 50}}}}});
  netlist.connect(io, net);
  const auto projected = adapters::extractEmirDesign(context);
  auto& power = netNamed(projected, "VDD");
  ASSERT_EQ(power.pin_shapes.size(), 2U);
  expectPin(power, "VDD", bottom, {1050, 1980, 1070, 2040});
  expectPin(power, "VDD", top, {1048, 1990, 1072, 2030});
  EXPECT_TRUE((power.pin_has_geometry.at({instance.packed(), "VDD"})));
  EXPECT_EQ(netlist.blockPin(netlist.blockPins(io).front()).polygons.front().points, io_points);
  EXPECT_EQ(tech.viaMasterStorage().geometry(tech_via).cut_geometry.polygons.front().points, cut_points);
}

}  // namespace eccdb::test
