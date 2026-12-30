// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "DesignTestFixture.h"
#include "context/DatabaseContext.h"
#include "design/guide/storage/DesignGuideStorage.h"
#include "design/pin_access/model/PinAccessComponents.h"
#include "design/routing/storage/DesignRoutingStorage.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/routing/RouteEditService.h"

namespace eccdb {
namespace {

class ConnectivityServiceTest : public DesignStorageTest
{
 protected:
  void SetUp() override
  {
    DesignStorageTest::SetUp();
    context = std::make_unique<DatabaseContext>(design);
    service = std::make_unique<ConnectivityService>(*context);
  }

  std::unique_ptr<DatabaseContext> context;
  std::unique_ptr<ConnectivityService> service;
};

TEST_F(ConnectivityServiceTest, RoutingProtectionFollowsSuccessfulUpdatesAndIndexRebuild)
{
  auto& nets = design.netlistStorage();
  const auto id = service->createNet(DesignNet{.name = "regular"});
  ASSERT_FALSE(nets.findUnmodeledRouting());
  auto data = nets.net(id);
  data.flags |= DesignNetFlag::kUnmodeledRouting;
  nets.updateNet(id, data);
  EXPECT_EQ(nets.findUnmodeledRouting(), id);
  service->renameNet(id, "renamed");
  nets.rebuildNameIndexes();
  EXPECT_EQ(nets.findUnmodeledRouting(), id);
  EXPECT_EQ(nets.net(id).name, "renamed");
}

TEST_F(ConnectivityServiceTest, UnmodeledRoutingCannotBeDiscardedByDeletionOrAnEdit)
{
  auto& nets = design.netlistStorage();
  const auto id = service->createNet(DesignNet{.name = "incomplete", .flags = DesignNetFlag::kUnmodeledRouting});
  ASSERT_FALSE(nets.destroyNet(id));
  const auto instance = nets.createInstance(createInstance("u1"));
  const auto pin = nets.findInstanceTerm(instance, "A");
  service->connect(pin, id);
  EXPECT_THROW(static_cast<void>(service->deleteNet(id)), std::invalid_argument);
  EXPECT_EQ(nets.instanceTerm(pin).net, id);
  const std::array ops{RouteEditOperation{.kind = RouteEditKind::kAddWire, .net = "new", .layer = "M1", .points = {{0, 0}, {100, 0}}}};
  EXPECT_THROW(static_cast<void>(RouteEditService(*context).apply(ops)), std::invalid_argument);
  EXPECT_FALSE(nets.findRegularNet("new"));
}

TEST_F(ConnectivityServiceTest, RegularAndSpecialRelationsCanCoexistAndReconnect)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto term = netlist.findInstanceTerm(instance, "A");
  const auto regular = service->createNet(DesignNet{.name = "n1"});
  const auto replacement = service->createNet(DesignNet{.name = "n2"});
  const auto special = service->createNet(DesignNet{.name = "VDD"}, true);

  service->connect(term, regular);
  service->connect(term, special);
  EXPECT_EQ(netlist.instanceTerm(term).net, regular);
  EXPECT_EQ(netlist.instanceTerm(term).special_net, special);

  service->reconnect(term, replacement);
  EXPECT_EQ(netlist.instanceTerm(term).net, replacement);
  EXPECT_EQ(netlist.instanceTerm(term).special_net, special);
  EXPECT_TRUE(netlist.instanceTerms(regular).empty());
  ASSERT_EQ(netlist.instanceTerms(replacement).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(replacement).front(), term);
}

TEST_F(ConnectivityServiceTest, ReconnectScopeRejectsBeforeChangingEitherNet)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto term = netlist.findInstanceTerm(instance, "A");
  const auto source = service->createNet(DesignNet{.name = "source"});
  const auto target = service->createNet(DesignNet{.name = "target"});
  const auto unrelated = service->createNet(DesignNet{.name = "unrelated"});
  service->connect(term, source);

  const std::array allowed{unrelated};
  EXPECT_THROW(service->reconnect(term, target, allowed), std::invalid_argument);
  EXPECT_EQ(netlist.instanceTerm(term).net, source);
  ASSERT_EQ(netlist.instanceTerms(source).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(source).front(), term);
  EXPECT_TRUE(netlist.instanceTerms(target).empty());
}

