// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "binary/BinaryDatabaseExporter.h"
#include "binary/BinaryDatabaseImporter.h"
#include "binary/v3/BinaryV3Archive.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "design/DesignStore.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechImporter.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

class TemporaryFile
{
 public:
  TemporaryFile(std::string_view stem, std::string_view extension, std::string_view contents = {})
  {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    _path = std::filesystem::temp_directory_path()
            / ("eccdb-unified-geometry-" + std::string(stem) + '-' + std::to_string(nonce) + std::string(extension));
    if (!contents.empty()) {
      std::ofstream output(_path, std::ios::binary);
      output << contents;
      if (!output) {
        throw std::runtime_error("failed to create geometry persistence fixture");
      }
    }
  }

  ~TemporaryFile()
  {
    std::error_code error;
    std::filesystem::remove(_path, error);
  }

  TemporaryFile(const TemporaryFile&) = delete;
  TemporaryFile& operator=(const TemporaryFile&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return _path; }

 private:
  std::filesystem::path _path;
};

constexpr std::string_view kLef = R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.20 ; WIDTH 0.10 ; SPACING 0.10 ; END M1
LAYER V1 TYPE CUT ; SPACING 0.10 ; END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.20 ; WIDTH 0.10 ; SPACING 0.10 ; END M2
VIA VIA12 DEFAULT
  LAYER M1 ; RECT -0.08 -0.08 0.08 0.08 ;
  LAYER V1 ; RECT -0.04 -0.04 0.04 0.04 ;
  LAYER M2 ; RECT -0.08 -0.08 0.08 0.08 ;
END VIA12
SITE CORE CLASS CORE ; SYMMETRY X Y ; SIZE 0.20 BY 0.40 ; END CORE
MACRO INVX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.20 BY 0.40 ; SYMMETRY X Y ; SITE CORE ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.00 0.10 0.05 0.20 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.15 0.10 0.20 0.20 ; END END Y
END INVX1
END LIBRARY
)LEF";

constexpr std::string_view kDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN geometry_edit_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
COMPONENTS 1 ;
- u1 INVX1 + PLACED ( 200 200 ) N ;
END COMPONENTS
PINS 1 ;
- IN + NET sig + DIRECTION INPUT + USE SIGNAL
  + LAYER M1 ( -25 -25 ) ( 25 25 ) + FIXED ( 0 200 ) N ;
END PINS
SPECIALNETS 1 ;
- VDD ( u1 Y ) + USE POWER
  + ROUTED M2 40 + SHAPE STRIPE ( 200 200 ) ( 200 600 ) VIA12 ;
END SPECIALNETS
NETS 1 ;
- sig ( PIN IN ) ( u1 A ) + USE SIGNAL
  + ROUTED M1 ( 0 200 ) ( 200 200 ) ;
END NETS
END DESIGN
)DEF";

struct ImportedDesign
{
  TemporaryFile lef{"geometry-edit", ".lef", kLef};
  TemporaryFile def{"geometry-edit", ".def", kDef};
  ChipSession session;
  TechStore& technology = session.technology();
  LibraryStore& library = session.library();
  DesignStore& design = session.design();

  ImportedDesign()
  {
    LefTechImporter(technology).import(lef.path());
    LefLibraryImporter(technology, library).import(lef.path());
    DefDesignImporter importer(design);
    importer.import(def.path());
    if (!importer.diagnostics().empty()) {
      throw std::runtime_error("unexpected diagnostic while importing geometry persistence fixture");
    }
  }
};

[[nodiscard]] TechRoutingLayerId routingLayer(const TechStore& technology, std::string_view name)
{
  const auto layer = technology.findLayer(name);
  return layer ? TechRoutingLayerId{layer.entity()} : TechRoutingLayerId{};
}

[[nodiscard]] DesignRouteShapeId firstSegment(const DesignStore& design, DesignNetId net)
{
  const auto& routing = design.routingStorage();
  for (const auto wire : routing.wireIds(net)) {
    for (const auto id : routing.shapeIds(wire)) {
      if (std::holds_alternative<DesignRouteSegment>(routing.shape(id).geometry)) {
        return id;
      }
    }
  }
  return {};
}

