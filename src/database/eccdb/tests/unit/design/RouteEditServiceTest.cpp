// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "service/routing/RouteContacts.h"
#include "service/routing/RouteEditDetail.h"
#include "service/routing/RouteEditService.h"
#include "service/routing/RoutingService.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

using Kind = RouteEditKind;
using Op = RouteEditOperation;
using Status = DesignWireStatus;
using Use = DesignSignalUse;

constexpr auto kShort = "Route would short another net or touch a blockage or unconnected pin";
constexpr auto kOpen = "Route would disconnect wires, vias or pins on the same net";
constexpr auto kCollision = "ops[0]: Generated via name collision";

Op wire(std::string net = "signal", Point begin = {100, 100}, Point end = {200, 100}, std::string layer = "M1")
{
  return {.kind = Kind::kAddWire, .net = std::move(net), .layer = std::move(layer), .points = {begin, end}};
}

Op via(std::string from = "M1", std::string to = "M2", uint32_t rows = 1, uint32_t cols = 1)
{
  return {.kind = Kind::kAddVia, .net = "signal", .at = Point{400, 400}, .from_layer = std::move(from),
          .to_layer = std::move(to), .rows = rows, .cols = cols};
}

TechViaMasterShapeInput singleCut(TechRoutingLayerId bottom, TechCutLayerId cut, TechRoutingLayerId top)
{
  return {.bottom_layer = bottom, .bottom_geometry = {.rects = {{-5, -5, 5, 5}}},
          .cut_layer = cut, .cut_geometry = {.rects = {{-2, -2, 2, 2}}},
          .top_layer = top, .top_geometry = {.rects = {{-6, -6, 6, 6}}}};
}

// apply() can leave partial edits on error. Each rejection case gets its own worker.
struct RouteWorker
{
  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  DatabaseContext context{tech, library, design};
  RouteEditService edit{context};
  DesignRoutingStorage& routing = design.routingStorage();
  DesignNetlistStorage& nets = design.netlistStorage();
  TechRoutingLayerId m1 = tech.createRoutingLayer({.name = "M1"}, {.direction = TechRoutingDirection::kHorizontal,
                                                                 .width = 10, .min_width = 8, .max_width = 20});
  TechCutLayerId cut1 = tech.createCutLayer({.name = "V1"});
  TechRoutingLayerId m2 = tech.createRoutingLayer({.name = "M2"}, {.direction = TechRoutingDirection::kVertical, .width = 12});
  TechCutLayerId cut2 = tech.createCutLayer({.name = "V2"});
  TechRoutingLayerId m3 = tech.createRoutingLayer({.name = "M3"}, {.direction = TechRoutingDirection::kHorizontal, .width = 14});
  TechViaMasterId via12 = tech.viaMasterStorage().createFixedViaMaster(
      {.name = "VIA12", .flags = TechViaMasterFlag::kDefault}, singleCut(m1, cut1, m2));
  TechViaMasterId via23 = tech.viaMasterStorage().createFixedViaMaster({.name = "VIA23"}, singleCut(m2, cut2, m3));
  DesignNetId signal = nets.createNet({.name = "signal", .use = Use::kSignal});

  RouteWorker()
  {
    design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 0}, {1000, 1000}, {0, 1000}}});
  }

  TechViaRuleGenerateId addRule(std::string name, TechRoutingLayerId bottom, TechCutLayerId cut, TechRoutingLayerId top,
                                uint32_t flags = 0)
  {
    return tech.viaRuleGenerateStorage().createViaRuleGenerate(
        {.name = std::move(name), .flags = flags},
        {.layer = bottom, .flags = TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure,
         .enclosure_overhang1 = 2, .enclosure_overhang2 = 3},
        {.layer = cut, .flags = TechViaRuleGenerateCutLayerFlag::kHasRect | TechViaRuleGenerateCutLayerFlag::kHasSpacing,
         .cut_rect = {-2, -3, 2, 3}, .spacing_x = 6, .spacing_y = 8},
        {.layer = top, .flags = TechViaRuleGenerateRoutingLayerFlag::kHasEnclosure,
         .enclosure_overhang1 = 3, .enclosure_overhang2 = 4});
  }

  RouteEditResult apply(std::initializer_list<Op> operations)
  {
    return edit.apply({operations.begin(), operations.size()});
  }

  void reject(std::initializer_list<Op> operations, const std::string& expected)
  {
    try {
      apply(operations);
      FAIL() << "Expected rejection: " << expected;
    } catch (const std::invalid_argument& error) {
      EXPECT_EQ(error.what(), expected);
    }
  }

  ShapeHandle addWire(DesignNetId net, Point begin = {100, 100}, Point end = {200, 100}, Status status = Status::kRouted)
  {
    const auto shield = status == Status::kShield ? design.designRegistry().symbols().intern("VSS") : SymbolId::kInvalid;
    const auto owner = routing.createWire({.net = net, .status = status, .shield_net = shield});
    DesignRouteShape shape{.layer = m1, .geometry = DesignRouteSegment{{begin}, {end}}};
    if (nets.isSpecialNet(net)) {
      shape.flags = DesignWirePathFlag::kHasWidth | DesignWirePathFlag::kHasShape;
      return routing.createShape(owner, shape, DesignRouteShapeAttributes{.width = 10, .shape = "STRIPE"});
    }
    return routing.createShape(owner, shape);
  }

  ShapeHandle addVia(DesignNetId net, Point at)
  {
    const auto owner = routing.createWire({.net = net});
    return routing.createShape(owner, {.layer = m1, .geometry = DesignRouteVia{{at}, {.tech_via = via12}, m2}});
  }

  DesignRouteVia placedVia(ShapeHandle id) const { return std::get<DesignRouteVia>(routing.shape(id).geometry); }
};

class RouteEditServiceTest : public testing::Test, protected RouteWorker
{
};

TEST_F(RouteEditServiceTest, EmptyBatchAndMissingNetsProduceNoResults)
{
  const auto result = apply({});
  EXPECT_EQ(result.applied_count, 0u);
  EXPECT_TRUE(result.modified_nets.empty());
  EXPECT_TRUE(result.modified_special_nets.empty());
  EXPECT_TRUE(edit.shapes(false, "absent").empty());
  EXPECT_TRUE(edit.shapes(true, "signal").empty());
}

TEST_F(RouteEditServiceTest, OnlyWireSegmentsAndViasAreEditable)
{
  const auto segment = addWire(signal);
  const auto owner = routing.shape(segment).wire;
  const auto point = routing.createShape(owner, {.layer = m1, .geometry = DesignRoutePoint{{{30, 30}}}});
  ASSERT_TRUE(routing.createShape(owner, {.layer = m1, .geometry = DesignRoutePatch{.rectangle = {10, 10, 20, 20}}}));
  const auto contact = addVia(signal, {200, 100});
  EXPECT_EQ(edit.shapes(false, "signal"), (std::vector<ShapeHandle>{segment, contact}));
  apply({{.kind = Kind::kMoveWire, .net = "signal", .layer = "M1", .delta = Point{1, 0}}});
  EXPECT_EQ(routing.shapeBoundingBox(segment), (Rect{96, 95, 206, 105}));
  reject({{.kind = Kind::kSetStatus, .shape_id = point, .status = Status::kFixed}}, "ops[0]: target_not_found");
}

