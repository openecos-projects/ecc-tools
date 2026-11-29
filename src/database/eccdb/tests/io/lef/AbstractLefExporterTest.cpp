// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <fstream>
#include <sstream>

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
      design.netlistStorage().createIoPin({.name = "IN", .direction = DesignIoPinDirection::kInput, .use = DesignSignalUse::kClock},
                                          {{.flags = DesignIoPinPortFlag::kHasPlacement,
                                            .placement_status = DesignPlacementStatus::kFixed,
                                            .origin = {400, 800},
                                            .orientation = DesignOrientation::kW,
                                            .rectangles = {{.layer = layer, .rectangle = {0, 0, 200, 100}}}}}));
  static_cast<void>(design.constraintStorage().createBlockage({.kind = DesignBlockageKind::kRouting,
                                                               .flags = DesignBlockageFlag::kHasLayer,
                                                               .layer = routing,
                                                               .rectangles = {{800, 1200, 1400, 1800}}}));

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
  ASSERT_EQ(port.layer_clauses.front().geometry.size(), 1u);
  EXPECT_EQ(library.geometryRegistry().get<GeometryRectangle>(port.layer_clauses.front().geometry.front()).rectangle,
            (Rect{50, 200, 100, 300}));
  ASSERT_TRUE(masters.hasObs(id));
  ASSERT_EQ(masters.obs(id).layer_clauses.size(), 1u);
  EXPECT_EQ(masters.obs(id).layer_clauses.front().layer, layer);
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