[[nodiscard]] DesignRouteShapeId shapeWithWidth(const DesignStore& design, DesignNetId net, int32_t width)
{
  const auto& routing = design.routingStorage();
  for (const auto wire : routing.wireIds(net)) {
    for (const auto id : routing.shapeIds(wire)) {
      const auto* attributes = routing.shapeAttributes(id);
      if (attributes != nullptr && attributes->width == width) {
        return id;
      }
    }
  }
  return {};
}

bool hasNetShape(const DesignStore& design, DesignNetId owner, DesignNetShapeId id)
{
  const auto records = design.routingStorage().netShapes(owner);
  return std::any_of(records.begin(), records.end(), [id](const auto& record) { return record.id == id; });
}

void expectRectangle(const DesignStore& design, DesignNetShapeId id, DesignNetId owner, Rect expected)
{
  const auto records = design.routingStorage().netShapes(owner);
  const auto record = std::find_if(records.begin(), records.end(), [id](const auto& value) { return value.id == id; });
  ASSERT_NE(record, records.end());
  const auto* rectangle = std::get_if<DesignNetRectangle>(&record->shape);
  ASSERT_NE(rectangle, nullptr);
  EXPECT_EQ(rectangle->rectangle, expected);
  EXPECT_EQ(rectangle->mask, 2u);
  EXPECT_EQ(rectangle->shape, "STRIPE");
}

void expectSegmentCenterline(const DesignStore& design, DesignRouteShapeId id, Point begin, Point end)
{
  const auto& shape = design.routingStorage().shape(id);
  const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry);
  ASSERT_NE(segment, nullptr);
  EXPECT_EQ(segment->begin.position, begin);
  EXPECT_EQ(segment->end.position, end);
}

void populateAllOwnerGeometry(ImportedDesign& fixture)
{
  auto& design = fixture.design;
  auto& netlist = design.netlistStorage();
  const auto m1 = routingLayer(fixture.technology, "M1");
  const auto signal = netlist.findRegularNet("sig");
  const auto pin = netlist.findBlockTerm("IN");
  const auto instance = netlist.findInstance("u1");
  if (!m1 || !signal || !pin || !instance) {
    throw std::runtime_error("owner geometry fixture did not resolve imported objects");
  }

  const auto local_via = design.routingStorage().createVia(
      DesignVia{.name = "OWNER_VIA",
                     .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {-4, -4, 4, 4}}},
                     .polygons = {{.layer = TechLayerId{m1.entity()}, .points = {{-3, -3}, {3, -3}, {3, 3}, {-3, 3}}}}});

  const auto block_pin = netlist.blockPins(pin).front();
  const auto& existing_block_pin = netlist.blockPin(block_pin);
  netlist.updateBlockPin(
      block_pin,
      DesignBlockPin{.flags = existing_block_pin.flags,
                          .placement_status = existing_block_pin.placement_status,
                          .origin = existing_block_pin.origin,
                          .orientation = existing_block_pin.orientation,
                          .rectangles = {{.layer = TechLayerId{m1.entity()},
                                          .rectangle = {-25, -25, 25, 25},
                                          .flags = DesignPinShapeFlag::kHasMask,
                                          .mask = 2}},
                          .polygons = {{.layer = TechLayerId{m1.entity()}, .points = {{30, 0}, {50, 0}, {50, 20}, {30, 20}}}},
                          .vias = {{.design_via = local_via, .origin = {10, 10}}}});

  static_cast<void>(design.constraintStorage().createRegion(
      DesignRegion{.name = "OWNER_FENCE", .type = DesignRegionType::kFence, .rectangles = {{0, 0, 500, 500}}}));
  auto updated_instance = netlist.instance(instance);
  updated_instance.flags &= ~DesignInstanceFlag::kHasRegion;
  updated_instance.flags |= DesignInstanceFlag::kHasRegionBounds;
  updated_instance.region = {};
  const std::array<Rect, 2> region_bounds{{{20, 30, 60, 80}, {100, 120, 180, 220}}};
  netlist.updateInstance(instance, std::move(updated_instance), region_bounds);

  static_cast<void>(design.constraintStorage().createBlockage(
      DesignBlockage{.kind = DesignBlockageKind::kRouting,
                          .flags = DesignBlockageFlag::kHasLayer,
                          .layer = TechLayerId{m1.entity()},
                          .geometry = {.rects = {{600, 600, 650, 650}},
                          .polygons = {Polygon{{{700, 700}, {750, 700}, {750, 750}, {700, 750}}}}}}));
  static_cast<void>(design.fillStorage().createFill(
      DesignFill{.layer = TechLayerId{m1.entity()}, .geometry = {.rects = {{800, 800, 850, 850}}}}));
  design.floorplanStorage().setCoreArea(DesignCoreArea{.boundary = {{10, 10}, {1900, 1900}}});
  design.guideStorage().replaceGuides(signal, {{.box = {0, 300, 200, 400}, .layer = m1}});
  design.guideStorage().replaceTrackAssignments(signal, {{.layer = m1, .box = {0, 450, 200, 450}}});
}