TEST_F(RouteEditServiceTest, BatchInfersNetUsesAndPreservesSpecialWidthShapeAndStatus)
{
  auto regular = wire("new_signal");
  regular.width = 10;
  auto supply = wire("VDD", {100, 200}, {200, 200});
  supply.special = true;
  supply.width = 20;
  supply.shape = "FOLLOWPIN";
  supply.status = Status::kCover;
  auto ground = wire("VSS_AUX", {300, 300}, {300, 400}, "M2");
  ground.special = true;
  auto other_ground = wire("analog_GnD", {300, 600}, {400, 600});
  other_ground.special = true;
  auto clock = wire("clk", {100, 700}, {200, 700});
  clock.net_use = Use::kClock;
  auto repeat = clock;
  repeat.points = {{200, 700}, {300, 700}};
  const auto result = apply({regular, supply, ground, other_ground, clock, repeat});
  EXPECT_EQ(result.applied_count, 6u);
  EXPECT_EQ(result.modified_nets, (std::set<std::string>{"new_signal", "clk"}));
  EXPECT_EQ(result.modified_special_nets, (std::set<std::string>{"VDD", "VSS_AUX", "analog_GnD"}));
  EXPECT_EQ(nets.net(nets.findRegularNet("new_signal")).use, Use::kSignal);
  EXPECT_EQ(nets.net(nets.findRegularNet("clk")).use, Use::kClock);
  EXPECT_EQ(nets.net(nets.findSpecialNet("VSS_AUX")).use, Use::kGround);
  EXPECT_EQ(nets.net(nets.findSpecialNet("analog_GnD")).use, Use::kGround);
  EXPECT_EQ(nets.net(nets.findSpecialNet("VDD")).use, Use::kPower);
  const auto power_ids = edit.shapes(true, "VDD");
  ASSERT_EQ(power_ids.size(), 1u);
  const auto power = power_ids.front();
  EXPECT_EQ(routing.wire(routing.shape(power).wire).status, Status::kCover);
  ASSERT_NE(routing.shapeAttributes(power), nullptr);
  EXPECT_EQ(routing.shapeAttributes(power)->shape, "FOLLOWPIN");
  EXPECT_EQ(routing.shapeBoundingBox(power), (Rect{100, 190, 200, 210}));
  const auto ground_ids = edit.shapes(true, "VSS_AUX");
  ASSERT_EQ(ground_ids.size(), 1u);
  ASSERT_NE(routing.shapeAttributes(ground_ids.front()), nullptr);
  EXPECT_EQ(routing.shapeAttributes(ground_ids.front())->shape, "STRIPE");
  EXPECT_EQ(routing.shapeAttributes(ground_ids.front())->width, 12);
}

TEST_F(RouteEditServiceTest, ReportsFailedOperationIndexAndExistingNetUseConflict)
{
  auto conflict = wire();
  conflict.net_use = Use::kClock;
  reject({wire(), conflict}, "ops[1]: net_use conflicts with existing net");
}

TEST_F(RouteEditServiceTest, RejectsUnmodeledRoutingBeforeCreatingAnyNet)
{
  ASSERT_TRUE(nets.createNet({.name = "partial", .flags = DesignNetFlag::kUnmodeledRouting}));
  reject({wire("new_net")}, "cannot check edits against unmodeled DEF routing on net partial");
  EXPECT_FALSE(nets.findRegularNet("new_net"));
}

TEST_F(RouteEditServiceTest, RejectsInvalidWireInputsAndLayerWidthViolations)
{
  reject({wire("")}, "ops[0]: Missing net name");
  RouteWorker{}.reject({{.kind = Kind::kAddWire, .net = "signal", .points = {{10, 10}}}}, "ops[0]: Missing wire points");
  RouteWorker{}.reject({wire("signal", {100, 100}, {200, 200})}, "ops[0]: Wire must be orthogonal and nonzero");
  RouteWorker{}.reject({wire("signal", {100, 100}, {100, 100})}, "ops[0]: Wire must be orthogonal and nonzero");
  for (const auto* name : {"V1", "absent"}) {
    auto op = wire();
    op.layer = name;
    RouteWorker{}.reject({op}, "ops[0]: Expected a routing layer: " + op.layer);
  }
  auto regular = wire();
  regular.width = 11;
  RouteWorker{}.reject({regular}, "ops[0]: regular_wire_custom_width_unsupported");
  auto supply = wire("VDD");
  supply.special = true;
  for (auto width : {0, 7, 21}) {
    SCOPED_TRACE(width);
    supply.width = width;
    RouteWorker{}.reject({supply}, "ops[0]: Invalid wire width for routing layer");
  }
}

TEST_F(RouteEditServiceTest, SelectsByBoundsAndLayerAndRetiresOnlyTheLastEmptyWire)
{
  auto bend = wire();
  bend.points.push_back({200, 300});
  apply({bend});
  const auto ids = edit.shapes(false, "signal");
  ASSERT_EQ(ids.size(), 2u);
  const auto owner = routing.shape(ids[0]).wire;
  apply({{.kind = Kind::kRemoveWire, .net = "signal", .layer = "M1", .bbox = Rect{95, 95, 205, 105}}});
  EXPECT_FALSE(routing.contains(ids[0]));
  ASSERT_TRUE(routing.contains(owner));
  EXPECT_EQ(routing.shapeIds(owner), (std::vector<ShapeHandle>{ids[1]}));
  apply({{.kind = Kind::kRemoveWire, .shape_id = ids[1]}});
  EXPECT_FALSE(routing.contains(owner));
  EXPECT_TRUE(routing.wireIds(signal).empty());
  reject({{.kind = Kind::kRemoveWire, .shape_id = ids[1]}}, "ops[0]: target_not_found");
}

TEST_F(RouteEditServiceTest, RequiresUnambiguousCorrectlyTypedTargets)
{
  addWire(signal);
  addWire(signal);
  reject({{.kind = Kind::kRemoveWire, .net = "signal"}}, "ops[0]: target_ambiguous");
  for (const auto& op : {Op{.kind = Kind::kRemoveWire, .special = true}, Op{.kind = Kind::kRemoveWire, .net = "other"},
                         Op{.kind = Kind::kRemoveWire, .layer = "M2"}, Op{.kind = Kind::kRemoveVia}}) {
    RouteWorker worker;
    auto target = op;
    target.shape_id = worker.addWire(worker.signal);
    worker.reject({target}, "ops[0]: target_not_found");
  }
  RouteWorker{}.reject({{.kind = Kind::kRemoveVia, .net = "absent"}}, "ops[0]: target_not_found");
}

TEST_F(RouteEditServiceTest, StatusSplitsOneSegmentAndRemapsTheOriginalHandleWithinTheBatch)
{
  auto path = wire("VDD");
  path.special = true;
  path.points.push_back({200, 250});
  apply({path});
  const auto original = edit.shapes(true, "VDD");
  ASSERT_EQ(original.size(), 2u);
  const auto id = original.front();
  const Op move{.kind = Kind::kMoveWire, .special = true, .shape_id = id, .delta = Point{1, 0}};
  const Op routed{.kind = Kind::kSetStatus, .special = true, .shape_id = id, .status = Status::kRouted};
  auto fixed = routed;
  fixed.status = Status::kFixed;
  const auto result = apply({routed, move, fixed, routed, move, fixed});
  EXPECT_EQ(result.applied_count, 6u);
  EXPECT_FALSE(routing.contains(id));
  const auto ids = edit.shapes(true, "VDD");
  ASSERT_EQ(ids.size(), 2u);
  EXPECT_EQ(ids.front(), original.back());
  EXPECT_EQ(routing.wire(routing.shape(ids.front()).wire).status, Status::kRouted);
  EXPECT_EQ(routing.wire(routing.shape(ids.back()).wire).status, Status::kFixed);
  EXPECT_EQ(routing.shapeBoundingBox(ids.back()), (Rect{102, 95, 202, 105}));
  ASSERT_NE(routing.shapeAttributes(ids.back()), nullptr);
  EXPECT_EQ(routing.shapeAttributes(ids.back())->shape, "STRIPE");
  reject({routed}, "ops[0]: target_not_found");
}

