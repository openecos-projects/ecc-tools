// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <optional>
#include <stdexcept>
#include <vector>

#include "library/LibraryStore.h"
#include "tech/TechStore.h"
#include "tech/via_master/storage/ViaMasterInput.h"

namespace eccdb {
namespace {

class LibraryOwnerGeometryTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    const auto bottom = tech.createRoutingLayer({.name = "M1"});
    const auto cut = tech.createCutLayer({.name = "V1"});
    const auto top = tech.createRoutingLayer({.name = "M2"});
    layer = TechLayerId{bottom.entity()};
    via = tech.viaMasterStorage().createFixedViaMaster(
        {.name = "V12"}, {.bottom_layer = bottom,
                          .bottom_geometry = {.rects = {{-2, -2, 2, 2}}},
                          .cut_layer = cut,
                          .cut_geometry = {.rects = {{-1, -1, 1, 1}}},
                          .top_layer = top,
                          .top_geometry = {.rects = {{-3, -3, 3, 3}}}});
    master = library.cellMasterStorage().createCellMaster({.name = "CELL", .width = 100, .height = 100});
    term = library.masterTermStorage().createMasterTerm(master, {.name = "A"});
  }

  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  TechLayerId layer;
  TechViaMasterId via;
  LibraryCellMasterId master;
  LibraryMasterTermId term;
};

TEST_F(LibraryOwnerGeometryTest, RejectsSelfIntersectingPolygonWithoutReplacingPort)
{
  auto& ports = library.masterPortStorage();
  const auto port = ports.createMasterPort(
      term, {.port_class = LibraryMasterPortClass::kCore,
             .layer_clauses = {{.layer = layer, .geometry = {.rects = {{1, 2, 5, 6}}}}},
             .vias = {{.via = via, .origin = {2, 3}}}});
  EXPECT_THROW(ports.updateMasterPort(
                   port, {.layer_clauses = {{.layer = layer,
                                            .geometry = {.polygons = {{.points = {{0, 0}, {10, 10}, {0, 10}, {10, 0}}}}}}}}),
               std::invalid_argument);
  EXPECT_EQ(ports.boundingBox(port), (std::optional<Rect>{Rect{-1, 0, 5, 6}}));
  EXPECT_EQ(ports.masterPort(port).port_class, LibraryMasterPortClass::kCore);
  ASSERT_EQ(ports.masterPort(port).layer_clauses.size(), 1u);
  EXPECT_EQ(ports.masterPort(port).layer_clauses.front().geometry.rects, (std::vector<Rect>{{1, 2, 5, 6}}));
  ASSERT_EQ(ports.masterPort(port).vias.size(), 1u);
  EXPECT_EQ(ports.masterPort(port).vias.front().via, via);
  EXPECT_EQ(ports.masterPort(port).vias.front().origin, (Point{2, 3}));
  EXPECT_EQ(ports.owner(port), term);
  EXPECT_EQ(library.masterTermStorage().masterTerm(term).ports, (std::vector<LibraryMasterPortId>{port}));
}

TEST_F(LibraryOwnerGeometryTest, InvalidPortCreationDoesNotPublishOwnerOrParentLinks)
{
  auto& ports = library.masterPortStorage();
  EXPECT_THROW(static_cast<void>(ports.createMasterPort(
                   term, {.layer_clauses = {{.layer = layer, .geometry = {.polygons = {{.points = {{0, 0}, {10, 10}, {0, 10}, {10, 0}}}}}}}})),
               std::invalid_argument);
  EXPECT_TRUE(ports.masterPorts().empty());
  EXPECT_TRUE(library.masterTermStorage().masterTerm(term).ports.empty());
}