enum class InstanceRegionEncoding
{
  kInlineBounds,
  kNamedFenceRegion,
};

void expectAllOwnerGeometry(const DesignStore& design, bool expect_runtime_context, InstanceRegionEncoding region_encoding)
{
  const auto& netlist = design.netlistStorage();
  const auto local_via = design.routingStorage().findVia("OWNER_VIA");
  ASSERT_TRUE(local_via);
  const auto& via = design.routingStorage().via(local_via);
  ASSERT_EQ(via.rectangles.size(), 1u);
  ASSERT_EQ(via.polygons.size(), 1u);
  EXPECT_EQ(via.rectangles.front().rectangle, (Rect{-4, -4, 4, 4}));
  EXPECT_EQ(via.polygons.front().points,
            (std::vector<Point>{{-3, -3}, {3, -3}, {3, 3}, {-3, 3}}));

  const auto pin = netlist.findBlockTerm("IN");
  ASSERT_TRUE(pin);
  const auto block_pin = netlist.blockPins(pin).front();
  const auto& port = netlist.blockPin(block_pin);
  ASSERT_EQ(port.rectangles.size(), 1u);
  ASSERT_EQ(port.polygons.size(), 1u);
  ASSERT_EQ(port.vias.size(), 1u);
  EXPECT_EQ(port.rectangles.front().rectangle, (Rect{-25, -25, 25, 25}));
  EXPECT_EQ(port.polygons.front().points,
            (std::vector<Point>{{30, 0}, {50, 0}, {50, 20}, {30, 20}}));
  EXPECT_EQ(port.vias.front().design_via, local_via);
  EXPECT_EQ(port.vias.front().origin, (Point{10, 10}));

  const auto region = design.constraintStorage().findRegion("OWNER_FENCE");
  ASSERT_TRUE(region);
  const auto& region_value = design.constraintStorage().region(region);
  ASSERT_EQ(region_value.rectangles.size(), 1u);
  EXPECT_EQ(region_value.rectangles, (std::vector<Rect>{{0, 0, 500, 500}}));

  const auto instance = netlist.findInstance("u1");
  ASSERT_TRUE(instance);
  const auto& instance_value = netlist.instance(instance);
  if (region_encoding == InstanceRegionEncoding::kInlineBounds) {
    EXPECT_NE(instance_value.flags & DesignInstanceFlag::kHasRegionBounds, 0u);
    EXPECT_EQ(instance_value.flags & DesignInstanceFlag::kHasRegion, 0u);
    ASSERT_EQ(instance_value.region_bounds.size(), 2u);
    EXPECT_EQ(instance_value.region_bounds, (std::vector<Rect>{{20, 30, 60, 80}, {100, 120, 180, 220}}));
  } else {
    EXPECT_EQ(instance_value.flags & DesignInstanceFlag::kHasRegionBounds, 0u);
    EXPECT_NE(instance_value.flags & DesignInstanceFlag::kHasRegion, 0u);
    ASSERT_TRUE(instance_value.region);
    const auto& normalized_region = design.constraintStorage().region(instance_value.region);
    EXPECT_EQ(normalized_region.type, DesignRegionType::kFence);
    ASSERT_EQ(normalized_region.rectangles.size(), 2u);
    EXPECT_EQ(normalized_region.rectangles, (std::vector<Rect>{{20, 30, 60, 80}, {100, 120, 180, 220}}));
  }

  ASSERT_EQ(design.constraintStorage().blockageCount(), 1u);
  const auto& blockage = design.constraintStorage().blockage(design.constraintStorage().blockages().front());
  ASSERT_EQ(blockage.geometry.rects.size(), 1u);
  ASSERT_EQ(blockage.geometry.polygons.size(), 1u);
  EXPECT_EQ(blockage.geometry.rects, (std::vector<Rect>{{600, 600, 650, 650}}));
  EXPECT_EQ(blockage.geometry.polygons, (std::vector{Polygon{{{700, 700}, {750, 700}, {750, 750}, {700, 750}}}}));

  ASSERT_EQ(design.fillStorage().fillCount(), 1u);
  const auto& fill = design.fillStorage().fill(design.fillStorage().fills().front());
  ASSERT_EQ(fill.geometry.rects.size(), 1u);
  EXPECT_EQ(fill.geometry.rects, (std::vector<Rect>{{800, 800, 850, 850}}));
  const auto die_boundary = design.globalStorage().dieBoundary();
  EXPECT_EQ((std::vector<Point>{die_boundary.begin(), die_boundary.end()}),
            (std::vector<Point>{{0, 0}, {2000, 2000}}));

  if (!expect_runtime_context) {
    return;
  }
  const auto core_boundary = design.floorplanStorage().coreBoundary();
  EXPECT_EQ((std::vector<Point>{core_boundary.begin(), core_boundary.end()}),
            (std::vector<Point>{{10, 10}, {1900, 1900}}));
  const auto signal = netlist.findRegularNet("sig");
  ASSERT_TRUE(signal);
  const auto guides = design.guideStorage().guides(signal);
  ASSERT_EQ(guides.size(), 1u);
  EXPECT_EQ(guides.front().box, (Rect{0, 300, 200, 400}));
  const auto assignments = design.guideStorage().trackAssignments(signal);
  ASSERT_EQ(assignments.size(), 1u);
  EXPECT_EQ(assignments.front().box, (Rect{0, 450, 200, 450}));
}