TEST_F(RouteEditServiceTest, RejectsProtectedShapesAndMissingOrInvalidStatuses)
{
  const auto id = addWire(signal);
  reject({{.kind = Kind::kSetStatus, .shape_id = id}}, "ops[0]: Missing status");
  RouteWorker{}.reject({{.kind = Kind::kSetStatus, .status = Status::kShield}}, "ops[0]: Invalid status");
  for (auto status : {Status::kShield, Status::kNoShield, Status::kFixed, Status::kCover}) {
    SCOPED_TRACE(static_cast<int>(status));
    RouteWorker worker;
    const auto target = worker.addWire(worker.signal, {100, 100}, {200, 100}, status);
    if (status == Status::kShield || status == Status::kNoShield) {
      worker.reject({{.kind = Kind::kSetStatus, .shape_id = target, .status = Status::kRouted}}, "ops[0]: protected route shape");
    } else {
      worker.reject({{.kind = Kind::kMoveWire, .shape_id = target, .delta = Point{10, 0}}}, "ops[0]: protected route shape");
    }
  }
}

TEST_F(RouteEditServiceTest, InvertsRegularWireBoundsForReverseDirectionAndExplicitExtensions)
{
  const auto vertical = addWire(signal, {100, 300}, {100, 100});
  const auto owner = routing.createWire({.net = signal});
  const auto extended = routing.createShape(
      owner, {.layer = m1, .flags = DesignWirePathFlag::kHasMask,
              .geometry = DesignRouteSegment{{{500, 500}, DesignWirePointFlag::kHasExtension, 3},
                                              {{600, 500}, DesignWirePointFlag::kHasExtension, 4}}},
      DesignRouteShapeAttributes{.mask = 2});
  apply({{.kind = Kind::kResizeWire, .shape_id = vertical, .new_bbox = Rect{195, 100, 205, 400}},
         {.kind = Kind::kResizeWire, .shape_id = extended, .new_bbox = Rect{500, 495, 700, 505}}});
  const auto reverse = std::get<DesignRouteSegment>(routing.shape(vertical).geometry);
  EXPECT_EQ(reverse.begin.position, (Point{200, 395}));
  EXPECT_EQ(reverse.end.position, (Point{200, 105}));
  const auto segment = std::get<DesignRouteSegment>(routing.shape(extended).geometry);
  EXPECT_EQ(segment.begin.position, (Point{503, 500}));
  EXPECT_EQ(segment.end.position, (Point{696, 500}));
  EXPECT_EQ(routing.shapeBoundingBox(extended), (Rect{500, 495, 700, 505}));
  ASSERT_NE(routing.shapeAttributes(extended), nullptr);
  EXPECT_EQ(routing.shapeAttributes(extended)->mask, 2u);
}

TEST_F(RouteEditServiceTest, SpecialWireUsesFlushEndsAndAsymmetricHalvesForOddWidths)
{
  const auto id = addWire(nets.createSpecialNet({.name = "VDD"}));
  apply({{.kind = Kind::kResizeWire, .special = true, .net = "VDD", .width = 8}});
  EXPECT_EQ(routing.shapeBoundingBox(id), (Rect{100, 96, 200, 104}));
  apply({{.kind = Kind::kResizeWire, .special = true, .shape_id = id, .new_bbox = Rect{300, 294, 500, 307}}});
  const auto segment = std::get<DesignRouteSegment>(routing.shape(id).geometry);
  EXPECT_EQ(segment.begin.position, (Point{300, 300}));
  EXPECT_EQ(segment.end.position, (Point{500, 300}));
  ASSERT_NE(routing.shapeAttributes(id), nullptr);
  EXPECT_EQ(routing.shapeAttributes(id)->width, 13);
  apply({{.kind = Kind::kResizeWire, .special = true, .shape_id = id, .points = {{300, 500}, {500, 500}}, .width = 12}});
  EXPECT_EQ(routing.shapeBoundingBox(id), (Rect{300, 494, 500, 506}));
}

TEST_F(RouteEditServiceTest, RejectsConflictingMovementAndInvalidReplacementGeometry)
{
  auto check = [](Op op, const std::string& expected) {
    SCOPED_TRACE(expected);
    RouteWorker worker;
    op.shape_id = worker.addWire(worker.signal);
    worker.reject({op}, "ops[0]: " + expected);
  };
  const Rect box{95, 95, 205, 105};
  check({.kind = Kind::kMoveWire, .delta = Point{10, 0}, .at = Point{20, 20}}, "Conflicting movement fields");
  check({.kind = Kind::kMoveWire, .points = {{10, 10}, {20, 10}}, .delta = Point{10, 0}}, "Conflicting movement fields");
  check({.kind = Kind::kResizeWire, .delta = Point{10, 0}}, "Conflicting movement fields");
  check({.kind = Kind::kResizeWire}, "Missing wire geometry");
  check({.kind = Kind::kResizeWire, .points = {{100, 100}}}, "Expected two points");
  check({.kind = Kind::kResizeWire, .points = {{100, 100}, {200, 200}}}, "Wire must be orthogonal and nonzero");
  check({.kind = Kind::kResizeWire, .width = 10, .new_bbox = box}, "new_bbox conflicts with new_width or new_points");
  check({.kind = Kind::kResizeWire, .points = {{100, 100}, {200, 100}}, .new_bbox = box},
        "new_bbox conflicts with new_width or new_points");
  check({.kind = Kind::kResizeWire, .new_bbox = Rect{100, 100, 100, 100}}, "Expected a positive new_bbox");
  check({.kind = Kind::kResizeWire, .new_bbox = Rect{100, 95, 110, 105}}, "new_bbox too short for wire extensions");
  check({.kind = Kind::kResizeWire, .new_bbox = Rect{100, 95, 200, 107}}, "regular_wire_custom_width_unsupported");
  check({.kind = Kind::kResizeWire, .width = 10}, "regular_wire_custom_width_unsupported");
}

TEST_F(RouteEditServiceTest, ViaTargetsMatchEntryCutAndExitLayersAndSupportBothMovementModes)
{
  const auto id = addVia(signal, {300, 300});
  apply({{.kind = Kind::kMoveVia, .net = "signal", .layer = "M2", .at = Point{350, 360}},
         {.kind = Kind::kMoveVia, .layer = "M1", .shape_id = id, .delta = Point{10, -10}}});
  EXPECT_EQ(placedVia(id).origin.position, (Point{360, 350}));
  apply({{.kind = Kind::kRemoveVia, .net = "signal", .layer = "V1"}});
  EXPECT_FALSE(routing.contains(id));
  EXPECT_TRUE(routing.wireIds(signal).empty());
  for (const auto* name : {"M3", "absent"}) {
    RouteWorker worker;
    const auto other = worker.addVia(worker.signal, {100, 100});
    worker.reject({{.kind = Kind::kRemoveVia, .layer = name, .shape_id = other}}, "ops[0]: target_not_found");
  }
}

