// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <fstream>
#include <limits>
#include <sstream>

#include "antenna/AntennaService.h"
#include "connectivity/ConnectivityService.h"
#include "instance/InstanceService.h"
#include "lef/AbstractLefExporter.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechExporter.h"
#include "lef/LefTechImporter.h"
#include "session/ChipSession.h"

namespace eccdb {
namespace {

TechRoutingLayerId initTechnology(TechStore& tech)
{
  tech.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  return tech.createRoutingLayer({.name = "M1"}, {.flags = TechRoutingLayerFlag::kHasWidth,
                                                  .direction = TechRoutingDirection::kHorizontal,
                                                  .pitch_form = TechRoutingAxisValueForm::kBothXY,
                                                  .width = 100,
                                                  .pitch_x = 200,
                                                  .pitch_y = 200});
}

TEST(AbstractLefExporterTest, ReimportsPlacedPortAndRoutingObstructionInDieCoordinates)
{
  ChipSession session;
  auto& tech = session.technology();
  auto& design = session.design();
  const auto routing = initTechnology(tech);
  const TechLayerId layer{routing.entity()};
  design.globalStorage().setInfo({.name = "hardened_block", .database_units_per_micron = 2000});
  design.globalStorage().setDieArea({.boundary = {{200, 400}, {4200, 6400}}});
  static_cast<void>(
      design.netlistStorage().createBlockTerm({.name = "IN", .direction = DesignBlockTermDirection::kInput, .use = DesignSignalUse::kClock},
                                          {{.flags = DesignBlockPinFlag::kHasPlacement,
                                            .placement_status = DesignPlacementStatus::kFixed,
                                            .origin = {400, 800},
                                            .orientation = DesignOrientation::kW,
                                            .rectangles = {{.layer = layer, .rectangle = {0, 0, 200, 100}}}}}));
  static_cast<void>(design.constraintStorage().createBlockage({.kind = DesignBlockageKind::kRouting,
                                                               .flags = DesignBlockageFlag::kHasLayer,
                                                               .layer = TechLayerId{routing.entity()},
                                                               .geometry = {.rects = {{800, 1200, 1400, 1800}}}}));

  const auto cut = tech.createCutLayer({.name = "V1"});
  static_cast<void>(design.constraintStorage().createBlockage({.kind = DesignBlockageKind::kRouting,
                                                               .flags = DesignBlockageFlag::kHasLayer,
                                                               .layer = TechLayerId{cut.entity()},
                                                               .geometry = {.rects = {{900, 1300, 1100, 1600}}}}));

  const auto path = std::filesystem::path(testing::TempDir()) / "eccdb-wp06b1-abstract.lef";
  AbstractLefExporter::write(path, tech, session.library(), design);
  LibraryStore library(tech.techRegistry());
  LefLibraryImporter(tech, library).import(path);
  std::filesystem::remove(path);

  const auto& masters = library.cellMasterStorage();
  const auto id = masters.findCellMaster("hardened_block");
  ASSERT_TRUE(id);
  const auto& macro = masters.cellMaster(id);
  EXPECT_EQ(macro.type, LibraryCellMasterType::kBlock);
  EXPECT_EQ(macro.width, 2000u);
  EXPECT_EQ(macro.height, 3000u);
  ASSERT_EQ(macro.terms.size(), 1u);
  const auto& pin = library.masterTermStorage().masterTerm(macro.terms.front());
  EXPECT_EQ(pin.direction, LibraryMasterTermDirection::kInput);
  EXPECT_EQ(pin.use, LibraryMasterTermUse::kClock);
  ASSERT_EQ(pin.ports.size(), 1u);
  const auto& port = library.masterPortStorage().masterPort(pin.ports.front());
  ASSERT_EQ(port.layer_clauses.size(), 1u);
  ASSERT_EQ(port.layer_clauses.front().geometry.rects.size(), 1u);
  EXPECT_EQ(port.layer_clauses.front().geometry.rects.front(), (Rect{50, 200, 100, 300}));
  ASSERT_TRUE(masters.hasObs(id));
  ASSERT_EQ(masters.obs(id).layer_clauses.size(), 1u);
  EXPECT_EQ(masters.obs(id).layer_clauses.front().layer, layer);
}

TEST(AbstractLefExporterTest, ReimportsSupplyStripesAndObstructionsWithoutBlockingSignalPorts)
{
  ChipSession session;
  auto& tech = session.technology();
  auto& design = session.design();
  const auto m1 = initTechnology(tech);
  const auto m2 = tech.createRoutingLayer({.name = "M2"}, {.direction = TechRoutingDirection::kVertical});
  const auto m3 = tech.createRoutingLayer({.name = "M3"}, {.direction = TechRoutingDirection::kHorizontal});
  design.globalStorage().setInfo({.name = "macro", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{100, 200}, {1100, 1200}}});
  auto& nets = design.netlistStorage();
  auto& routes = design.routingStorage();
  const auto power = nets.createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower});
  const auto ground = nets.createSpecialNet({.name = "VSS", .use = DesignSignalUse::kGround});
  const auto clock = nets.createSpecialNet({.name = "clock", .use = DesignSignalUse::kClock});
  static_cast<void>(routes.appendNetShape(power, DesignNetRectangle{.layer = m1, .rectangle = {100, 300, 1100, 400}}));
  static_cast<void>(routes.appendNetShape(ground, DesignNetRectangle{.layer = m2, .rectangle = {800, 200, 900, 1200}}));
  static_cast<void>(routes.appendNetShape(clock, DesignNetRectangle{.layer = m3, .rectangle = {100, 900, 1100, 1000}}));
  const auto wire = routes.createWire({.net = power, .status = DesignWireStatus::kFixed});
  static_cast<void>(
      routes.createShape(wire,
                         {.wire = wire,
                          .layer = m2,
                          .flags = DesignWirePathFlag::kHasWidth,
                          .geometry = DesignRouteSegment{.begin = {.position = {300, 1200}}, .end = {.position = {300, 200}}}},
                         DesignRouteShapeAttributes{.width = 100}));
  static_cast<void>(nets.createBlockTerm({.name = "signal", .direction = DesignBlockTermDirection::kInput, .use = DesignSignalUse::kSignal},
                                         {{.flags = DesignBlockPinFlag::kHasPlacement,
                                           .placement_status = DesignPlacementStatus::kFixed,
                                           .origin = {100, 200},
                                           .orientation = DesignOrientation::kN,
                                           .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {0, 0, 100, 100}}}}}));
  const auto path = std::filesystem::path(testing::TempDir()) / "eccdb-abstract-supply.lef";
  AbstractLefExporter::write(path, tech, session.library(), design);
  LibraryStore imported(tech.techRegistry());
  LefLibraryImporter(tech, imported).import(path);
  std::filesystem::remove(path);
  const auto& cells = imported.cellMasterStorage();
  const auto id = cells.findCellMaster("macro");
  ASSERT_TRUE(id);
  ASSERT_EQ(cells.cellMaster(id).terms.size(), 3u);
  for (const auto term_id : cells.cellMaster(id).terms) {
    const auto& term = imported.masterTermStorage().masterTerm(term_id);
    if (term.name == "signal") {
      continue;
    }
    const bool vdd = term.name == "vdd_stripe_generate";
    EXPECT_TRUE(vdd || term.name == "vss_stripe_generate");
    EXPECT_EQ(term.direction, LibraryMasterTermDirection::kInOut);
    EXPECT_EQ(term.use, vdd ? LibraryMasterTermUse::kPower : LibraryMasterTermUse::kGround);
    ASSERT_EQ(term.ports.size(), 1u);
    const auto& clauses = imported.masterPortStorage().masterPort(term.ports.front()).layer_clauses;
    ASSERT_EQ(clauses.size(), 1u);
    EXPECT_EQ(clauses.front().layer, TechLayerId{m2.entity()});
    ASSERT_EQ(clauses.front().geometry.rects.size(), 1u);
    EXPECT_EQ(clauses.front().geometry.rects.front(), (vdd ? Rect{150, 0, 250, 1000} : Rect{700, 0, 800, 1000}));
  }
  ASSERT_TRUE(cells.hasObs(id));
  int64_t area1 = 0;
  int64_t area2 = 0;
  for (const auto& clause : cells.obs(id).layer_clauses) {
    const bool first = clause.layer == TechLayerId{m1.entity()};
    EXPECT_TRUE(first || clause.layer == TechLayerId{m2.entity()});
    for (const auto rect : clause.geometry.rects) {
      (first ? area1 : area2) += rect.area();
      if (first) {
        EXPECT_TRUE(rect.ll_x >= 100 || rect.ll_y >= 100);
      } else {
        EXPECT_TRUE(rect.ur_x <= 150 || (rect.ll_x >= 250 && rect.ur_x <= 700) || rect.ll_x >= 800);
      }
    }
  }
  EXPECT_EQ(area1, 990000);
  EXPECT_EQ(area2, 800000);
}