struct EditedGeometry
{
  DesignRouteShapeId moved_route;
  DesignNetShapeId special_rectangle;
  DesignNetShapeId removed_polygon;
  DesignRouteShapeId special_width_shape;
};

[[nodiscard]] EditedGeometry editImportedGeometry(ImportedDesign& fixture)
{
  const auto signal = fixture.design.netlistStorage().findRegularNet("sig");
  const auto special = fixture.design.netlistStorage().findSpecialNet("VDD");
  const auto m1 = routingLayer(fixture.technology, "M1");
  if (!signal || !special || !m1) {
    throw std::runtime_error("geometry persistence fixture did not resolve imported objects");
  }

  const auto moved_route = firstSegment(fixture.design, signal);
  const auto special_width_shape = shapeWithWidth(fixture.design, special, 40);
  if (!moved_route || !special_width_shape) {
    throw std::runtime_error("geometry persistence fixture did not import routed Shapes");
  }

  auto& routing = fixture.design.routingStorage();
  auto route = routing.shape(moved_route);
  auto& segment = std::get<DesignRouteSegment>(route.geometry);
  segment.begin.position.x += 25;
  segment.begin.position.y -= 10;
  segment.end.position.x += 25;
  segment.end.position.y -= 10;
  routing.updateShape(moved_route, std::move(route));

  const auto special_rectangle = fixture.design.routingStorage().appendNetShape(
      special, DesignNetRectangle{.layer = m1,
                                   .rectangle = {50, 60, 90, 100},
                                   .route_status = DesignWireStatus::kRouted,
                                   .flags = DesignNetGeometryFlag::kHasMask | DesignNetGeometryFlag::kHasShape,
                                   .mask = 2,
                                   .shape = "STRIPE"});

  const auto removed_polygon = fixture.design.routingStorage().appendNetShape(
      special, DesignNetPolygon{.layer = m1,
                                 .points = {{300, 300}, {340, 300}, {340, 340}, {300, 340}},
                                 .route_status = DesignWireStatus::kRouted});
  if (!routing.destroyNetShape(special, removed_polygon)) {
    throw std::runtime_error("failed to remove editable SPECIALNET polygon");
  }
  return {.moved_route = moved_route,
          .special_rectangle = special_rectangle,
          .removed_polygon = removed_polygon,
          .special_width_shape = special_width_shape};
}

