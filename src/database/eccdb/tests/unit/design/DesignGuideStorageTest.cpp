// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <stdexcept>
#include <vector>

#include "DesignTestFixture.h"
#include "design/guide/storage/DesignGuideStorage.h"

namespace eccdb {
namespace {

TEST_F(DesignStorageTest, StoresNetOwnedRouteGuidesAndTrackAssignments)
{
  DesignGuideStorage guide_storage(design.designRegistry(), tech);
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "signal"});

  const std::vector<DesignRouteGuide> expected_guides{
      {.box = {0, 0, 100, 100},
       .layer = routing_layer,
       .via_layer = routing_layer,
       .flags = DesignRouteGuideFlag::kCongested | DesignRouteGuideFlag::kJumper | DesignRouteGuideFlag::kConnectedToTerm},
      {.box = {100, 0, 200, 100}, .layer = routing_layer}};
  guide_storage.replaceGuides(net, expected_guides);

  EXPECT_TRUE(guide_storage.hasGuides(net));
  const auto guides = guide_storage.guides(net);
  ASSERT_EQ(guides.size(), 2u);
  EXPECT_EQ((std::vector<DesignRouteGuide>{guides.begin(), guides.end()}), expected_guides);

  std::vector<Rect> visited_guides;
  guide_storage.forEachGuide(net, [&](const DesignRouteGuide& guide) { visited_guides.push_back(guide.box); });
  EXPECT_EQ(visited_guides, (std::vector<Rect>{{0, 0, 100, 100}, {100, 0, 200, 100}}));

  const std::vector<DesignTrackAssignmentShape> expected_assignments{
      {.layer = routing_layer, .box = {0, 50, 200, 50}},
      {.layer = routing_layer, .box = {200, 50, 200, 50}},
  };
  guide_storage.replaceTrackAssignments(net, expected_assignments);

  EXPECT_TRUE(guide_storage.hasTrackAssignments(net));
  const auto assignments = guide_storage.trackAssignments(net);
  ASSERT_EQ(assignments.size(), 2u);
  EXPECT_EQ((std::vector<DesignTrackAssignmentShape>{assignments.begin(), assignments.end()}), expected_assignments);

  std::vector<Rect> visited_assignments;
  guide_storage.forEachTrackAssignment(net,
                                       [&](const DesignTrackAssignmentShape& assignment) { visited_assignments.push_back(assignment.box); });
  EXPECT_EQ(visited_assignments, (std::vector<Rect>{{0, 50, 200, 50}, {200, 50, 200, 50}}));

  guide_storage.clearGuides(net);
  guide_storage.clearTrackAssignments(net);
  EXPECT_FALSE(guide_storage.hasGuides(net));
  EXPECT_FALSE(guide_storage.hasTrackAssignments(net));
  EXPECT_TRUE(guide_storage.guides(net).empty());
  EXPECT_TRUE(guide_storage.trackAssignments(net).empty());
  EXPECT_TRUE(design.designRegistry().registry().view<const DesignNetRouteGuides>().empty());
  EXPECT_TRUE(design.designRegistry().registry().view<const DesignNetTrackAssignments>().empty());
}

TEST_F(DesignStorageTest, ReplacesEmptyGuideAndTrackAssignmentSetsByRemovingComponents)
{
  DesignGuideStorage guide_storage(design.designRegistry(), tech);
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "signal"});

  guide_storage.replaceGuides(net, {{.box = {0, 0, 10, 10}, .layer = routing_layer}});
  guide_storage.replaceTrackAssignments(net, {{.layer = routing_layer, .box = {0, 0, 10, 0}}});
  guide_storage.replaceGuides(net, {});
  guide_storage.replaceTrackAssignments(net, {});

  EXPECT_FALSE(guide_storage.hasGuides(net));
  EXPECT_FALSE(guide_storage.hasTrackAssignments(net));
  const auto epoch = design.designRegistry().geometryEpoch();
  guide_storage.clearGuides(net);
  guide_storage.clearTrackAssignments(net);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
}

TEST_F(DesignStorageTest, AppendsTrackAssignmentsInWriterCallOrderWithoutDeduplication)
{
  DesignGuideStorage guide_storage(design.designRegistry(), tech);
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "signal"});
  const DesignTrackAssignmentShape first{.layer = routing_layer, .box = {0, 50, 100, 50}};
  const DesignTrackAssignmentShape second{.layer = routing_layer, .box = {100, 50, 200, 50}};

  guide_storage.appendTrackAssignments(net, {first, second});
  guide_storage.appendTrackAssignments(net, {first});
  guide_storage.appendTrackAssignments(net, {});

  ASSERT_TRUE(guide_storage.hasTrackAssignments(net));
  const auto assignments = guide_storage.trackAssignments(net);
  ASSERT_EQ(assignments.size(), 3u);
  EXPECT_EQ((std::vector<DesignTrackAssignmentShape>{assignments.begin(), assignments.end()}),
            (std::vector<DesignTrackAssignmentShape>{first, second, first}));

  const auto epoch = design.routingStorage().geometryEpoch();
  EXPECT_THROW(guide_storage.appendTrackAssignments(net, {{.layer = {}, .box = {0, 0, 10, 0}}}), std::invalid_argument);
  ASSERT_EQ(guide_storage.trackAssignments(net).size(), 3u);
  EXPECT_EQ(guide_storage.trackAssignments(net)[2], first);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch);
}