TEST(AbstractLefExporterTest, PreservesExistingSupplyPortAndSeparatesDomainsWithCollidingNames)
{
  ChipSession session;
  const auto m1 = initTechnology(session.technology());
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "island", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
  auto& nets = design.netlistStorage();
  auto& routes = design.routingStorage();
  const auto first = nets.createSpecialNet({.name = "A/B", .use = DesignSignalUse::kPower});
  const auto second = nets.createSpecialNet({.name = "A_B", .use = DesignSignalUse::kPower});
  const auto ground = nets.createSpecialNet({.name = "GND", .use = DesignSignalUse::kGround});
  const auto vss = nets.createBlockTerm({.name = "gnd_pad", .direction = DesignBlockTermDirection::kInOut, .use = DesignSignalUse::kGround},
                                        {{.flags = DesignBlockPinFlag::kHasPlacement,
                                          .placement_status = DesignPlacementStatus::kFixed,
                                          .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {100, 600, 200, 700}}}}});
  nets.connect(vss, ground);
  static_cast<void>(nets.createBlockTerm({.name = "vdd_stripe_generate_A_B", .use = DesignSignalUse::kSignal}));
  static_cast<void>(routes.appendNetShape(second, DesignNetRectangle{.layer = m1, .rectangle = {0, 300, 1000, 400}}));
  static_cast<void>(routes.appendNetShape(first, DesignNetRectangle{.layer = m1, .rectangle = {-100, 100, 1100, 200}}));
  static_cast<void>(routes.appendNetShape(ground, DesignNetRectangle{.layer = m1, .rectangle = {0, 600, 1000, 700}}));
  std::ostringstream output;
  AbstractLefExporter::write(output, session.technology(), session.library(), design);
  const auto text = output.str();
  EXPECT_NE(text.find("  PIN gnd_pad\n"), std::string::npos);
  EXPECT_EQ(text.find("  PIN vss_stripe_generate"), std::string::npos);
  const auto first_pin = text.find("  PIN vdd_stripe_generate_A_B_1\n");
  const auto second_pin = text.find("  PIN vdd_stripe_generate_A_B_2\n");
  ASSERT_NE(first_pin, std::string::npos);
  ASSERT_NE(second_pin, std::string::npos);
  EXPECT_LT(text.find("RECT 0 0.1 1 0.2 ;", first_pin), second_pin);
  EXPECT_LT(text.find("RECT 0 0.3 1 0.4 ;", second_pin), text.find("  OBS\n"));
}