TEST_F(RouteEditServiceTest, ValidatesViaDimensionsLocationAndNamedLayerPair)
{
  const auto id = addVia(signal, {300, 300});
  reject({{.kind = Kind::kMoveVia, .shape_id = id}}, "ops[0]: Missing via location");
  auto missing_origin = via();
  missing_origin.at.reset();
  for (const auto& op : {missing_origin, via("M1", "M2", 0, 1), via("M1", "M2", 1, 0),
                         via("M1", "M2", 1, 65537), via("M1", "M2", 65536, 65536)}) {
    RouteWorker{}.reject({op}, "ops[0]: Invalid via location or array dimensions");
  }
  // The limit is inclusive. With no GENERATE rule, an admitted array fails at master selection.
  RouteWorker{}.reject({via("M1", "M2", 256, 256)}, "ops[0]: No compatible via master or GENERATE rule");
  RouteWorker{}.reject({via("M1", "M1")}, "ops[0]: Identical via layers");
  auto named = via();
  named.via_master = "absent";
  RouteWorker{}.reject({named}, "ops[0]: via_master_not_found");
  named.via_master = "VIA12";
  named.from_layer.clear();
  RouteWorker{}.reject({named}, "ops[0]: Expected a routing layer: ");
  named.from_layer = "M3";
  RouteWorker{}.reject({named}, "ops[0]: via_master layer mismatch");
  named.from_layer = "M1";
  named.to_layer = "M3";
  RouteWorker{}.reject({named}, "ops[0]: via_master layer mismatch");
}

TEST_F(RouteEditServiceTest, RejectsRoutingLayersMissingFromThePhysicalStack)
{
  for (const auto& op : {via("unsequenced", "M2"), via("M1", "unsequenced")}) {
    RouteWorker worker;
    // A layer restored into the registry can be absent from the process sequence.
    ASSERT_TRUE(worker.tech.routingLayerStorage().createLayer({.name = "unsequenced"}, {.width = 10}));
    worker.reject({op}, "ops[0]: Invalid via layers");
  }
}

TEST_F(RouteEditServiceTest, DescendingStackUsesAdjacentSingleCutMastersAndPreservesDirection)
{
  auto& masters = tech.viaMasterStorage();
  ASSERT_TRUE(masters.createFixedViaMaster({.name = "ALT_A"}, singleCut(m1, cut1, m2)));
  ASSERT_TRUE(masters.createFixedViaMaster({.name = "ALT_B"}, singleCut(m1, cut1, m2)));
  auto multi_cut = singleCut(m1, cut1, m2);
  multi_cut.cut_geometry.rects = {{-4, -2, -1, 2}, {1, -2, 4, 2}};
  ASSERT_TRUE(masters.createFixedViaMaster({.name = "TWO_CUT"}, multi_cut));
  ASSERT_TRUE(masters.createFixedViaMaster({.name = "SKIP_M2"}, singleCut(m1, cut1, m3)));
  apply({via("M3", "M1")});
  const auto ids = edit.shapes(false, "signal");
  ASSERT_EQ(ids.size(), 2u);
  EXPECT_EQ(routing.shape(ids.front()).layer, m3);
  EXPECT_EQ(placedVia(ids.front()).exit_layer, m2);
  EXPECT_EQ(placedVia(ids.front()).via.tech_via, via23);
  EXPECT_EQ(routing.shape(ids.back()).layer, m2);
  EXPECT_EQ(placedVia(ids.back()).exit_layer, m1);
  EXPECT_EQ(placedVia(ids.back()).via.tech_via, via12);
}

TEST_F(RouteEditServiceTest, LocalViaSelectionSkipsIncompleteMulticutPolygonalAndWrongLayerDefinitions)
{
  const TechLayerId bottom{m2.entity()}, cut{cut2.entity()}, top{m3.entity()};
  DesignVia local{.name = "LOCAL", .rectangles = {{top, {-5, -5, 5, 5}}, {cut, {-2, -2, 2, 2}}, {bottom, {-4, -4, 4, 4}}}};
  const auto id = routing.createVia(local);
  auto polygon = local;
  polygon.name = "POLYGON";
  polygon.polygons.push_back({bottom, {{-2, -2}, {2, -2}, {2, 2}, {-2, 2}}});
  ASSERT_TRUE(routing.createVia(polygon));
  auto multicut = local;
  multicut.name = "MULTICUT";
  multicut.rectangles.push_back({cut, {3, -1, 5, 1}});
  ASSERT_TRUE(routing.createVia(multicut));
  const TechLayerId m1_layer{m1.entity()};
  ASSERT_TRUE(routing.createVia({.name = "INCOMPLETE", .rectangles = {{bottom, {-4, -4, 4, 4}}}}));
  ASSERT_TRUE(routing.createVia({.name = "LOWER", .rectangles = {{bottom, {-4, -4, 4, 4}}, {m1_layer, {-5, -5, 5, 5}}}}));
  ASSERT_TRUE(routing.createVia({.name = "UPPER", .rectangles = {{m1_layer, {-5, -5, 5, 5}}, {bottom, {-4, -4, 4, 4}}}}));
  auto named = via("", "");
  named.via_master = "LOCAL";
  named.at = Point{200, 200};
  apply({via("M2", "M3"), named});
  const auto ids = edit.shapes(false, "signal");
  ASSERT_EQ(ids.size(), 2u);
  for (auto target : ids) {
    EXPECT_EQ(placedVia(target).via.design_via, id);
    EXPECT_EQ(placedVia(target).exit_layer, m3);
  }
}

TEST_F(RouteEditServiceTest, SkipsLocalGeneratedArraysAndPrefersTheDefaultTechViaOverLocal)
{
  const auto rule = addRule("RULE12", m1, cut1, m2);
  DesignVia local{.name = "SINGLE", .flags = DesignViaFlag::kGenerated,
                  .generated = {.via_rule = rule, .bottom_layer = m1, .cut_layer = cut1, .top_layer = m2,
                                .flags = DesignGeneratedViaFlag::kHasRowCol, .cut_size_x = 4, .cut_size_y = 6}};
  ASSERT_TRUE(routing.createVia(local));
  local.name = "ROW";
  local.generated.column_count = 2;
  ASSERT_TRUE(routing.createVia(local));
  local.name = "COLUMN";
  local.generated.row_count = 2;
  local.generated.column_count = 1;
  ASSERT_TRUE(routing.createVia(local));
  apply({via()});
  const auto ids = edit.shapes(false, "signal");
  ASSERT_EQ(ids.size(), 1u);
  EXPECT_EQ(placedVia(ids.front()).via.tech_via, via12);
}