TEST_F(DesignStorageTest, ValidatesNetGuideAndTrackAssignmentReferences)
{
  DesignGuideStorage guide_storage(design.designRegistry(), tech);
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "signal"});
  const auto non_routing_layer = tech.registry().create();
  tech.registry().emplace<TechLayerInfo>(non_routing_layer, TechLayerInfo{.name = "CUT"});
  const auto invalid_layer = TechRoutingLayerId{non_routing_layer};

  EXPECT_THROW(guide_storage.replaceGuides({}, {{.box = {0, 0, 10, 10}, .layer = routing_layer}}), std::out_of_range);
  EXPECT_THROW(guide_storage.replaceGuides(net, {{.box = {10, 0, 0, 10}, .layer = routing_layer}}), std::invalid_argument);
  EXPECT_THROW(guide_storage.replaceGuides(net, {{.box = {0, 0, 0, 10}, .layer = routing_layer}}), std::invalid_argument);
  EXPECT_THROW(guide_storage.replaceGuides(net, {{.box = {0, 0, 10, 10}, .layer = invalid_layer}}), std::invalid_argument);
  EXPECT_THROW(guide_storage.replaceGuides(net,
                                           {{.box = {0, 0, 10, 10}, .layer = routing_layer, .via_layer = invalid_layer}}),
               std::invalid_argument);
  EXPECT_THROW(guide_storage.replaceGuides(net,
                                           {{.box = {0, 0, 10, 10}, .layer = routing_layer, .flags = 1u << 31}}),
               std::invalid_argument);

  EXPECT_THROW(guide_storage.replaceTrackAssignments({}, {{.layer = routing_layer, .box = {0, 0, 10, 0}}}), std::out_of_range);
  EXPECT_THROW(guide_storage.replaceTrackAssignments(net, {{.layer = invalid_layer, .box = {0, 0, 10, 0}}}),
               std::invalid_argument);
  EXPECT_THROW(guide_storage.replaceTrackAssignments(net, {{.layer = routing_layer, .box = {10, 0, 0, 0}}}),
               std::invalid_argument);
}

TEST_F(DesignStorageTest, StaleGuideAndAssignmentLayersCannotReplaceAnInstalledStage)
{
  auto& storage = design.guideStorage();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const DesignRouteGuide guide{.box = {0, 0, 20, 10}, .layer = routing_layer};
  const DesignTrackAssignmentShape track{.layer = routing_layer, .box = {0, 5, 20, 5}};
  storage.replaceGuideStage(net, std::vector{guide}, {track});
  const auto epoch = design.designRegistry().geometryEpoch();
  const TechRoutingLayerId stale{tech.registry().create()};
  tech.registry().emplace<TechLayerInfo>(stale.entity(), TechLayerInfo{.name = "M2"});
  tech.registry().emplace<TechRoutingLayer>(stale.entity());
  tech.registry().destroy(stale.entity());
  ASSERT_TRUE(stale);
  ASSERT_FALSE(tech.registry().valid(stale.entity()));
  EXPECT_THROW(storage.replaceGuides(net, {guide, {.box = {20, 0, 30, 10}, .layer = stale}}), std::invalid_argument);
  EXPECT_THROW(storage.replaceGuides(net, {{.box = {20, 0, 30, 10}, .layer = routing_layer, .via_layer = stale}}),
               std::invalid_argument);
  const DesignRouteGuide replacement{.box = {20, 0, 30, 10}, .layer = routing_layer};
  EXPECT_THROW(storage.replaceGuideStage(net, std::vector{replacement}, {track, {.layer = stale, .box = {20, 5, 30, 5}}}),
               std::invalid_argument);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  ASSERT_EQ(storage.guides(net).size(), 1u);
  EXPECT_EQ(storage.guides(net).front(), guide);
  ASSERT_EQ(storage.trackAssignments(net).size(), 1u);
  EXPECT_EQ(storage.trackAssignments(net).front(), track);
  EXPECT_NO_THROW(storage.validateRestoredState());
}