TEST(AbstractLefExporterTest, AssignsStripesToTheFirstMatchingUnplacedSupplyPinByName)
{
  ChipSession session;
  const auto metal = initTechnology(session.technology());
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "island", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
  auto& nets = design.netlistStorage();
  const auto supply = nets.createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower});
  const auto regular = nets.createBlockTerm({.name = "A_SENSE", .use = DesignSignalUse::kSignal});
  nets.connect(regular, supply);
  for (const auto* name : {"Z_PAD", "B_PAD", "M_PAD"}) {
    const auto term = nets.createBlockTerm({.name = name, .use = DesignSignalUse::kPower},
                                            {{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                                              .placement_status = DesignPlacementStatus::kUnplaced,
                                              .rectangles = {{.layer = TechLayerId{metal.entity()}, .rectangle = {0, 0, 10, 10}}}},
                                             {.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                                              .placement_status = DesignPlacementStatus::kFixed}});
    nets.connect(term, supply);
  }
  static_cast<void>(design.routingStorage().appendNetShape(supply, DesignNetRectangle{.layer = metal, .rectangle = {0, 200, 1000, 300}}));
  std::ostringstream output;
  AbstractLefExporter::write(output, session.technology(), session.library(), design);
  const auto text = output.str();
  EXPECT_NE(text.find("PIN B_PAD\n    DIRECTION INOUT ;\n    USE POWER ;\n    PORT\n      LAYER M1 ;\n      RECT 0 0.2 1 0.3 ;"),
            std::string::npos);
  EXPECT_NE(text.find("PIN M_PAD\n    USE POWER ;\n  END M_PAD"), std::string::npos);
  EXPECT_NE(text.find("PIN Z_PAD\n    USE POWER ;\n  END Z_PAD"), std::string::npos);
  EXPECT_EQ(text.find("vdd_stripe_generate"), std::string::npos);
}

TEST(AbstractLefExporterTest, NormalizesDomainNamesAndLimitsObstructionsToTheSupplyLayerInterval)
{
  ChipSession session;
  auto& tech = session.technology();
  initTechnology(tech);
  const auto cut = tech.createCutLayer({.name = "V1"});
  const auto middle = tech.createRoutingLayer({.name = "M2"}, {.direction = TechRoutingDirection::kVertical});
  static_cast<void>(tech.createRoutingLayer({.name = "M3"}, {.direction = TechRoutingDirection::kHorizontal}));
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "domains", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
  auto& nets = design.netlistStorage();
  auto& routes = design.routingStorage();
  const auto left = nets.createSpecialNet({.name = "A0:z{9", .use = DesignSignalUse::kGround});
  const auto right = nets.createSpecialNet({.name = "Z9/a_0", .use = DesignSignalUse::kGround});
  static_cast<void>(routes.appendNetShape(left, DesignNetRectangle{.layer = middle, .rectangle = {0, 0, 200, 1000}}));
  static_cast<void>(routes.appendNetShape(right, DesignNetRectangle{.layer = middle, .rectangle = {800, 0, 1000, 1000}}));
  const TechLayerId cut_layer{cut.entity()};
  static_cast<void>(nets.createBlockTerm({.name = "SENSE"}, {{.flags = DesignBlockPinFlag::kHasPlacement,
                                                             .placement_status = DesignPlacementStatus::kFixed,
                                                             .rectangles = {{.layer = cut_layer, .rectangle = {300, 20, 350, 90}}},
                                                             .polygons = {{.layer = cut_layer, .points = {{400, 20}, {420, 20}, {420, 50}}}}}}));
  std::ostringstream output;
  AbstractLefExporter::write(output, tech, session.library(), design);
  const auto text = output.str();
  EXPECT_NE(text.find("PIN vss_stripe_generate_A0_z_9\n"), std::string::npos);
  EXPECT_NE(text.find("PIN vss_stripe_generate_Z9_a_0\n"), std::string::npos);
  EXPECT_NE(text.find("  OBS\n      LAYER M2 ;\n      RECT 0.2 0 0.8 1 ;\n  END\n"), std::string::npos);
}