TEST_F(RouteEditServiceTest, GeneratesStackUsingDefaultRulePitchSpacingAndDirectionalEnclosures)
{
  const auto preferred = addRule("RULE12", m1, cut1, m2, TechViaRuleGenerateFlag::kDefault);
  addRule("ALT_A", m1, cut1, m2);
  addRule("ALT_B", m1, cut1, m2);
  const auto upper = addRule("RULE23", m2, cut2, m3);
  auto& cuts = tech.cutLayerStorage();
  ASSERT_TRUE(cuts.addSpacingRule(cut1, {.spacing = 5}));
  ASSERT_TRUE(cuts.addSpacingRule(cut1, {.flags = TechCutSpacingRuleFlag::kCenterToCenter, .spacing = 10}));
  ASSERT_TRUE(cuts.addSpacingRule(cut1, {.flags = TechCutSpacingRuleFlag::kSameNet, .spacing = 40}));
  auto stack = via("M1", "M3", 2, 3);
  stack.special = true;
  stack.net = "VDD";
  apply({stack});
  const auto ids = edit.shapes(true, "VDD");
  ASSERT_EQ(ids.size(), 2u);
  const auto& first = routing.via(placedVia(ids.front()).via.design_via);
  EXPECT_EQ(first.name, "ECCDB_RULE12_2x3");
  EXPECT_EQ(first.generated.via_rule, preferred);
  EXPECT_EQ(first.generated.row_count, 2u);
  EXPECT_EQ(first.generated.column_count, 3u);
  EXPECT_EQ(first.generated.cut_size_x, 4);
  EXPECT_EQ(first.generated.cut_size_y, 6);
  EXPECT_EQ(first.generated.cut_spacing_x, 6);
  EXPECT_EQ(first.generated.cut_spacing_y, 5);
  EXPECT_EQ(first.generated.bottom_enclosure_x, 3);
  EXPECT_EQ(first.generated.bottom_enclosure_y, 2);
  EXPECT_EQ(first.generated.top_enclosure_x, 3);
  EXPECT_EQ(first.generated.top_enclosure_y, 4);
  const auto& second = routing.via(placedVia(ids.back()).via.design_via).generated;
  EXPECT_EQ(second.via_rule, upper);
  EXPECT_EQ(second.cut_spacing_x, 2);
  EXPECT_EQ(second.cut_spacing_y, 2);
  EXPECT_EQ(second.bottom_enclosure_x, 2);
  EXPECT_EQ(second.bottom_enclosure_y, 3);
  EXPECT_EQ(second.top_enclosure_x, 4);
  EXPECT_EQ(second.top_enclosure_y, 3);
}

TEST_F(RouteEditServiceTest, SkipsRulesWithoutPositiveCutsOrSufficientPitch)
{
  const auto cut3 = tech.createCutLayer({.name = "V3"});
  const auto m4 = tech.createRoutingLayer({.name = "M4"});
  auto& rules = tech.viaRuleGenerateStorage();
  ASSERT_TRUE(rules.createViaRuleGenerate({.name = "NO_RECT"}, {.layer = m3}, {.layer = cut3}, {.layer = m4}));
  ASSERT_TRUE(rules.createViaRuleGenerate({.name = "FLAT_RECT"}, {.layer = m3},
                                         {.layer = cut3, .cut_rect = {-2, 0, 2, 0}}, {.layer = m4}));
  rules.cutLayer(addRule("NARROW_X", m3, cut3, m4)).spacing_x = 3;
  rules.cutLayer(addRule("NARROW_Y", m3, cut3, m4)).spacing_y = 5;
  reject({via("M3", "M4")}, "ops[0]: No compatible via master or GENERATE rule");
}

TEST_F(RouteEditServiceTest, NamedMastersArePreservedWhenSizedAndRegeneratedWhenDimensionsDiffer)
{
  const auto rule = addRule("RULE12", m1, cut1, m2);
  auto geometry = singleCut(m1, cut1, m2);
  geometry.cut_geometry.rects = {{-5, -3, -1, 3}, {1, -3, 5, 3}};
  const auto tech_array = tech.viaMasterStorage().createGeneratedViaMaster(
      {.name = "TECH_ARRAY"}, {.via_rule_generate = rule, .flags = TechGeneratedViaMasterFlag::kHasRowCol,
                               .cut_size_x = 4, .cut_size_y = 6, .cut_spacing_x = 2, .cut_spacing_y = 2, .column_count = 2}, geometry);
  auto named = via("M2", "M1", 1, 2);
  named.via_master = "VIA12";
  apply({named});
  const auto local_array = routing.findVia("ECCDB_RULE12_1x2");
  ASSERT_TRUE(local_array);
  for (const auto* master : {"TECH_ARRAY", "ECCDB_RULE12_1x2"}) {
    SCOPED_TRACE(master);
    named.via_master = master;
    auto rows = named;
    rows.rows = 2;
    auto cols = named;
    cols.cols = 3;
    apply({named, rows, cols});
    const auto ids = edit.shapes(false, "signal");
    ASSERT_GE(ids.size(), 4u);
    const auto match = placedVia(ids.at(ids.size() - 3));
    EXPECT_EQ(match.exit_layer, m1);
    if (named.via_master == "TECH_ARRAY") {
      EXPECT_EQ(match.via.tech_via, tech_array);
    } else {
      EXPECT_EQ(match.via.design_via, local_array);
    }
    EXPECT_EQ(placedVia(ids.at(ids.size() - 2)).via.design_via, routing.findVia("ECCDB_RULE12_2x2"));
    EXPECT_EQ(placedVia(ids.back()).via.design_via, routing.findVia("ECCDB_RULE12_1x3"));
  }
  EXPECT_EQ(routing.vias().size(), 3u);
}

TEST_F(RouteEditServiceTest, GeneratedNamesCannotShadowTechOrFixedDesignMasters)
{
  const auto array = via("M1", "M2", 2, 2);
  addRule("RULE", m1, cut1, m2);
  ASSERT_TRUE(tech.viaMasterStorage().createFixedViaMaster({.name = "ECCDB_RULE_2x2"}, singleCut(m1, cut1, m2)));
  reject({array}, kCollision);
  RouteWorker worker;
  worker.addRule("RULE", worker.m1, worker.cut1, worker.m2);
  ASSERT_TRUE(worker.routing.createVia({.name = "ECCDB_RULE_2x2",
                                        .rectangles = {{TechLayerId{worker.m1.entity()}, {-4, -4, 4, 4}}}}));
  worker.reject({array}, kCollision);
}

TEST_F(RouteEditServiceTest, MatchingGeneratedNameRequiresAnIdenticalFormula)
{
  const auto request = via("M1", "M2", 2, 2);
  auto collision = [&](auto change) {
    RouteWorker worker;
    worker.addRule("RULE", worker.m1, worker.cut1, worker.m2, TechViaRuleGenerateFlag::kDefault);
    worker.apply({request});
    const auto id = worker.routing.findVia("ECCDB_RULE_2x2");
    ASSERT_TRUE(id);
    auto definition = worker.routing.via(id);
    change(worker, definition.generated);
    worker.routing.updateVia(id, std::move(definition));
    worker.reject({request}, kCollision);
  };
  collision([](RouteWorker& w, auto& g) { g.via_rule = w.addRule("OTHER", w.m1, w.cut1, w.m2); });
  collision([](auto&, auto& g) { g.flags |= DesignGeneratedViaFlag::kHasOrigin; });
  collision([](auto&, auto& g) { ++g.row_count; });
  collision([](auto&, auto& g) { ++g.column_count; });
  for (auto field : {&DesignGeneratedVia::cut_size_x, &DesignGeneratedVia::cut_size_y,
                     &DesignGeneratedVia::cut_spacing_x, &DesignGeneratedVia::cut_spacing_y,
                     &DesignGeneratedVia::bottom_enclosure_x, &DesignGeneratedVia::bottom_enclosure_y,
                     &DesignGeneratedVia::top_enclosure_x, &DesignGeneratedVia::top_enclosure_y}) {
    collision([field](auto&, auto& g) { ++(g.*field); });
  }
}