TEST_F(DesignStorageTest, GuideAccessRejectsRetiredNetAndLiveNonNetWithoutChangingReplacement)
{
  auto& netlist = design.netlistStorage();
  auto& storage = design.guideStorage();
  const auto retired = netlist.createNet({.name = "signal"});
  storage.replaceGuides(retired, {{.box = {0, 0, 20, 10}, .layer = routing_layer}});
  ASSERT_TRUE(netlist.destroyNet(retired));
  const auto net = netlist.createNet({.name = "signal"});
  const auto terminal = netlist.createBlockTerm({.name = "PIN"});
  const auto& registry = design.designRegistry().registry();
  ASSERT_TRUE(retired);
  ASSERT_FALSE(registry.valid(retired.entity()));
  ASSERT_TRUE(registry.valid(terminal.entity()));
  ASSERT_FALSE(registry.all_of<DesignNet>(terminal.entity()));
  EXPECT_FALSE(storage.hasGuides(net));
  const DesignRouteGuide guide{.box = {30, 0, 40, 10}, .layer = routing_layer};
  const DesignTrackAssignmentShape track{.layer = routing_layer, .box = {30, 5, 40, 5}};
  storage.replaceGuideStage(net, std::vector{guide}, {track});
  const auto epoch = design.designRegistry().geometryEpoch();
  for (const auto invalid : {retired, DesignNetId{terminal.entity()}}) {
    SCOPED_TRACE(invalid.packed());
    EXPECT_THROW((void) storage.guides(invalid), std::out_of_range);
    EXPECT_THROW((void) storage.trackAssignments(invalid), std::out_of_range);
    EXPECT_THROW(storage.replaceGuideStage(invalid, std::vector{guide}, {track}), std::out_of_range);
    EXPECT_THROW(storage.clearGuides(invalid), std::out_of_range);
  }
  EXPECT_FALSE((registry.any_of<DesignNetRouteGuides, DesignNetTrackAssignments>(terminal.entity())));
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  ASSERT_EQ(storage.guides(net).size(), 1u);
  EXPECT_EQ(storage.guides(net).front(), guide);
  ASSERT_EQ(storage.trackAssignments(net).size(), 1u);
  EXPECT_EQ(storage.trackAssignments(net).front(), track);
}

void rejectGuideStageConstruction()
{
  throw std::runtime_error("guide stage publication failed");
}

TEST_F(DesignStorageTest, FailedGuideStageConstructionPreservesPreviouslyInstalledComponents)
{
  auto& storage = design.guideStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = design.netlistStorage().createNet({.name = "signal"});
  const DesignRouteGuide original{.box = {0, 0, 20, 10}, .layer = routing_layer};
  const DesignTrackAssignmentShape track{.layer = routing_layer, .box = {0, 5, 20, 5}};
  const DesignRouteGuide replacement{.box = {20, 0, 30, 10}, .layer = routing_layer};
  const DesignTrackAssignmentShape next{.layer = routing_layer, .box = {20, 5, 30, 5}};
  const auto attempt = [&] {
    const auto epoch = design.designRegistry().geometryEpoch();
    EXPECT_THROW(storage.replaceGuideStage(net, std::vector{replacement}, {next}), std::runtime_error);
    EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  };
  {
    entt::scoped_connection failure{registry.on_construct<DesignNetTrackAssignments>().connect<&rejectGuideStageConstruction>()};
    attempt();
    EXPECT_FALSE(storage.hasGuides(net));
    EXPECT_FALSE(storage.hasTrackAssignments(net));
    storage.replaceGuides(net, {original});
    attempt();
    EXPECT_FALSE(storage.hasTrackAssignments(net));
    ASSERT_EQ(storage.guides(net).size(), 1u);
    EXPECT_EQ(storage.guides(net).front(), original);
  }
  storage.clearGuides(net);
  storage.replaceTrackAssignments(net, {track});
  {
    entt::scoped_connection failure{registry.on_construct<DesignNetRouteGuides>().connect<&rejectGuideStageConstruction>()};
    attempt();
    EXPECT_FALSE(storage.hasGuides(net));
    ASSERT_EQ(storage.trackAssignments(net).size(), 1u);
    EXPECT_EQ(storage.trackAssignments(net).front(), track);
  }
  storage.replaceGuideStage(net, std::vector{replacement}, {next});
  ASSERT_EQ(storage.guides(net).size(), 1u);
  EXPECT_EQ(storage.guides(net).front(), replacement);
  ASSERT_EQ(storage.trackAssignments(net).size(), 1u);
  EXPECT_EQ(storage.trackAssignments(net).front(), next);
}

TEST_F(DesignStorageTest, ValidatesGuideComponentsAfterDirectRegistryRestore)
{
  DesignGuideStorage guide_storage(design.designRegistry(), tech);
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "signal"});
  auto& registry = design.designRegistry().registry();
  registry.emplace<DesignNetRouteGuides>(net.entity(), DesignNetRouteGuides{});

  EXPECT_THROW(guide_storage.validateRestoredState(), std::runtime_error);
  guide_storage.clearGuides(net);
  registry.emplace<DesignNetTrackAssignments>(net.entity(), DesignNetTrackAssignments{});
  EXPECT_THROW(guide_storage.validateRestoredState(), std::runtime_error);
  guide_storage.clearTrackAssignments(net);
  EXPECT_NO_THROW(guide_storage.validateRestoredState());
}

}  // namespace
}  // namespace eccdb