TEST_F(LibraryOwnerGeometryTest, PortReplacementPreservesIdentityAndSourcePointOrder)
{
  auto& ports = library.masterPortStorage();
  const auto port = ports.createMasterPort(term, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{1, 2, 5, 6}}}}}});
  const auto other = library.masterTermStorage().createMasterTerm(master, LibraryMasterTerm{.name = "OTHER"});
  ports.updateMasterPort(port, {.port_class = LibraryMasterPortClass::kBump,
                                .layer_clauses = {{.layer = layer,
                                                   .geometry = {.rects = {{20, 30, 25, 40}},
                                                   .polygons = {{.points = {{8, 1}, {8, 5}, {12, 5}, {12, 1}}}}}},
                                                  {.layer = layer, .geometry = {.rects = {{30, 50, 40, 60}}}}},
                                .vias = {{.via = via, .origin = {50, 60}}}, .term = other});
  EXPECT_TRUE(ports.masterPorts(other).empty());
  const auto& stored = ports.masterPort(port);
  EXPECT_EQ(stored.port_class, LibraryMasterPortClass::kBump);
  EXPECT_EQ(stored.term, term);
  ASSERT_EQ(stored.layer_clauses.size(), 2u);
  EXPECT_EQ(stored.layer_clauses[0].geometry.rects, (std::vector<Rect>{{20, 30, 25, 40}}));
  ASSERT_EQ(stored.layer_clauses[0].geometry.polygons.size(), 1u);
  EXPECT_EQ(stored.layer_clauses[0].geometry.polygons.front().points, (std::vector<Point>{{8, 1}, {8, 5}, {12, 5}, {12, 1}}));
  EXPECT_EQ(stored.layer_clauses[1].geometry.rects, (std::vector<Rect>{{30, 50, 40, 60}}));
  ASSERT_EQ(stored.vias.size(), 1u);
  EXPECT_EQ(stored.vias.front().via, via);
  EXPECT_EQ(stored.vias.front().origin, (Point{50, 60}));
  EXPECT_EQ(ports.boundingBox(port), (std::optional<Rect>{Rect{8, 1, 53, 63}}));
  EXPECT_EQ(library.masterTermStorage().masterTerm(term).ports, (std::vector<LibraryMasterPortId>{port}));
}

TEST_F(LibraryOwnerGeometryTest, ObsAppendPreservesRepeatedLayerRulesSourceOrderAndVias)
{
  auto& masters = library.cellMasterStorage();
  masters.setObs(master, {.layer_clauses = {{.layer = layer,
                                           .flags = LibraryObsLayerFlag::kExceptPgNet | LibraryObsLayerFlag::kHasSpacing,
                                           .spacing = 7,
                                           .geometry = {.rects = {{1, 2, 5, 6}}}}},
                          .vias = {{.via = via, .origin = {10, 20}}}});
  masters.appendObs(master, {.layer_clauses = {{.layer = layer,
                                              .flags = LibraryObsLayerFlag::kHasDesignRuleWidth | LibraryObsLayerFlag::kHasPathWidth,
                                              .design_rule_width = 9,
                                              .path_width = 11,
                                              .geometry = {.polygons = {{.points = {{2, 1}, {4, 1}, {4, 3}, {2, 3}}}}}}},
                             .vias = {{.via = via, .origin = {30, 40}}}});
  const auto& obs = masters.obs(master);
  ASSERT_EQ(obs.layer_clauses.size(), 2u);
  EXPECT_EQ(obs.layer_clauses[0].layer, layer);
  EXPECT_EQ(obs.layer_clauses[0].flags, LibraryObsLayerFlag::kExceptPgNet | LibraryObsLayerFlag::kHasSpacing);
  EXPECT_EQ(obs.layer_clauses[0].spacing, 7);
  EXPECT_EQ(obs.layer_clauses[0].geometry.rects, (std::vector<Rect>{{1, 2, 5, 6}}));
  EXPECT_EQ(obs.layer_clauses[1].layer, layer);
  EXPECT_EQ(obs.layer_clauses[1].flags, LibraryObsLayerFlag::kHasDesignRuleWidth | LibraryObsLayerFlag::kHasPathWidth);
  EXPECT_EQ(obs.layer_clauses[1].design_rule_width, 9);
  EXPECT_EQ(obs.layer_clauses[1].path_width, 11);
  ASSERT_EQ(obs.layer_clauses[1].geometry.polygons.size(), 1u);
  EXPECT_EQ(obs.layer_clauses[1].geometry.polygons.front().points, (std::vector<Point>{{2, 1}, {4, 1}, {4, 3}, {2, 3}}));
  ASSERT_EQ(obs.vias.size(), 2u);
  EXPECT_EQ(obs.vias[0].via, via);
  EXPECT_EQ(obs.vias[0].origin, (Point{10, 20}));
  EXPECT_EQ(obs.vias[1].via, via);
  EXPECT_EQ(obs.vias[1].origin, (Point{30, 40}));
}