TEST_F(RouteEditServiceTest, ReplacingABridgeInEitherOrderReconnectsSurvivingAnchors)
{
  for (bool add_first : {false, true}) {
    RouteWorker worker;
    auto net = worker.signal;
    const auto left = worker.addWire(net);
    const auto bridge = worker.addWire(net, {200, 100}, {300, 100});
    const auto right = worker.addWire(net, {300, 100}, {400, 100});
    const Op remove{.kind = Kind::kRemoveWire, .shape_id = bridge};
    auto detour = wire("signal", {200, 100}, {200, 200});
    detour.points.insert(detour.points.end(), {{300, 200}, {300, 100}});
    const auto result = add_first ? worker.apply({detour, remove}) : worker.apply({remove, detour});
    EXPECT_EQ(result.applied_count, 2u);
    EXPECT_EQ(worker.edit.shapes(false, "signal").size(), 5u);
    EXPECT_FALSE(worker.routing.contains(bridge));
    EXPECT_TRUE(worker.routing.contains(left));
    EXPECT_TRUE(worker.routing.contains(right));
  }
  addWire(signal);
  const auto bridge = addWire(signal, {200, 100}, {300, 100});
  addWire(signal, {300, 100}, {400, 100});
  reject({{.kind = Kind::kRemoveWire, .shape_id = bridge}}, kOpen);
}

TEST_F(RouteEditServiceTest, EdgeContactConnectsButSingleCornerContactOpensTheNet)
{
  addWire(signal);
  const auto right = addWire(signal, {200, 100}, {300, 100});
  apply({{.kind = Kind::kMoveWire, .shape_id = right, .points = {{210, 100}, {310, 100}}}});
  EXPECT_EQ(routing.shapeBoundingBox(right), (Rect{205, 95, 315, 105}));
  reject({{.kind = Kind::kMoveWire, .shape_id = right, .delta = Point{0, 10}}}, kOpen);
}

TEST_F(RouteEditServiceTest, ChecksOnlyFinalPositionsWhenTwoNetsSwapTracks)
{
  const auto other = nets.createNet({.name = "other"});
  const auto first = addWire(signal);
  const auto second = addWire(other, {100, 200}, {200, 200});
  const Op up{.kind = Kind::kMoveWire, .shape_id = first, .delta = Point{0, 100}};
  const Op down{.kind = Kind::kMoveWire, .shape_id = second, .delta = Point{0, -100}};
  apply({up, down});
  EXPECT_EQ(routing.shapeBoundingBox(first), (Rect{95, 195, 205, 205}));
  EXPECT_EQ(routing.shapeBoundingBox(second), (Rect{95, 95, 205, 105}));
  reject({wire("signal", {100, 400}, {200, 400}), wire("other", {150, 300}, {150, 500})}, kShort);
}

TEST_F(RouteEditServiceTest, UneditedOverlapsAndVacatedPositionsAreNotNewShorts)
{
  const auto other = nets.createNet({.name = "other"});
  const auto moving = addWire(other);
  addWire(other, {500, 500}, {600, 500});
  addWire(signal);
  addWire(signal, {500, 500}, {600, 500});
  apply({{.kind = Kind::kMoveWire, .shape_id = moving, .delta = Point{0, 100}}});
  EXPECT_EQ(routing.shapeBoundingBox(moving), (Rect{95, 195, 205, 205}));
  reject({wire("other", {150, 50}, {150, 150})}, kShort);
}

TEST_F(RouteEditServiceTest, EditingBothNetsToleratesOnlyTheirUntouchedOverlap)
{
  const auto other = nets.createNet({.name = "other"});
  const auto first = addWire(signal);
  const auto second = addWire(other, {100, 300}, {200, 300});
  const auto horizontal = addWire(signal, {500, 500}, {700, 500});
  const auto vertical = addWire(other, {600, 450}, {600, 550});
  const Op move_first{.kind = Kind::kMoveWire, .shape_id = first, .delta = Point{0, 100}};
  const Op move_second{.kind = Kind::kMoveWire, .shape_id = second, .delta = Point{0, 100}};
  const auto result = apply({move_first, move_second});
  EXPECT_EQ(result.modified_nets, (std::set<std::string>{"signal", "other"}));
  EXPECT_EQ(routing.shapeBoundingBox(first), (Rect{95, 195, 205, 205}));
  EXPECT_EQ(routing.shapeBoundingBox(second), (Rect{95, 395, 205, 405}));
  EXPECT_EQ(routing.shapeBoundingBox(horizontal), (Rect{495, 495, 705, 505}));
  EXPECT_EQ(routing.shapeBoundingBox(vertical), (Rect{595, 445, 605, 555}));
  reject({move_first, {.kind = Kind::kMoveWire, .shape_id = second, .delta = Point{400, 100}}}, kShort);
}

TEST_F(RouteEditServiceTest, FinalConnectivityTracksRepeatedMovesAndViaStatusReplacement)
{
  apply({wire("signal", {200, 100}, {200, 400}, "M2")});
  const auto branch = addWire(signal);
  const auto junction = addVia(signal, {200, 100});
  addWire(nets.createNet({.name = "other"}), {100, 200}, {200, 200});
  const Op step{.kind = Kind::kMoveWire, .shape_id = branch, .delta = Point{0, 100}};
  const auto result = apply({step, step, {.kind = Kind::kMoveVia, .shape_id = junction, .at = Point{200, 300}}});
  EXPECT_EQ(result.applied_count, 3u);
  EXPECT_EQ(routing.shapeBoundingBox(branch), (Rect{95, 295, 205, 305}));
  EXPECT_EQ(placedVia(junction).origin.position, (Point{200, 300}));
  reject({{.kind = Kind::kMoveVia, .shape_id = junction, .at = Point{200, 350}},
          {.kind = Kind::kSetStatus, .shape_id = junction, .status = Status::kFixed}}, kOpen);
}

TEST_F(RouteEditServiceTest, ViaEnclosureOverflowRejectsTheWholeTranslationAndAllowsRetry)
{
  RoutingService service{context};
  const auto segment = addWire(signal);
  const Point origin{200, 100};
  const auto junction = addVia(signal, origin);
  const auto epoch = routing.geometryEpoch();
  const auto revision = context.revision();
  std::array moves{RouteTranslation{segment, 0, 50}, RouteTranslation{junction, INT32_MAX - origin.x - 5, 50}};
  EXPECT_THROW(service.translateRoutes(moves), std::overflow_error);
  EXPECT_EQ(routing.geometryEpoch(), epoch);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(routing.shapeBoundingBox(segment), (Rect{95, 95, 205, 105}));
  EXPECT_EQ(placedVia(junction).origin.position, origin);

  moves.back().dx = 0;
  service.translateRoutes(moves);
  EXPECT_EQ(routing.geometryEpoch(), epoch + 1);
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_EQ(routing.shapeBoundingBox(segment), (Rect{95, 145, 205, 155}));
  EXPECT_EQ(routing.shapeBoundingBox(junction), (Rect{194, 144, 206, 156}));
}