TEST(AbstractLefExporterTest, RejectsDiagonalSupplyEdgesAndRecoversWithManhattanSegments)
{
  ChipSession session;
  const auto metal = initTechnology(session.technology());
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "block", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
  auto& routes = design.routingStorage();
  const auto supply = design.netlistStorage().createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower});
  const auto emit = [&] {
    std::ostringstream output;
    AbstractLefExporter::write(output, session.technology(), session.library(), design);
    return output.str();
  };
  const auto triangle = routes.appendNetShape(supply, DesignNetPolygon{.layer = metal, .points = {{100, 100}, {300, 100}, {300, 300}}});
  EXPECT_THROW(emit(), std::invalid_argument);
  ASSERT_TRUE(routes.destroyNetShape(supply, triangle));
  const auto wire = routes.createWire({.net = supply});
  const auto segment = [&](Point end) {
    return routes.createShape(wire, {.layer = metal,
                                     .flags = DesignWirePathFlag::kHasWidth,
                                     .geometry = DesignRouteSegment{.begin = {.position = {100, 100}}, .end = {.position = end}}},
                              DesignRouteShapeAttributes{.width = 100});
  };
  const auto diagonal = segment({300, 300});
  EXPECT_THROW(emit(), std::invalid_argument);
  ASSERT_TRUE(routes.destroyShape(diagonal));
  static_cast<void>(segment({900, 100}));
  static_cast<void>(routes.createShape(wire, {.layer = metal,
                                             .flags = DesignWirePathFlag::kHasWidth,
                                             .geometry = DesignRoutePoint{.point = {.position = {600, 600}}}},
                                      DesignRouteShapeAttributes{.width = 100}));
  EXPECT_NE(emit().find("RECT 0.1 0.05 0.9 0.15 ;"), std::string::npos);
}

TEST(AbstractLefExporterTest, ClipsStripesToNonRectangularDieWithoutObstructingAccess)
{
  ChipSession session;
  const auto m1 = initTechnology(session.technology());
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "corner", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 0}, {1000, 500}, {500, 500}, {500, 1000}, {0, 1000}}});
  auto& nets = design.netlistStorage();
  const auto power = nets.createSpecialNet({.name = "core", .use = DesignSignalUse::kPower});
  const auto supply = nets.createBlockTerm({.name = "PWR", .direction = DesignBlockTermDirection::kInOut, .use = DesignSignalUse::kPower});
  nets.connect(supply, power);
  static_cast<void>(design.routingStorage().appendNetShape(power, DesignNetRectangle{.layer = m1, .rectangle = {0, 600, 1000, 700}}));
  static_cast<void>(design.constraintStorage().createBlockage({.kind = DesignBlockageKind::kRouting,
                                                               .flags = DesignBlockageFlag::kHasLayer,
                                                               .layer = TechLayerId{m1.entity()},
                                                               .geometry = {.rects = {{0, 0, 1000, 1000}}}}));
  std::ostringstream output;
  AbstractLefExporter::write(output, session.technology(), session.library(), design);
  const auto text = output.str();
  EXPECT_LT(text.find("RECT 0 0.6 0.5 0.7 ;"), text.find("  END PWR\n"));
  EXPECT_EQ(text.find("vdd_stripe_generate"), std::string::npos);
  EXPECT_EQ(text.find("RECT 0 0 1 1 ;"), std::string::npos);
  EXPECT_NE(text.find("RECT 0 0.7 0.5 1 ;"), std::string::npos);
}

TEST(AbstractLefExporterTest, IgnoresOffDieSupplyAndUsesShortSideForPatchSpacing)
{
  ChipSession session;
  auto& tech = session.technology();
  const auto m1 = initTechnology(tech);
  static_cast<void>(tech.routingLayerStorage().addPrlSpacingTableRule(
      m1, {.widths = {0, 200}, .parallel_run_lengths = {0, 300}, .cells = {10, 20, 30, 40}}));
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "island", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
  auto& routes = design.routingStorage();
  auto& nets = design.netlistStorage();
  const auto aux = nets.createSpecialNet({.name = "BIAS", .use = DesignSignalUse::kPower});
  static_cast<void>(routes.appendNetShape(aux, DesignNetRectangle{.layer = m1, .rectangle = {1200, 500, 1500, 600}}));
  const auto power = nets.createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower});
  const auto wire = routes.createWire({.net = power});
  static_cast<void>(
      routes.createShape(wire,
                         {.wire = wire,
                          .layer = m1,
                          .flags = DesignWirePathFlag::kHasWidth,
                          .geometry = DesignRoutePatch{.anchor = {.position = {500, 500}}, .rectangle = {200, 450, 800, 550}}},
                         DesignRouteShapeAttributes{.width = 100}));
  std::ostringstream output;
  AbstractLefExporter::write(output, tech, session.library(), design);
  const auto text = output.str();
  EXPECT_NE(text.find("  PIN vdd_stripe_generate\n"), std::string::npos);
  EXPECT_NE(text.find("RECT 0.2 0.45 0.8 0.55 ;"), std::string::npos);
  EXPECT_NE(text.find("RECT 0 0.43 0.19 0.57 ;"), std::string::npos);
  EXPECT_NE(text.find("RECT 0.81 0.43 1 0.57 ;"), std::string::npos);
}