TEST(GeometryPersistenceTest, BinarySnapshotPreservesEditedCanonicalEntitiesAndRelations)
{
  ImportedDesign fixture;
  const auto edits = editImportedGeometry(fixture);
  const auto signal = fixture.design.netlistStorage().findRegularNet("sig");
  const auto special = fixture.design.netlistStorage().findSpecialNet("VDD");
  // M1 has DEF/LEF default width 100, so this is the metal bbox rather than
  // the moved segment centerline.
  const Rect moved_bounds{-25, 140, 275, 240};

  ASSERT_TRUE(signal);
  ASSERT_TRUE(special);
  ASSERT_FALSE(hasNetShape(fixture.design, special, edits.removed_polygon));
  EXPECT_EQ(fixture.design.routingStorage().shapeBoundingBox(edits.moved_route), moved_bounds);
  expectSegmentCenterline(fixture.design, edits.moved_route, {25, 190}, {225, 190});
  expectRectangle(fixture.design, edits.special_rectangle, special, Rect{50, 60, 90, 100});

  const TemporaryFile archive{"geometry-snapshot", ".edb"};
  BinaryDatabaseExporter::saveDesign(archive.path(), fixture.design);
  auto restored = BinaryDatabaseImporter::loadDesign(archive.path(), fixture.technology, fixture.library);

  const auto restored_signal = restored->netlistStorage().findRegularNet("sig");
  const auto restored_special = restored->netlistStorage().findSpecialNet("VDD");
  ASSERT_TRUE(restored_signal);
  ASSERT_TRUE(restored_special);
  EXPECT_EQ(restored_signal, signal);
  EXPECT_EQ(restored_special, special);
  EXPECT_TRUE(restored->routingStorage().contains(edits.moved_route));
  EXPECT_FALSE(hasNetShape(*restored, restored_special, edits.removed_polygon));
  EXPECT_EQ(restored->routingStorage().shapeBoundingBox(edits.moved_route), moved_bounds);
  expectSegmentCenterline(*restored, edits.moved_route, {25, 190}, {225, 190});
  const auto restored_route_wire = restored->routingStorage().shape(edits.moved_route).wire;
  EXPECT_EQ(restored_route_wire, fixture.design.routingStorage().shape(edits.moved_route).wire);
  const auto& restored_route_ids = restored->routingStorage().shapeIds(restored_route_wire);
  EXPECT_NE(std::find(restored_route_ids.begin(), restored_route_ids.end(), edits.moved_route), restored_route_ids.end());
  const auto* width_attributes = restored->routingStorage().shapeAttributes(edits.special_width_shape);
  ASSERT_NE(width_attributes, nullptr);
  EXPECT_EQ(width_attributes->width, 40);

  const auto* relation = restored->routingStorage().netGeometry(restored_special);
  ASSERT_NE(relation, nullptr);
  ASSERT_EQ(relation->shapes.size(), 1u);
  EXPECT_EQ(relation->shapes.front().id, edits.special_rectangle);
  expectRectangle(*restored, edits.special_rectangle, restored_special, Rect{50, 60, 90, 100});
  EXPECT_NO_THROW(restored->routingStorage().validateRestoredRoutingState());
}