TEST_F(RouteEditServiceTest, ViaAndSegmentShortsDependOnTheContactLayer)
{
  const auto other = nets.createNet({.name = "other"});
  addVia(other, {400, 400});
  addWire(other);
  apply({wire("signal", {350, 400}, {450, 400}, "M3"), wire("signal", {100, 100}, {200, 100}, "M2")});
  EXPECT_EQ(edit.shapes(false, "signal").size(), 2u);
  reject({wire("signal", {350, 400}, {450, 400})}, kShort);
}

TEST_F(RouteEditServiceTest, EnforcesDieBoundaryIncludingTheSegmentEndCaps)
{
  apply({wire("signal", {5, 5}, {995, 5})});
  const auto ids = edit.shapes(false, "signal");
  ASSERT_EQ(ids.size(), 1u);
  EXPECT_EQ(routing.shapeBoundingBox(ids.front()), (Rect{0, 0, 1000, 10}));
  reject({{.kind = Kind::kMoveWire, .shape_id = ids.front(), .delta = Point{1, 0}}}, "Move would extend outside DIEAREA");
}

TEST_F(RouteEditServiceTest, ExceptPgBlockageAdmitsPowerAndGroundButRejectsSignal)
{
  ASSERT_TRUE(design.constraintStorage().createBlockage({.kind = DesignBlockageKind::kRouting,
      .flags = DesignBlockageFlag::kHasLayer | DesignBlockageFlag::kExceptPgNet,
      .layer = TechLayerId{m1.entity()}, .geometry = {.rects = {{200, 200, 300, 300}}}}));
  auto power = wire("VDD", {220, 220}, {280, 220});
  power.special = true;
  auto ground = wire("VSS", {220, 280}, {280, 280});
  ground.special = true;
  EXPECT_EQ(apply({power, ground}).applied_count, 2u);
  reject({wire("signal", {220, 250}, {280, 250})}, kShort);
}

TEST_F(RouteEditServiceTest, FixedViaFacesBridgeLayersAndSeparatePlacementsStayIndependent)
{
  const auto supply = nets.createSpecialNet({.name = "VDD", .use = Use::kPower});
  const auto bridge = addWire(supply, {200, 200}, {400, 200});
  ASSERT_TRUE(routing.appendNetShape(supply, DesignNetRectangle{.layer = m2, .rectangle = {195, 195, 205, 205}}));
  ASSERT_TRUE(routing.appendNetShape(supply, DesignNetVia{.tech_via = via12, .origins = {{200, 200}, {400, 200}}}));
  apply({{.kind = Kind::kResizeWire, .special = true, .shape_id = bridge, .points = {{195, 200}, {405, 200}}}});
  EXPECT_EQ(routing.shapeBoundingBox(bridge), (Rect{195, 195, 405, 205}));
  reject({{.kind = Kind::kRemoveWire, .special = true, .shape_id = bridge}}, kOpen);
}

TEST_F(RouteEditServiceTest, PolygonContactOnlyBlocksEditsToTouchingMetal)
{
  const auto supply = nets.createSpecialNet({.name = "VDD", .use = Use::kPower});
  const auto id = addWire(supply);
  const DesignNetPolygon polygon{.layer = m1, .points = {{120, 290}, {180, 290}, {180, 310}, {120, 310}}};
  ASSERT_TRUE(routing.appendNetShape(supply, polygon));
  ASSERT_TRUE(routing.appendNetShape(supply, DesignNetRectangle{.layer = m1, .rectangle = {160, 295, 190, 305}}));
  apply({{.kind = Kind::kMoveWire, .special = true, .shape_id = id, .delta = Point{0, 100}}});
  EXPECT_EQ(routing.shapeBoundingBox(id), (Rect{100, 195, 200, 205}));
  reject({{.kind = Kind::kMoveWire, .special = true, .shape_id = id, .delta = Point{0, 100}}},
         "Cannot validate a polygon contact");
}

TEST_F(RouteEditServiceTest, RejectsContactWhenEitherEditedFootprintIsAPolygon)
{
  const PhysicalDesignService physical{context};
  route_edit::Changes changes{
      {1, {.net = signal, .before = {{m1.packed(), {100, 100, 200, 110}}}}},
      {2, {.net = signal, .before = {{m1.packed(), {150, 105, 160, 200}}}}}};
  EXPECT_NO_THROW(route_edit::validate(physical, changes));

  for (auto& [key, change] : changes) {
    SCOPED_TRACE(key);
    change.before.front().polygon = true;
    try {
      route_edit::validate(physical, changes);
      FAIL() << "Expected polygon contact rejection";
    } catch (const std::invalid_argument& error) {
      EXPECT_STREQ(error.what(), "Cannot validate a polygon contact");
    }
    change.before.front().polygon = false;
  }
}

TEST_F(RouteEditServiceTest, ConcaveDieRejectsBoundaryCrossingsAndMetalWhollyInTheNotch)
{
  DesignStore empty{tech.techRegistry(), library.libraryRegistry()};
  const PhysicalDesignService missing{tech, library, empty};
  EXPECT_THROW(route_contacts::requireInsideDie(missing, {1, 1, 10, 10}), std::invalid_argument);
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {100, 0}, {100, 40}, {40, 40}, {40, 100}, {0, 100}}});
  const PhysicalDesignService physical{context};
  EXPECT_THROW(route_contacts::requireInsideDie(physical, {5, 5, 5, 10}), std::invalid_argument);
  EXPECT_THROW(route_contacts::requireInsideDie(physical, {50, 50, 80, 80}), std::invalid_argument);
  EXPECT_NO_THROW(route_contacts::requireInsideDie(physical, {1, 40, 40, 99}));
  EXPECT_NO_THROW(route_contacts::requireInsideDie(physical, {40, 1, 99, 40}));
  reject({wire("signal", {10, 45}, {90, 45})}, "Move would cross DIEAREA boundary");
}

TEST(RouteContactTest, TranslationAndConnectivityUseFinalPositionsAndRejectCornerOnlyContact)
{
  using route_contacts::checkContact;
  using route_contacts::translated;
  const Rect before{10, 10, 20, 20};
  const route_contacts::Footprint pin{1, {20, 10, 30, 20}};
  EXPECT_EQ(translated(before, -4, 2), (Rect{6, 12, 16, 22}));
  EXPECT_THROW((void) translated(before, INT32_MAX, 0), std::overflow_error);
  EXPECT_NO_THROW(checkContact(true, before, before, pin, pin.bounds));
  EXPECT_NO_THROW(checkContact(true, before, translated(before, 2, 0), pin, pin.bounds));
  EXPECT_NO_THROW(checkContact(true, before, translated(before, 1, 1), pin, translated(pin.bounds, 1, 1)));
  EXPECT_THROW(checkContact(true, before, translated(before, 0, 10), pin, pin.bounds), std::invalid_argument);
  EXPECT_THROW(checkContact(true, before, translated(before, -1, 0), pin, pin.bounds), std::invalid_argument);
  EXPECT_THROW(checkContact(true, before, before, {1, pin.bounds, true}, pin.bounds), std::invalid_argument);
  EXPECT_NO_THROW(checkContact(true, before, before, {1, translated(pin.bounds, 5, 0), true}, pin.bounds));
  EXPECT_THROW(checkContact(false, before, before, pin, pin.bounds), std::invalid_argument);
  EXPECT_NO_THROW(checkContact(false, before, before, pin, translated(pin.bounds, 1, 0)));
}

