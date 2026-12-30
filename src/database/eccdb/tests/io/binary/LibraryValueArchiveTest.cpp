// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <sstream>

#include "binary/BinaryArchive.h"
#include "binary/BinaryPayload.h"
#include "binary/BinarySchema.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"
#include "tech/via_master/storage/ViaMasterInput.h"

namespace eccdb {
namespace {

TEST(LibraryValueArchiveTest, PreservesRecycledOwnerGenerationsAndFreeSlots)
{
  TechStore technology;
  LibraryStore library(technology.techRegistry());
  const auto layer = TechLayerId{technology.createRoutingLayer(
      TechLayerInfo{.name = "M1"}, TechRoutingLayer{.direction = TechRoutingDirection::kHorizontal,
                                                  .width = 10, .pitch_x = 20, .pitch_y = 20}).entity()};
  const auto cut = technology.createCutLayer(TechLayerInfo{.name = "V1"}, TechCutLayer{.width = 6});
  const auto top = technology.createRoutingLayer(TechLayerInfo{.name = "M2"},
      TechRoutingLayer{.direction = TechRoutingDirection::kVertical, .width = 12, .pitch_x = 24, .pitch_y = 24});
  const auto via = technology.viaMasterStorage().createFixedViaMaster(TechViaMaster{.name = "V12"},
      TechViaMasterShapeInput{.bottom_layer = TechRoutingLayerId{layer.entity()},
          .bottom_geometry = {.rects = {{-2, -2, 2, 2}}}, .cut_layer = cut,
          .cut_geometry = {.rects = {{-1, -1, 1, 1}}}, .top_layer = top,
          .top_geometry = {.rects = {{-3, -3, 3, 3}}}});
  const auto first = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "FIRST"});
  const auto first_term = library.masterTermStorage().createMasterTerm(first, LibraryMasterTerm{.name = "A"});
  LibraryMasterPort input{.port_class = LibraryMasterPortClass::kCore,
      .layer_clauses = {{.layer = layer, .geometry = {.rects = {{1, 2, 11, 12}},
          .polygons = {Polygon{{{20, 30}, {40, 30}, {40, 50}, {20, 50}}}}}}},
      .vias = {{via, {75, -25}}}};
  LibraryMasterObs obs{.layer_clauses = {
      {.layer = layer, .flags = LibraryObsLayerFlag::kExceptPgNet | LibraryObsLayerFlag::kHasSpacing,
       .spacing = 17, .geometry = {.rects = {{-10, -20, 0, 0}}}},
      {.layer = layer, .flags = LibraryObsLayerFlag::kHasDesignRuleWidth | LibraryObsLayerFlag::kHasPathWidth,
       .design_rule_width = 23, .path_width = 29, .geometry = {.rects = {{50, 60, 70, 80}}}}},
      .vias = {{via, {-35, 85}}}};
  ASSERT_TRUE(library.masterPortStorage().createMasterPort(first_term, input));
  ASSERT_TRUE(library.cellMasterStorage().destroyCellMaster(first));
  const auto master = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "RECYCLED"});
  const auto term = library.masterTermStorage().createMasterTerm(master, LibraryMasterTerm{.name = "A"});
  const auto port = library.masterPortStorage().createMasterPort(term, std::move(input));
  library.cellMasterStorage().setObs(master, std::move(obs));
  ASSERT_GT(entt::to_version(master.entity()), 0u);
  ASSERT_GT(entt::to_version(term.entity()), 0u);
  ASSERT_GT(entt::to_version(port.entity()), 0u);
  const auto removed = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "REMOVED"});
  ASSERT_TRUE(library.cellMasterStorage().destroyCellMaster(removed));

  std::ostringstream output(std::ios::binary);
  binary_detail::writeLibraryPayload(output, library);
  std::istringstream stream(output.str(), std::ios::binary);
  binary_detail::BinaryInputArchive archive(stream);
  LibraryStore restored(technology.techRegistry());
  binary_detail::readLibrarySnapshot(archive, restored, binary_detail::kLibrarySchemaVersion);
  EXPECT_EQ(restored.cellMasterStorage().findCellMaster("RECYCLED"), master);
  EXPECT_EQ(restored.masterTermStorage().findMasterTerm(master, "A"), term);
  ASSERT_EQ(restored.masterPortStorage().masterPorts(term).size(), 1u);
  EXPECT_EQ(restored.masterPortStorage().masterPorts(term).front(), port);
  const auto& source_entities = library.libraryRegistry().registry().storage<LibraryEntity>();
  const auto& restored_entities = restored.libraryRegistry().registry().storage<LibraryEntity>();
  EXPECT_EQ(restored_entities.size(), source_entities.size());
  EXPECT_EQ(restored_entities.free_list(), source_entities.free_list());
  EXPECT_EQ(restored.libraryRegistry().registry().current(removed.entity()),
            library.libraryRegistry().registry().current(removed.entity()));
  const auto& saved_port = restored.masterPortStorage().masterPort(port);
  const auto& saved_obs = restored.cellMasterStorage().obs(master);
  ASSERT_EQ(saved_port.layer_clauses.size(), 1u);
  EXPECT_EQ(saved_port.layer_clauses[0].geometry.rects, (std::vector<Rect>{{1, 2, 11, 12}}));
  ASSERT_EQ(saved_port.layer_clauses[0].geometry.polygons.size(), 1u);
  EXPECT_EQ(saved_port.layer_clauses[0].geometry.polygons[0].points, (std::vector<Point>{{20, 30}, {40, 30}, {40, 50}, {20, 50}}));
  ASSERT_EQ(saved_obs.layer_clauses.size(), 2u);
  EXPECT_EQ(saved_obs.layer_clauses[0].spacing, 17);
  EXPECT_EQ(saved_obs.layer_clauses[0].flags, LibraryObsLayerFlag::kExceptPgNet | LibraryObsLayerFlag::kHasSpacing);
  EXPECT_EQ(saved_obs.layer_clauses[0].geometry.rects, (std::vector<Rect>{{-10, -20, 0, 0}}));
  EXPECT_EQ(saved_obs.layer_clauses[1].design_rule_width, 23);
  EXPECT_EQ(saved_obs.layer_clauses[1].path_width, 29);
  EXPECT_EQ(saved_obs.layer_clauses[1].geometry.rects, (std::vector<Rect>{{50, 60, 70, 80}}));
  ASSERT_EQ(saved_port.vias.size(), 1u);
  EXPECT_EQ(saved_port.vias[0].origin, (Point{75, -25}));
  ASSERT_EQ(saved_obs.vias.size(), 1u);
  EXPECT_EQ(saved_obs.vias[0].origin, (Point{-35, 85}));
}

}  // namespace
}  // namespace eccdb