TEST(AbstractLefExporterTest, KeepsObstructionInConcavePortNotchAndSkipsUnplacedGeometry)
{
  ChipSession session;
  const auto m1 = initTechnology(session.technology());
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "block", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
  auto& nets = design.netlistStorage();
  const auto power = nets.createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower});
  static_cast<void>(design.routingStorage().appendNetShape(power, DesignNetRectangle{.layer = m1, .rectangle = {100, 800, 900, 900}}));
  static_cast<void>(nets.createBlockTerm(
      {.name = "IN", .direction = DesignBlockTermDirection::kInput, .use = DesignSignalUse::kSignal},
      {{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
        .placement_status = DesignPlacementStatus::kFixed,
        .polygons = {{.layer = TechLayerId{m1.entity()}, .points = {{0, 0}, {400, 0}, {400, 100}, {100, 100}, {100, 400}, {0, 400}}}}},
       {.flags = DesignBlockPinFlag::kExplicit, .rectangles = {{.layer = TechLayerId{m1.entity()}, .rectangle = {300, 300, 500, 500}}}}}));
  std::ostringstream output;
  AbstractLefExporter::write(output, session.technology(), session.library(), design);
  const auto text = output.str();
  EXPECT_NE(text.find("RECT 0.1 0.1 1 0.4 ;"), std::string::npos);
  EXPECT_EQ(text.find("RECT 0.3 0.3 0.5 0.5 ;"), std::string::npos);
}

TEST(AbstractLefExporterTest, UsesFullWidthAndParallelRunAcrossNotchesOnBothLayerAxes)
{
  ChipSession session;
  auto& tech = session.technology();
  const auto m1 = initTechnology(tech);
  const auto m2 = tech.createRoutingLayer({.name = "M2"}, {.direction = TechRoutingDirection::kVertical});
  for (const auto layer : {m1, m2}) {
    static_cast<void>(tech.routingLayerStorage().addPrlSpacingTableRule(
        layer, {.widths = {0, 200}, .parallel_run_lengths = {0, 300}, .cells = {10, 20, 30, 40}}));
  }
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "corner", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
  const std::vector<Point> notched = {{0, 0}, {500, 0}, {500, 400}, {400, 400}, {400, 500}, {0, 500}};
  auto& nets = design.netlistStorage();
  const auto power = nets.createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower});
  auto& routes = design.routingStorage();
  static_cast<void>(routes.appendNetShape(power, DesignNetRectangle{.layer = m1, .rectangle = {800, 700, 900, 800}}));
  static_cast<void>(routes.appendNetShape(power, DesignNetPolygon{.layer = m2, .points = notched}));
  static_cast<void>(nets.createBlockTerm({.name = "IN", .direction = DesignBlockTermDirection::kInput, .use = DesignSignalUse::kSignal},
                                         {{.flags = DesignBlockPinFlag::kHasPlacement,
                                           .placement_status = DesignPlacementStatus::kFixed,
                                           .polygons = {{.layer = TechLayerId{m1.entity()}, .points = notched}}}}));
  std::ostringstream output;
  AbstractLefExporter::write(output, tech, session.library(), design);
  const auto text = output.str();
  // The 100 DBU steps at the top and right are ends of 400 DBU wide metal.
  // Both edges need the wide/long PRL spacing of 40, not the narrow row's 20.
  EXPECT_NE(text.find("LAYER M1 ;\n      RECT 0 0.54 1 1 ;"), std::string::npos);
  EXPECT_NE(text.find("LAYER M2 ;\n      RECT 0.54 0 1 1 ;"), std::string::npos);
}

class AbstractPinAntennaTest : public testing::Test
{
 protected:
  ChipSession session;
  ConnectivityService connectivity{session.context()};
  AntennaService antennas{session.context()};
  DesignNetId net;
  DesignBlockTermId port;

  void SetUp() override
  {
    initTechnology(session.technology());
    auto& design = session.design();
    design.globalStorage().setInfo({.name = "child", .database_units_per_micron = 1000});
    design.globalStorage().setDieArea({.boundary = {{0, 0}, {10000, 10000}}});
    net = connectivity.createNet({.name = "signal", .use = DesignSignalUse::kSignal, .source = DesignNetSource::kNetlist});
    port = connectivity.createBlockTerm({.name = "IN", .direction = DesignBlockTermDirection::kInput, .use = DesignSignalUse::kSignal});
    connectivity.connect(port, net);
  }

  LibraryMasterTermId addLoad(const std::string& name)
  {
    auto& library = session.library();
    const auto cell = library.cellMasterStorage().createCellMaster({.name = name, .type = LibraryCellMasterType::kCore});
    const auto pin = library.masterTermStorage().createMasterTerm(
        cell, {.name = "A", .direction = LibraryMasterTermDirection::kInput, .use = LibraryMasterTermUse::kSignal});
    const auto instance = InstanceService(session.context()).create({.name = name, .master = cell});
    connectivity.connect(session.design().netlistStorage().findInstanceTerm(instance, pin), net);
    return pin;
  }

  std::string emit()
  {
    std::ostringstream output;
    AbstractLefExporter::write(output, session.technology(), session.library(), session.design());
    return output.str();
  }
};