TEST_F(RouteEditServiceTest, RejectsDiagonalMetalOnEditedAndSurvivingRoutesOfTheAffectedNet)
{
  const auto diagonal = addWire(signal, {100, 100}, {200, 200});
  reject({{.kind = Kind::kMoveWire, .shape_id = diagonal, .delta = Point{10, 0}}},
         "ops[0]: Cannot validate contacts on a diagonal wire");
  RouteWorker other;
  other.addWire(other.signal, {100, 100}, {200, 200});
  const auto moving = other.addWire(other.signal, {300, 100}, {300, 200});
  other.reject({{.kind = Kind::kMoveWire, .shape_id = moving, .delta = Point{10, 0}}},
               "Cannot validate contacts on a diagonal wire");
}

TEST_F(RouteEditServiceTest, PolygonalViaCannotBeTreatedAsARectangularContact)
{
  const auto local = routing.createVia({.name = "POLYGONAL", .rectangles = {{TechLayerId{cut1.entity()}, {-1, -1, 1, 1}},
        {TechLayerId{m2.entity()}, {-4, -4, 4, 4}}},
        .polygons = {{TechLayerId{m1.entity()}, {{-3, -3}, {3, -3}, {3, 3}, {-3, 3}}}}});
  const auto owner = routing.createWire({.net = signal});
  const auto placed = routing.createShape(owner, {.layer = m1, .geometry = DesignRouteVia{{{300, 300}}, {.design_via = local}, m2}});
  reject({{.kind = Kind::kMoveVia, .shape_id = placed, .delta = Point{1, 0}}},
         "ops[0]: Cannot validate a polygonal via contact");
}

TEST_F(RouteEditServiceTest, FillGeometryAndLocalViaPlacementsBlockForeignRoutesOnlyAtTheirActualLocations)
{
  const TechLayerId metal{m1.entity()};
  const auto local = routing.createVia({.name = "FILL", .rectangles = {{metal, {-4, -4, 4, 4}},
        {TechLayerId{cut1.entity()}, {-1, -1, 1, 1}}, {TechLayerId{m2.entity()}, {-5, -5, 5, 5}}}});
  auto& fills = design.fillStorage();
  ASSERT_TRUE(fills.createFill({.layer = metal, .geometry = {.rects = {{50, 100, 60, 120}},
      .polygons = {{.points = {{50, 200}, {60, 200}, {60, 220}, {50, 220}}}}}}));
  ASSERT_TRUE(fills.createFill({.design_via = local, .origins = {{100, 400}, {300, 400}}}));
  EXPECT_EQ(apply({wire("signal", {150, 400}, {250, 400})}).applied_count, 1u);
  reject({wire("signal", {250, 400}, {350, 400}, "M2")}, kShort);
}

TEST_F(RouteEditServiceTest, PlacedMasterPortsHonorWildcardOwnersAndUnplacedPinsCarryNoMetal)
{
  const auto site = library.siteStorage().createSite({.name = "CORE", .width = 20, .height = 40});
  const auto master = library.cellMasterStorage().createCellMaster({.name = "INV", .site = site, .width = 20, .height = 40});
  const auto input = library.masterTermStorage().createMasterTerm(master, {.name = "A"});
  const auto output = library.masterTermStorage().createMasterTerm(master, {.name = "Y"});
  const TechLayerId metal{m1.entity()};
  ASSERT_TRUE(library.masterPortStorage().createMasterPort(input, {.layer_clauses = {{.layer = metal,
      .geometry = {.rects = {{0, 0, 10, 10}}}}}}));
  ASSERT_TRUE(library.masterPortStorage().createMasterPort(output, {.layer_clauses = {{.layer = metal,
      .geometry = {.rects = {{10, 30, 20, 40}}}}}}));
  const auto placed = nets.createInstance({.name = "placed", .master = master, .origin = {200, 200},
                                           .placement_status = DesignPlacementStatus::kPlaced});
  ASSERT_TRUE(nets.createInstance({.name = "unplaced", .master = master}));
  nets.connect(nets.findInstanceTerm(placed, output), signal);
  const auto supply = nets.createSpecialNet({.name = "VDD", .use = Use::kPower});
  nets.addSpecialNetWildcard(supply, "A");
  const auto terminal = nets.createBlockTerm({.name = "IO"}, {{.flags = DesignBlockPinFlag::kHasPlacement,
      .placement_status = DesignPlacementStatus::kPlaced, .origin = {300, 235},
      .rectangles = {{.layer = metal, .rectangle = {-5, -5, 5, 5}}}}});
  nets.connect(terminal, signal);
  ASSERT_TRUE(nets.createBlockTerm({.name = "UNPLACED"}, {{.rectangles = {{.layer = metal, .rectangle = {230, 230, 240, 240}}}}}));
  EXPECT_EQ(apply({wire("signal", {215, 235}, {300, 235})}).applied_count, 1u);
  reject({wire("signal", {105, 205}, {205, 205})}, kShort);
}

TEST_F(RouteEditServiceTest, PlacedPolygonalBlockPinUsesItsSpecialNetOwnerForContactChecks)
{
  const auto supply = nets.createSpecialNet({.name = "VDD", .use = Use::kPower});
  const auto terminal = nets.createBlockTerm({.name = "PAD"}, {{.flags = DesignBlockPinFlag::kHasPlacement,
      .placement_status = DesignPlacementStatus::kPlaced, .origin = {400, 400},
      .polygons = {{.layer = TechLayerId{m1.entity()}, .points = {{0, 0}, {10, 0}, {10, 10}, {0, 10}}}}}});
  nets.connect(terminal, signal);
  nets.connect(terminal, supply);
  reject({wire("signal", {350, 405}, {450, 405})}, kShort);
}

TEST_F(RouteEditServiceTest, MovingLocalViaArrayPreservesSpacingAndAvoidsMetalBetweenPlacements)
{
  const auto local = routing.createVia({.name = "LOCAL", .rectangles = {{TechLayerId{m1.entity()}, {-4, -4, 4, 4}},
      {TechLayerId{cut1.entity()}, {-1, -1, 1, 1}}, {TechLayerId{m2.entity()}, {-5, -5, 5, 5}}}});
  const auto supply = nets.createSpecialNet({.name = "VDD", .use = Use::kPower});
  const auto owner = routing.createWire({.net = supply});
  const DesignWireVia array{.design_via = local, .flags = DesignWireViaFlag::kHasArray, .columns = 2, .step_x = 100};
  const auto id = routing.createShape(owner, {.layer = m1, .flags = DesignWirePathFlag::kHasWidth,
                                             .geometry = DesignRouteVia{{{300, 300}}, array, m2}}, DesignRouteShapeAttributes{});
  addWire(signal, {380, 370}, {420, 370});
  apply({{.kind = Kind::kMoveVia, .special = true, .shape_id = id, .delta = Point{50, 70}}});
  EXPECT_EQ(placedVia(id).origin.position, (Point{350, 370}));
  EXPECT_EQ(placedVia(id).via.step_x, 100);
  EXPECT_EQ(routing.shapeBoundingBox(id), (Rect{345, 365, 455, 375}));
}

}  // namespace
}  // namespace eccdb