TEST_F(ConnectivityServiceTest, HighDegreeNetsGrowWithoutRelocatingEveryEndpoint)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = service->createNet(DesignNet{.name = "VDD"}, true);
  std::size_t instance_relocations = 0;
  std::size_t block_relocations = 0;
  std::size_t instance_capacity = 0;
  std::size_t block_capacity = 0;
  for (int index = 0; index < 128; ++index) {
    const auto instance = netlist.createInstance(createInstance("u" + std::to_string(index)));
    const auto term = netlist.findInstanceTerm(instance, "A");
    const auto block = service->createBlockTerm(DesignBlockTerm{.name = "IO" + std::to_string(index)});
    service->connect(term, net);
    service->connect(block, net);
    const auto next_instance_capacity = registry.get<DesignNetInstanceTerms>(net.entity()).values.capacity();
    const auto next_block_capacity = registry.get<DesignNetBlockTerms>(net.entity()).values.capacity();
    instance_relocations += next_instance_capacity != instance_capacity;
    block_relocations += next_block_capacity != block_capacity;
    instance_capacity = next_instance_capacity;
    block_capacity = next_block_capacity;
    EXPECT_EQ(netlist.instanceTerm(term).special_net, net);
    EXPECT_EQ(netlist.blockTerm(block).special_net, net);
  }
  EXPECT_EQ(netlist.instanceTerms(net).size(), 128u);
  EXPECT_EQ(netlist.blockTerms(net).size(), 128u);
  // Detect the quadratic reserve(size + 1) regression without wall-clock
  // thresholds, while leaving the growth factor an implementation choice.
  EXPECT_LT(instance_relocations, 16u);
  EXPECT_LT(block_relocations, 16u);
}

TEST_F(ConnectivityServiceTest, BatchReplacementMovesBothTermKindsAndRejectsDuplicates)
{
  auto& netlist = design.netlistStorage();
  const auto first_instance = netlist.createInstance(createInstance("u1"));
  const auto second_instance = netlist.createInstance(createInstance("u2"));
  const auto first_term = netlist.findInstanceTerm(first_instance, "A");
  const auto second_term = netlist.findInstanceTerm(second_instance, "A");
  const auto block_term = service->createBlockTerm(DesignBlockTerm{.name = "IN"});
  const auto source = service->createNet(DesignNet{.name = "source"});
  const auto target = service->createNet(DesignNet{.name = "target"});
  const auto unrelated = service->createNet(DesignNet{.name = "unrelated"});
  service->connect(first_term, source);

  const std::array instance_terms{first_term, second_term};
  const std::array block_terms{block_term};
  const std::array rejected_scope{unrelated};
  EXPECT_THROW(service->replaceNetConnections(target, instance_terms, block_terms, rejected_scope), std::invalid_argument);
  EXPECT_EQ(netlist.instanceTerm(first_term).net, source);
  EXPECT_FALSE(netlist.instanceTerm(second_term).net);
  EXPECT_FALSE(netlist.blockTerm(block_term).net);
  EXPECT_TRUE(netlist.instanceTerms(target).empty());

  const std::array allowed{source};
  service->replaceNetConnections(target, instance_terms, block_terms, allowed);

  EXPECT_TRUE(netlist.instanceTerms(source).empty());
  ASSERT_EQ(netlist.instanceTerms(target).size(), 2u);
  EXPECT_EQ(netlist.instanceTerm(first_term).net, target);
  EXPECT_EQ(netlist.instanceTerm(second_term).net, target);
  ASSERT_EQ(netlist.blockTerms(target).size(), 1u);
  EXPECT_EQ(netlist.blockTerm(block_term).net, target);

  const std::array duplicate_terms{first_term, first_term};
  EXPECT_THROW(service->replaceNetConnections(target,
                                              duplicate_terms,
                                              std::span<const DesignBlockTermId>{},
                                              std::span<const DesignNetId>{}),
               std::invalid_argument);
  EXPECT_EQ(netlist.instanceTerm(first_term).net, target);
  EXPECT_EQ(netlist.instanceTerm(second_term).net, target);
  EXPECT_EQ(netlist.blockTerm(block_term).net, target);
}

TEST_F(ConnectivityServiceTest, DeleteNetDetachesTermsAndDestroysOwnedRouting)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  auto& guides = design.guideStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto term = netlist.findInstanceTerm(instance, "A");
  const auto net = service->createNet(DesignNet{.name = "route"}, true);
  service->connect(term, net);
  const auto wire = routing.createWire(DesignWire{.net = net});
  const auto standalone = routing.appendNetShape(
      net, DesignNetRectangle{.layer = routing_layer, .rectangle = {0, 0, 20, 20}});
  guides.replaceGuides(net, {{.box = {0, 0, 20, 20}, .layer = routing_layer}});
  guides.replaceTrackAssignments(net, {{.layer = routing_layer, .box = {0, 10, 20, 10}}});

  ASSERT_TRUE(routing.contains(wire));
  ASSERT_EQ(routing.netShapes(net).size(), 1u);
  EXPECT_EQ(routing.netShapes(net).front().id, standalone);
  ASSERT_EQ(guides.guides(net).size(), 1u);
  EXPECT_EQ(guides.guides(net).front().box, (Rect{0, 0, 20, 20}));
  ASSERT_EQ(guides.trackAssignments(net).size(), 1u);
  EXPECT_EQ(guides.trackAssignments(net).front().box, (Rect{0, 10, 20, 10}));
  EXPECT_TRUE(service->deleteNet(net));
  EXPECT_FALSE(netlist.contains(net));
  EXPECT_FALSE(routing.contains(wire));
  EXPECT_TRUE(design.designRegistry().registry().view<const DesignNetGeometry>().empty());
  EXPECT_TRUE(design.designRegistry().registry().view<const DesignNetRouteGuides>().empty());
  EXPECT_TRUE(design.designRegistry().registry().view<const DesignNetTrackAssignments>().empty());
  EXPECT_FALSE(netlist.instanceTerm(term).net);
  EXPECT_FALSE(netlist.instanceTerm(term).special_net);
}