TEST_F(AbstractPinAntennaTest, EmitsOnlyUnloadedNetlistInputsAndExcludesSupplyPins)
{
  auto& netlist = session.design().netlistStorage();
  auto pin = netlist.blockTerm(port);
  pin.direction = DesignBlockTermDirection::kFeedThru;
  netlist.updateBlockTerm(port, pin);
  EXPECT_NE(emit().find("DIRECTION FEEDTHRU ;"), std::string::npos);
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  pin.direction = DesignBlockTermDirection::kInput;
  for (const auto use : {DesignSignalUse::kGround, DesignSignalUse::kPower}) {
    pin.use = use;
    netlist.updateBlockTerm(port, pin);
    EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  }
  pin.use = DesignSignalUse::kAnalog;
  netlist.updateBlockTerm(port, pin);
  EXPECT_NE(emit().find("ANTENNADIFFAREA 0 ;"), std::string::npos);
  auto properties = netlist.net(net);
  properties.source = DesignNetSource::kNone;
  netlist.updateNet(net, properties);
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  properties.source = DesignNetSource::kNetlist;
  properties.use = DesignSignalUse::kGround;
  netlist.updateNet(net, properties);
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
}

TEST_F(AbstractPinAntennaTest, IgnoresPlacementBlockagesAndReportsFailedWrites)
{
  auto& design = session.design();
  static_cast<void>(design.constraintStorage().createBlockage(
      {.kind = DesignBlockageKind::kPlacement, .geometry = {.rects = {{20, 30, 200, 300}}}}));
  EXPECT_EQ(emit().find("  OBS\n"), std::string::npos);
  std::ostringstream output;
  output.setstate(std::ios::badbit);
  EXPECT_THROW(AbstractLefExporter::write(output, session.technology(), session.library(), design), std::runtime_error);
  EXPECT_THROW(AbstractLefExporter::write(std::filesystem::temp_directory_path(), session.technology(), session.library(), design),
               std::runtime_error);
}

TEST_F(AbstractPinAntennaTest, ExcludesPartialMetalAndRejectsUnknownOxideLayers)
{
  const auto term = addLoad("mixed");
  antennas.setMasterTermAntenna(term, {.values = {{.metric = AntennaMetric::kPartialMetalArea, .value = 0.5}}});
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  antennas.setMasterTermAntenna(term, {.values = {{.metric = AntennaMetric::kPartialMetalArea, .value = 0.5},
                                                  {.metric = AntennaMetric::kDiffArea, .value = 0.25}}});
  EXPECT_NE(emit().find("ANTENNADIFFAREA 0.25 ;"), std::string::npos);
  antennas.setMasterTermAntennaModel(term, {.oxide = "OXIDE2",
                                            .layer_values = {{.metric = AntennaMetric::kGateArea, .layer = "absent", .value = 0.5}}});
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
}

TEST_F(AbstractPinAntennaTest, ReimportsTerminalLoadsByMetricAndLayer)
{
  for (const auto* name : {"a", "b"}) {
    antennas.setMasterTermAntenna(
        addLoad(name),
        {.values = {{.metric = AntennaMetric::kDiffArea, .value = 0.125}},
         .models = {{.oxide = "OXIDE1", .layer_values = {{.metric = AntennaMetric::kGateArea, .layer = "M1", .value = 0.25}}}}});
  }
  const auto path = std::filesystem::path(testing::TempDir()) / "eccdb-abstract-antenna.lef";
  std::ofstream(path) << emit();
  LibraryStore imported(session.technology().techRegistry());
  LefLibraryImporter(session.technology(), imported).import(path);
  std::filesystem::remove(path);
  const auto& cells = imported.cellMasterStorage();
  const auto& pins = cells.cellMaster(cells.findCellMaster("child")).terms;
  ASSERT_EQ(pins.size(), 1u);
  const AntennaService reader(imported);
  const auto* pin = reader.masterTermAntenna(pins.front());
  ASSERT_NE(pin, nullptr);
  ASSERT_EQ(pin->values.size(), 1u);
  EXPECT_EQ(pin->values.front().metric, AntennaMetric::kDiffArea);
  EXPECT_DOUBLE_EQ(pin->values.front().value, 0.25);
  const auto* model = reader.masterTermAntennaModel(pins.front(), "OXIDE1");
  ASSERT_NE(model, nullptr);
  ASSERT_EQ(model->layer_values.size(), 1u);
  EXPECT_EQ(model->layer_values.front().metric, AntennaMetric::kGateArea);
  EXPECT_EQ(model->layer_values.front().layer, "M1");
  EXPECT_DOUBLE_EQ(model->layer_values.front().value, 0.5);
}

TEST_F(AbstractPinAntennaTest, DistinguishesAnUnusedNetlistInputFromAnUnknownLoad)
{
  EXPECT_NE(emit().find("ANTENNADIFFAREA 0 ;"), std::string::npos);
  antennas.setMasterTermAntenna(addLoad("known"), {.values = {{.metric = AntennaMetric::kDiffArea, .value = 0.5}}});
  EXPECT_NE(emit().find("ANTENNADIFFAREA 0.5 ;"), std::string::npos);
  addLoad("unknown");
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  connectivity.disconnect(port);
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
}