TEST(GeometryPersistenceTest, BinarySnapshotPreservesAllOwnerGeometryPayloads)
{
  ImportedDesign fixture;
  populateAllOwnerGeometry(fixture);
  expectAllOwnerGeometry(fixture.design, true, InstanceRegionEncoding::kInlineBounds);

  const TemporaryFile tech_archive{"all-owner-technology", ".edb"};
  const TemporaryFile library_archive{"all-owner-library", ".edb"};
  const TemporaryFile archive{"all-owner-geometry", ".edb"};
  BinaryDatabaseExporter::saveTech(tech_archive.path(), fixture.technology);
  BinaryDatabaseExporter::saveLibrary(library_archive.path(), fixture.library);
  BinaryDatabaseExporter::saveDesign(archive.path(), fixture.design);
  const auto restored_tech = BinaryDatabaseImporter::loadTech(tech_archive.path());
  const auto restored_library = BinaryDatabaseImporter::loadLibrary(library_archive.path(), *restored_tech);
  auto restored = BinaryDatabaseImporter::loadDesign(archive.path(), *restored_tech, *restored_library);

  expectAllOwnerGeometry(*restored, true, InstanceRegionEncoding::kInlineBounds);
  EXPECT_EQ(restored->constraintStorage().findRegion("OWNER_FENCE"), fixture.design.constraintStorage().findRegion("OWNER_FENCE"));
  EXPECT_EQ(restored->constraintStorage().blockages(), fixture.design.constraintStorage().blockages());
  EXPECT_EQ(restored->fillStorage().fills(), fixture.design.fillStorage().fills());
  EXPECT_NO_THROW(restored->routingStorage().validateRestoredRoutingState());
}

TEST(GeometryPersistenceTest, BinaryV3PreservesOwnerValuesInBundleAndDependentDesign)
{
  using namespace binary_v3;
  ImportedDesign fixture;
  populateAllOwnerGeometry(fixture);
  const TemporaryFile tech_archive{"all-owner-v3-tech", ".edb"};
  const TemporaryFile library_archive{"all-owner-v3-library", ".edb"};
  const TemporaryFile design_archive{"all-owner-v3-design", ".edb"};
  const TemporaryFile bundle_archive{"all-owner-v3-bundle", ".edb"};
  BinaryV3Archive::save(tech_archive.path(), fixture.session, BinaryDomainKind::kTech, {BinaryCodec::kNone});
  BinaryV3Archive::save(library_archive.path(), fixture.session, BinaryDomainKind::kLib, {BinaryCodec::kNone});
  BinaryV3Archive::save(design_archive.path(), fixture.session, BinaryDomainKind::kDesign, {BinaryCodec::kNone});
  BinaryV3Archive::save(bundle_archive.path(), fixture.session, BinaryDomainKind::kBundle, {BinaryCodec::kNone});
  const auto bundle = BinaryV3Archive::load(bundle_archive.path());
  const auto dependent = BinaryV3Archive::load(design_archive.path(), {tech_archive.path(), library_archive.path()});
  const auto clone = BinaryV3Archive::clone(fixture.session);
  for (const auto* session : {bundle.get(), dependent.get(), clone.get()}) {
    expectAllOwnerGeometry(session->design(), true, InstanceRegionEncoding::kInlineBounds);
    EXPECT_EQ(session->design().constraintStorage().findRegion("OWNER_FENCE"),
              fixture.design.constraintStorage().findRegion("OWNER_FENCE"));
    EXPECT_EQ(session->design().constraintStorage().blockages(), fixture.design.constraintStorage().blockages());
    EXPECT_EQ(session->design().fillStorage().fills(), fixture.design.fillStorage().fills());
    EXPECT_NO_THROW(session->design().routingStorage().validateRestoredRoutingState());
  }
}