TEST_F(ConnectivityServiceTest, SetNetAliasesNotifiesConnectivityAndSurvivesRename)
{
  struct Observer final : DatabaseObserver
  {
    void afterChange(const DatabaseChange& change) noexcept override
    {
      ++after_count;
      domains = change.domains;
      nets.assign(change.nets.begin(), change.nets.end());
    }

    uint32_t after_count = 0;
    DatabaseChangeDomain domains = DatabaseChangeDomain::kNone;
    std::vector<DesignNetId> nets;
  } observer;

  const auto net = service->createNet(DesignNet{.name = "canonical"});
  const std::vector<std::string> names{R"(\rtl_alias[0])", "canonical"};
  context->addObserver(observer);
  const auto revision = context->revision();

  service->setNetAliases(net, DesignNetAliases{.names = names});
  ASSERT_EQ(observer.after_count, 1u);
  EXPECT_EQ(observer.domains, DatabaseChangeDomain::kConnectivity);
  EXPECT_EQ(observer.nets, std::vector<DesignNetId>{net});
  EXPECT_EQ(context->revision(), revision + 1u);
  ASSERT_NE(design.netlistStorage().netAliases(net), nullptr);
  EXPECT_EQ(design.netlistStorage().netAliases(net)->names, names);

  context->removeObserver(observer);
  service->renameNet(net, "canonical_renamed");
  ASSERT_NE(design.netlistStorage().netAliases(net), nullptr);
  EXPECT_EQ(design.netlistStorage().netAliases(net)->names, names);
}

TEST_F(ConnectivityServiceTest, MustJoinRejectsInvalidPublicConnectivityEdits)
{
  auto& netlist = design.netlistStorage();
  const auto first_instance = netlist.createInstance(createInstance("u1"));
  const auto second_instance = netlist.createInstance(createInstance("u2"));
  const auto first_term = netlist.findInstanceTerm(first_instance, "A");
  const auto second_term = netlist.findInstanceTerm(second_instance, "A");
  const auto block_term = service->createBlockTerm(DesignBlockTerm{.name = "IN"});
  const auto must_join = service->createNet(
      DesignNet{.name = "__mustjoin_service", .flags = DesignNetFlag::kMustJoin});

  service->connect(first_term, must_join);
  EXPECT_THROW(service->connect(second_term, must_join), std::invalid_argument);
  EXPECT_THROW(service->connect(block_term, must_join), std::invalid_argument);
  EXPECT_THROW(service->disconnect(first_term, must_join), std::invalid_argument);
  EXPECT_THROW(service->replaceNetConnections(must_join,
                                              std::array{first_term, second_term},
                                              std::span<const DesignBlockTermId>{}),
               std::invalid_argument);
  ASSERT_EQ(netlist.instanceTerms(must_join).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(must_join).front(), first_term);
}

TEST_F(ConnectivityServiceTest, DeleteBlockTermClearsPinsAndPinAccessCandidates)
{
  const auto net = service->createNet(DesignNet{.name = "input_net"});
  const auto term = service->createBlockTerm(
      DesignBlockTerm{.name = "IN"},
      {{.rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}}}});
  service->connect(term, net);
  const auto pin = design.netlistStorage().blockPins(term).front();
  design.pinAccessStorage().setBlockPinCandidateGroup(
      pin,
      0,
      {DesignPinAccessPoint{.point = {2, 2},
                            .layer = routing_layer,
                            .access_directions = DesignPinAccessDirection::kEast}});
  ASSERT_TRUE(design.pinAccessStorage().hasBlockPinCandidateGroup(pin, 0));

  EXPECT_TRUE(service->deleteBlockTerm(term));
  EXPECT_FALSE(design.netlistStorage().contains(term));
  EXPECT_FALSE(design.netlistStorage().contains(pin));
  EXPECT_TRUE(design.netlistStorage().blockTerms(net).empty());
  EXPECT_FALSE(design.designRegistry().registry().all_of<DesignBlockPinAccessGroups>(pin.entity()));
}

}  // namespace
}  // namespace eccdb