TEST_F(AbstractPinAntennaTest, CarriesEachQualifiedLoadUntilItsNextLayerWithoutMixingOxides)
{
  static_cast<void>(session.technology().createRoutingLayer({.name = "M2"}, {.direction = TechRoutingDirection::kVertical}));
  antennas.setMasterTermAntenna(addLoad("first"),
                                {.models = {{.oxide = "OXIDE1",
                                             .layer_values = {{.metric = AntennaMetric::kGateArea, .layer = "M1", .value = 0.125},
                                                              {.metric = AntennaMetric::kGateArea, .layer = "M2", .value = 0.25}}},
                                            {.oxide = "OXIDE2", .values = {{.metric = AntennaMetric::kGateArea, .value = 0.75}}}}});
  antennas.setMasterTermAntenna(addLoad("second"),
                                {.models = {{.layer_values = {{.metric = AntennaMetric::kGateArea, .layer = "M1", .value = 0.25}}}}});
  const auto text = emit();
  EXPECT_NE(text.find("ANTENNAGATEAREA 0.375 LAYER M1 ;"), std::string::npos);
  EXPECT_NE(text.find("ANTENNAGATEAREA 0.5 LAYER M2 ;"), std::string::npos);
  EXPECT_NE(text.find("ANTENNAMODEL OXIDE2 ;\n    ANTENNAGATEAREA 0.75 ;"), std::string::npos);
}

TEST_F(AbstractPinAntennaTest, AZeroAtAHigherLayerDoesNotDisconnectAnotherTerminal)
{
  static_cast<void>(session.technology().createRoutingLayer({.name = "M2"}, {.direction = TechRoutingDirection::kVertical}));
  antennas.setMasterTermAntenna(addLoad("first"), {.layer_values = {{.metric = AntennaMetric::kGateArea, .layer = "M1", .value = 0.25},
                                                                    {.metric = AntennaMetric::kGateArea, .layer = "M2", .value = 0}}});
  antennas.setMasterTermAntenna(addLoad("second"), {.layer_values = {{.metric = AntennaMetric::kGateArea, .layer = "M2", .value = 0.125}}});
  EXPECT_NE(emit().find("ANTENNAGATEAREA 0.375 LAYER M2 ;"), std::string::npos);
}

TEST_F(AbstractPinAntennaTest, DoesNotInferZeroForRoutedOrPowerNets)
{
  static_cast<void>(session.design().routingStorage().createWire(DesignWire{.net = net}));
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  connectivity.disconnect(port);
  const auto power = connectivity.createNet({.name = "power", .use = DesignSignalUse::kPower, .source = DesignNetSource::kNetlist});
  connectivity.connect(port, power);
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
}

TEST_F(AbstractPinAntennaTest, KeepsExplicitZeroAndRejectsUnknownLayers)
{
  const auto term = addLoad("child");
  antennas.setMasterTermAntenna(term, {.values = {{.metric = AntennaMetric::kDiffArea, .value = 0}}});
  EXPECT_NE(emit().find("ANTENNADIFFAREA 0 ;"), std::string::npos);
  antennas.setMasterTermAntenna(term, {.layer_values = {{.metric = AntennaMetric::kDiffArea, .layer = "missing", .value = 0.5}}});
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
}