TEST(GeometryPersistenceTest, DefRoundTripRebuildsEditedCanonicalGeometryAndRouteWidth)
{
  ImportedDesign fixture;
  static_cast<void>(editImportedGeometry(fixture));
  const TemporaryFile exported{"geometry-roundtrip", ".def", DefDesignExporter(fixture.design).exportText()};

  DesignStore reimported{fixture.technology.techRegistry(), fixture.library.libraryRegistry()};
  DefDesignImporter importer(reimported);
  importer.import(exported.path());
  ASSERT_TRUE(importer.diagnostics().empty());

  const auto signal = reimported.netlistStorage().findRegularNet("sig");
  const auto special = reimported.netlistStorage().findSpecialNet("VDD");
  ASSERT_TRUE(signal);
  ASSERT_TRUE(special);

  const auto segment = firstSegment(reimported, signal);
  ASSERT_TRUE(segment);
  EXPECT_EQ(reimported.routingStorage().shapeBoundingBox(segment), (Rect{-25, 140, 275, 240}));
  expectSegmentCenterline(reimported, segment, {25, 190}, {225, 190});

  const auto width_shape = shapeWithWidth(reimported, special, 40);
  ASSERT_TRUE(width_shape);
  ASSERT_NE(reimported.routingStorage().shapeAttributes(width_shape), nullptr);
  EXPECT_EQ(reimported.routingStorage().shapeAttributes(width_shape)->width, 40);

  const auto* relation = reimported.routingStorage().netGeometry(special);
  ASSERT_NE(relation, nullptr);
  ASSERT_EQ(relation->shapes.size(), 1u);
  const auto rectangle = relation->shapes.front().id;
  expectRectangle(reimported, rectangle, special, Rect{50, 60, 90, 100});
}

TEST(GeometryPersistenceTest, SpecialNetSerialIsNotReusedAfterClearAndNativeOrV3Reopen)
{
  ImportedDesign fixture;
  const auto net = fixture.design.netlistStorage().findSpecialNet("VDD");
  const auto layer = routingLayer(fixture.technology, "M1");
  const auto stale = fixture.design.routingStorage().appendNetShape(
      net, DesignNetRectangle{.layer = layer, .rectangle = {10, 10, 20, 20}});
  fixture.design.routingStorage().clearNetGeometry(net);
  EXPECT_TRUE(fixture.design.routingStorage().netShapes(net).empty());
  const TemporaryFile native{"cleared-special-net", ".edb"};
  const TemporaryFile v3{"cleared-special-net-v3", ".edb"};
  BinaryDatabaseExporter::saveDesign(native.path(), fixture.design);
  binary_v3::BinaryV3Archive::save(v3.path(), fixture.session);
  const auto check = [&](DesignStore& restored) {
    EXPECT_EQ(restored.netlistStorage().findSpecialNet("VDD"), net);
    EXPECT_TRUE(restored.routingStorage().netShapes(net).empty());
    const auto current = restored.routingStorage().appendNetShape(
        net, DesignNetRectangle{.layer = layer, .rectangle = {30, 40, 50, 60}});
    EXPECT_GT(current.value, stale.value);
    const auto epoch = restored.routingStorage().geometryEpoch();
    EXPECT_FALSE(restored.routingStorage().destroyNetShape(net, stale));
    EXPECT_EQ(restored.routingStorage().geometryEpoch(), epoch);
    ASSERT_EQ(restored.routingStorage().netShapes(net).size(), 1u);
    EXPECT_EQ(restored.routingStorage().netShapes(net).front().id, current);
    EXPECT_EQ(std::get<DesignNetRectangle>(restored.routingStorage().netShapes(net).front().shape).rectangle,
              (Rect{30, 40, 50, 60}));
  };
  const auto restored = BinaryDatabaseImporter::loadDesign(native.path(), fixture.technology, fixture.library);
  check(*restored);
  const auto session = binary_v3::BinaryV3Archive::load(v3.path());
  check(session->design());
}

TEST(GeometryPersistenceTest, DefRoundTripRebuildsAllDefOwnerGeometryPayloads)
{
  ImportedDesign fixture;
  populateAllOwnerGeometry(fixture);
  const TemporaryFile exported{"all-owner-geometry", ".def", DefDesignExporter(fixture.design).exportText()};

  DesignStore reimported{fixture.technology.techRegistry(), fixture.library.libraryRegistry()};
  DefDesignImporter importer(reimported);
  importer.import(exported.path());
  ASSERT_TRUE(importer.diagnostics().empty());

  expectAllOwnerGeometry(reimported, false, InstanceRegionEncoding::kNamedFenceRegion);
}

}  // namespace
}  // namespace eccdb