TEST_F(LibraryOwnerGeometryTest, InvalidObsReplacementOrAppendPreservesExistingValues)
{
  auto& masters = library.cellMasterStorage();
  masters.setObs(master, {.layer_clauses = {{.layer = layer,
                                           .flags = LibraryObsLayerFlag::kHasSpacing,
                                           .spacing = 7,
                                           .geometry = {.rects = {{1, 2, 5, 6}}}}},
                          .vias = {{.via = via, .origin = {10, 20}}}});
  const LibraryMasterObs invalid{
      .layer_clauses = {{.layer = layer, .geometry = {.polygons = {{.points = {{0, 0}, {10, 10}, {0, 10}, {10, 0}}}}}}}};
  EXPECT_THROW(masters.setObs(master, invalid), std::invalid_argument);
  EXPECT_THROW(masters.appendObs(master, invalid), std::invalid_argument);
  const auto& obs = masters.obs(master);
  ASSERT_EQ(obs.layer_clauses.size(), 1u);
  EXPECT_EQ(obs.layer_clauses.front().spacing, 7);
  EXPECT_EQ(obs.layer_clauses.front().geometry.rects, (std::vector<Rect>{{1, 2, 5, 6}}));
  ASSERT_EQ(obs.vias.size(), 1u);
  EXPECT_EQ(obs.vias.front().via, via);
  EXPECT_EQ(obs.vias.front().origin, (Point{10, 20}));
}

TEST_F(LibraryOwnerGeometryTest, DeletingTermCascadesMultiplePortsWithoutAffectingOtherOwners)
{
  auto& ports = library.masterPortStorage();
  const auto first = ports.createMasterPort(term, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{1, 2, 5, 6}}}}}});
  const auto second = ports.createMasterPort(term, {.vias = {{.via = via, .origin = {10, 20}}}});
  const auto other_term = library.masterTermStorage().createMasterTerm(master, {.name = "Y"});
  const auto other_port = ports.createMasterPort(other_term, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{20, 30, 25, 40}}}}}});
  library.cellMasterStorage().setObs(master, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{50, 60, 70, 80}}}}}});

  ASSERT_TRUE(library.masterTermStorage().destroyMasterTerm(term));
  EXPECT_FALSE(ports.contains(first));
  EXPECT_FALSE(ports.contains(second));
  EXPECT_FALSE(library.masterTermStorage().contains(term));
  EXPECT_FALSE(library.masterTermStorage().findMasterTerm(master, "A"));
  EXPECT_EQ(library.cellMasterStorage().cellMaster(master).terms, (std::vector<LibraryMasterTermId>{other_term}));
  EXPECT_EQ(library.masterTermStorage().masterTerm(other_term).ports, (std::vector<LibraryMasterPortId>{other_port}));
  EXPECT_EQ(ports.boundingBox(other_port), (std::optional<Rect>{Rect{20, 30, 25, 40}}));
  EXPECT_EQ(library.cellMasterStorage().obs(master).layer_clauses.front().geometry.rects, (std::vector<Rect>{{50, 60, 70, 80}}));
}

}  // namespace
}  // namespace eccdb