TEST_F(AbstractPinAntennaTest, RejectsNegativeOrNonFiniteLoadsWithoutWritingPartialAreas)
{
  antennas.setMasterTermAntenna(addLoad("known"), {.values = {{.metric = AntennaMetric::kDiffArea, .value = 0.5}}});
  const auto second = addLoad("second");
  for (const auto invalid : {-0.25, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
    SCOPED_TRACE(invalid);
    antennas.setMasterTermAntenna(second, {.values = {{.metric = AntennaMetric::kDiffArea, .value = invalid}}});
    EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
    antennas.setMasterTermAntenna(second, {.values = {{.metric = AntennaMetric::kDiffArea, .value = 0.125}},
                                           .models = {{.oxide = "OXIDE2",
                                                       .layer_values = {{.metric = AntennaMetric::kGateArea, .layer = "M1", .value = invalid}}}}});
    EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  }
  antennas.setMasterTermAntenna(second, {.values = {{.metric = AntennaMetric::kDiffArea, .value = 0.125}}});
  EXPECT_NE(emit().find("ANTENNADIFFAREA 0.625 ;"), std::string::npos);
}

TEST_F(AbstractPinAntennaTest, PreservesQualifiedZeroBeforeFirstPositiveLayer)
{
  ASSERT_TRUE(session.technology().createRoutingLayer({.name = "M2"}, {.direction = TechRoutingDirection::kVertical}));
  antennas.setMasterTermAntenna(addLoad("child"), {.layer_values = {{.metric = AntennaMetric::kGateArea, .layer = "M2", .value = 0.25},
                                                                    {.metric = AntennaMetric::kGateArea, .layer = "M1", .value = 0}}});
  EXPECT_NE(emit().find("    ANTENNAMODEL OXIDE1 ;\n    ANTENNAGATEAREA 0 LAYER M1 ;\n    ANTENNAGATEAREA 0.25 LAYER M2 ;\n"),
            std::string::npos);
}

TEST_F(AbstractPinAntennaTest, ReportsKnownLoadOnlyWhilePortHasAnExclusiveRegularNet)
{
  antennas.setMasterTermAntenna(addLoad("known"), {.values = {{.metric = AntennaMetric::kDiffArea, .value = 0.5}}});
  const auto special = connectivity.createNet({.name = "clock", .use = DesignSignalUse::kClock}, true);
  const auto& nets = session.design().netlistStorage();
  EXPECT_NE(emit().find("ANTENNADIFFAREA 0.5 ;"), std::string::npos);
  connectivity.connect(port, special);
  ASSERT_EQ(nets.blockTerm(port).net, net);
  ASSERT_EQ(nets.blockTerm(port).special_net, special);
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  connectivity.disconnect(port, net);
  ASSERT_FALSE(nets.blockTerm(port).net);
  ASSERT_EQ(nets.blockTerm(port).special_net, special);
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  connectivity.disconnect(port, special);
  EXPECT_FALSE(nets.blockTerm(port).special_net);
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
  connectivity.connect(port, net);
  EXPECT_NE(emit().find("ANTENNADIFFAREA 0.5 ;"), std::string::npos);
}

TEST_F(AbstractPinAntennaTest, DoesNotDuplicateLoadsOnSharedPorts)
{
  antennas.setMasterTermAntenna(addLoad("known"), {.values = {{.metric = AntennaMetric::kDiffArea, .value = 0.5}}});
  const auto other = connectivity.createBlockTerm({.name = "other", .direction = DesignBlockTermDirection::kInput});
  connectivity.connect(other, net);
  EXPECT_EQ(emit().find("ANTENNA"), std::string::npos);
}

TEST(LefTechExporterTest, ReimportsProgrammaticLef58WithoutObsoletePinSpacing)
{
  TechStore tech;
  const auto routing = initTechnology(tech);
  tech.globalStorage().setUseMinSpacingPin(true);
  tech.globalStorage().setUseMinSpacingObs(false);
  auto& rules = tech.routingLayerStorage();
  rules.routingLayer(routing).flags |= TechRoutingLayerFlag::kLef58RectOnly | TechRoutingLayerFlag::kLef58RightWayOnGridOnly;
  static_cast<void>(rules.addLef58AreaRule(routing, {.min_area = 40000, .except_min_sizes = {{100, 150}}}));
  static_cast<void>(rules.addLef58CornerFillSpacingRule(routing, {.spacing = 20, .edge_length1 = 50, .edge_length2 = 60, .eol_width = 30}));
  static_cast<void>(rules.addLef58CornerSpacingRule(routing, {.width_spacings = {{50, 60}}}));
  static_cast<void>(
      rules.addLef58MinimumCutRule(routing, {.flags = TechRoutingLef58MinimumCutRuleFlag::kHasNumCuts, .num_cuts = 2, .width = 100}));
  static_cast<void>(rules.addLef58MinStepRule(routing, {.min_step_length = 50}));
  static_cast<void>(rules.addLef58WidthTableRule(routing, {.widths = {20, 40}}));
  static_cast<void>(rules.addLef58SpacingEolRule(
      routing, {.flags = TechRoutingLef58SpacingEolRuleFlag::kHasEolWithin, .eol_space = 20, .eol_width = 30, .eol_within = 40}));
  static_cast<void>(rules.addLef58SpacingNotchLengthRule(routing, {.min_spacing = 20, .min_notch_length = 30}));
  static_cast<void>(rules.addLef58SpacingTableJogToJogRule(
      routing, {.jog_to_jog_spacing = 40, .jog_width = 50, .short_jog_spacing = 60, .widths = {{10, 20, 30, 40}}}));
  static_cast<void>(rules.addPrlSpacingTableRule(routing, {.flags = TechRoutingPrlSpacingTableRuleFlag::kWrongDirection,
                                                           .widths = {50},
                                                           .parallel_run_lengths = {0, 100},
                                                           .cells = {30, 40},
                                                           .except_withins = {{0, 10, 20}}}));

  const auto cut = tech.createCutLayer({.name = "V1"});
  auto& cuts = tech.cutLayerStorage();
  static_cast<void>(cuts.addLef58CutClassRule(cut, {.name = "square", .via_width = 50}));
  static_cast<void>(cuts.addLef58EnclosureEdgeRule(cut, {.flags = TechCutLef58EnclosureEdgeRuleFlag::kHasConvexCorners,
                                                         .overhang = 80,
                                                         .convex_length = 60,
                                                         .adjacent_length = 40,
                                                         .convex_par_within = 35,
                                                         .convex_corner_length = 20}));
  static_cast<void>(cuts.setLef58EolEnclosureRule(cut, {.eol_width = 50, .overhang = 20}));
  static_cast<void>(cuts.setLef58EolSpacingRule(cut, {.cut_spacing1 = 20,
                                                      .cut_spacing2 = 30,
                                                      .eol_width = 40,
                                                      .prl = 50,
                                                      .smaller_overhang = 60,
                                                      .equal_overhang = 70,
                                                      .side_ext = 80,
                                                      .backward_ext = 90,
                                                      .span_length = 100}));

  std::ostringstream output;
  LefTechExporter::write(output, tech);
  EXPECT_EQ(output.view().find("USEMINSPACING PIN"), std::string_view::npos);
  EXPECT_NE(output.view().find("USEMINSPACING OBS OFF"), std::string_view::npos);

  const auto path = std::filesystem::path(testing::TempDir()) / "eccdb-wp06b1-tech.lef";
  std::ofstream(path) << output.view();
  TechStore restored;
  LefTechImporter(restored).import(path);
  std::filesystem::remove(path);
  std::ostringstream reexport;
  LefTechExporter::write(reexport, restored);
  EXPECT_EQ(output.view(), reexport.view());
}

}  // namespace
}  // namespace eccdb
