// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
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

TEST_F(ConnectivityServiceTest, BlockRenameAndScopedReconnectPreserveIndependentSpecialRelation)
{
  auto& nets = design.netlistStorage();
  const auto term = service->createBlockTerm({.name = "IN"});
  const auto source = service->createNet({.name = "source"});
  const auto target = service->createNet({.name = "target"});
  const auto special = service->createNet({.name = "VDD"}, true);
  service->connect(term, source);
  service->connect(term, special);
  service->renameBlockTerm(term, "PORT");
  EXPECT_FALSE(nets.findBlockTerm("IN"));
  EXPECT_EQ(nets.findBlockTerm("PORT"), term);
  const auto revision = context->revision();
  service->connect(term, source);
  EXPECT_THROW(service->reconnect(term, target, std::array{target}), std::invalid_argument);
  EXPECT_THROW(service->disconnect(term, target), std::invalid_argument);
  EXPECT_EQ(context->revision(), revision);
  EXPECT_EQ(nets.blockTerm(term).net, source);
  service->reconnect(term, target, std::array{source});
  EXPECT_TRUE(nets.blockTerms(source).empty());
  EXPECT_EQ(nets.blockTerm(term).special_net, special);
  service->disconnect(term, special);
  EXPECT_FALSE(nets.blockTerm(term).special_net);
  EXPECT_EQ(nets.blockTerm(term).net, target);
  service->disconnect(term);
  EXPECT_TRUE(nets.blockTerms(target).empty());
  service->disconnect(term);
  EXPECT_EQ(context->revision(), revision + 3);
  ASSERT_TRUE(service->deleteBlockTerm(term));
  EXPECT_FALSE(service->deleteBlockTerm(term));
  EXPECT_THROW(service->renameBlockTerm(term, "STALE"), std::invalid_argument);
}

TEST_F(ConnectivityServiceTest, DisconnectAllDetachesBothEndpointKindsButOnlyFromRequestedNet)
{
  auto& nets = design.netlistStorage();
  const auto instance = nets.createInstance(createInstance("u1"));
  const auto pin = nets.findInstanceTerm(instance, "A");
  const auto port = service->createBlockTerm({.name = "IN"});
  const auto regular = service->createNet({.name = "signal"});
  const auto special = service->createNet({.name = "VDD"}, true);
  for (const auto net : {regular, special}) {
    service->connect(pin, net);
    service->connect(port, net);
  }
  const auto revision = context->revision();
  service->disconnectAll(regular);
  service->disconnectAll(regular);
  EXPECT_EQ(context->revision(), revision + 1);
  EXPECT_FALSE(nets.instanceTerm(pin).net);
  EXPECT_FALSE(nets.blockTerm(port).net);
  EXPECT_EQ(nets.instanceTerm(pin).special_net, special);
  EXPECT_EQ(nets.blockTerm(port).special_net, special);
  EXPECT_THROW(service->disconnect(pin, regular), std::invalid_argument);
  service->disconnect(pin, special);
  service->disconnect(pin);
  EXPECT_TRUE(nets.instanceTerms(special).empty());
  EXPECT_EQ(nets.blockTerms(special).size(), 1u);
  EXPECT_EQ(context->revision(), revision + 2);
}

TEST_F(ConnectivityServiceTest, SpecialSelectorsDeduplicateAndCanBeReorderedUsingBorrowedNames)
{
  auto& nets = design.netlistStorage();
  const auto regular = service->createNet({.name = "signal"});
  const auto special = service->createNet({.name = "VDD"}, true);
  const std::array<std::string_view, 3> names{"A", "B", "A"};
  EXPECT_THROW(service->setSpecialNetWildcards(regular, names), std::invalid_argument);
  const auto revision = context->revision();
  service->setSpecialNetWildcards(special, {});
  service->setSpecialNetWildcards(special, names);
  service->setSpecialNetWildcards(special, names);
  const std::array<std::string_view, 2> invalid{"C", ""};
  EXPECT_THROW(service->setSpecialNetWildcards(special, invalid), std::invalid_argument);
  EXPECT_EQ(context->revision(), revision + 1);
  const auto* before = nets.specialNetWildcard(special);
  ASSERT_NE(before, nullptr);
  ASSERT_EQ(before->selectors.size(), 2u);
  const std::array<std::string_view, 2> reversed{before->selectors[1].term_name, before->selectors[0].term_name};
  service->setSpecialNetWildcards(special, reversed);
  const auto* after = nets.specialNetWildcard(special);
  ASSERT_NE(after, nullptr);
  ASSERT_EQ(after->selectors.size(), 2u);
  EXPECT_EQ(after->selectors[0].term_name, "B");
  EXPECT_EQ(after->selectors[1].term_name, "A");
  service->disconnectAll(special);
  EXPECT_EQ(nets.specialNetWildcard(special), nullptr);
  EXPECT_EQ(context->revision(), revision + 3);
}

TEST_F(ConnectivityServiceTest, NetPropertiesAndOptionsValidateNetKindAndEndpointCountBeforePublishing)
{
  auto& nets = design.netlistStorage();
  const auto regular = service->createNet({.name = "signal"});
  const auto special = service->createNet({.name = "VDD"}, true);
  const auto port = service->createBlockTerm({.name = "IN"});
  const auto instance = nets.createInstance(createInstance("u1"));
  const auto pin = nets.findInstanceTerm(instance, "A");
  auto properties = nets.net(regular);
  properties.flags |= DesignNetFlag::kMustJoin;
  EXPECT_THROW(service->setNetProperties(regular, properties), std::invalid_argument);
  service->connect(pin, regular);
  service->connect(port, regular);
  EXPECT_THROW(service->setNetProperties(regular, properties), std::invalid_argument);
  EXPECT_EQ(nets.net(regular).flags & DesignNetFlag::kMustJoin, 0u);
  service->disconnect(port, regular);
  service->setNetProperties(regular, properties);
  EXPECT_THROW(service->disconnectAll(regular), std::invalid_argument);
  EXPECT_EQ(nets.instanceTerm(pin).net, regular);
  const DesignNetOptions voltage{.flags = DesignNetOptionsFlag::kHasVoltage, .voltage = 900};
  EXPECT_THROW(service->setNetOptions(regular, voltage), std::invalid_argument);
  service->setNetOptions(special, voltage);
  ASSERT_NE(nets.netOptions(special), nullptr);
  EXPECT_EQ(nets.netOptions(special)->voltage, 900);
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

TEST_F(ConnectivityServiceTest, MatchingBlockReplacementRepairsStaleTargetReverseMembership)
{
  struct Observer final : DatabaseObserver
  {
    void afterChange(const DatabaseChange& change) noexcept override
    {
      ++count;
      domains = change.domains;
      nets.assign(change.nets.begin(), change.nets.end());
    }
    unsigned count = 0;
    DatabaseChangeDomain domains = DatabaseChangeDomain::kNone;
    std::vector<DesignNetId> nets;
  } observer;

  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto target = service->createNet({.name = "target"});
  const auto source = service->createNet({.name = "source"});
  const auto port = service->createBlockTerm({.name = "IN"});
  service->connect(port, source);
  registry.get_or_emplace<DesignNetBlockTerms>(target.entity()).append(port);
  ASSERT_EQ(netlist.blockTerm(port).net, source);
  ASSERT_TRUE(std::ranges::equal(netlist.blockTerms(target), std::array{port}));
  ASSERT_TRUE(std::ranges::equal(netlist.blockTerms(source), std::array{port}));

  const auto revision = context->revision();
  context->addObserver(observer);
  service->replaceNetConnections(target, {}, std::array{port}, std::array{source});
  EXPECT_EQ(observer.count, 1u);
  service->replaceNetConnections(target, {}, std::array{port}, std::array{source});
  context->removeObserver(observer);

  EXPECT_EQ(netlist.blockTerm(port).net, target);
  EXPECT_TRUE(std::ranges::equal(netlist.blockTerms(target), std::array{port}));
  EXPECT_TRUE(netlist.blockTerms(source).empty());
  EXPECT_EQ(observer.count, 1u);
  EXPECT_EQ(observer.domains, DatabaseChangeDomain::kConnectivity | DatabaseChangeDomain::kGeometry);
  EXPECT_TRUE(std::ranges::is_permutation(observer.nets, std::array{target, source}));
  EXPECT_EQ(context->revision(), revision + 1);
  EXPECT_NO_THROW(design.validate());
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

TEST_F(ConnectivityServiceTest, RejectsStaleOrWrongKindSourcesBeforeMovingAnyEndpoint)
{
  auto& graph = design.netlistStorage();
  const auto instance = graph.createInstance(createInstance("cell"));
  const auto pin = graph.findInstanceTerm(instance, "A");
  const auto port = service->createBlockTerm({.name = "IN"});
  const auto old = service->createNet({.name = "old"});
  const auto target = service->createNet({.name = "target"});
  const auto special = service->createNet({.name = "rail"}, true);
  const auto stale = service->createNet({.name = "stale"});
  ASSERT_TRUE(service->deleteNet(stale));
  EXPECT_FALSE(service->deleteNet(stale));
  service->connect(pin, old);
  service->connect(port, old);
  const auto revision = context->revision();
  service->reconnect(pin, old);
  EXPECT_EQ(context->revision(), revision);
  for (const auto incompatible : {stale, special}) {
    const std::array allowed{old, incompatible};
    EXPECT_THROW(service->reconnect(pin, target, allowed), std::invalid_argument);
    EXPECT_THROW(service->reconnect(port, target, allowed), std::invalid_argument);
    EXPECT_THROW(service->replaceNetConnections(target, std::array{pin}, std::array{port}, allowed), std::invalid_argument);
  }
  EXPECT_THROW(service->replaceNetConnections(target, std::array{DesignInstanceTermId{}}, {}), std::invalid_argument);
  EXPECT_THROW(service->replaceNetConnections(target, {}, std::array{DesignBlockTermId{}}), std::invalid_argument);
  EXPECT_THROW(service->replaceNetConnections(target, {}, std::array{port, port}), std::invalid_argument);
  EXPECT_THROW(service->replaceNetConnections(stale, {}, {}), std::invalid_argument);
  EXPECT_EQ(context->revision(), revision);
  EXPECT_EQ(graph.instanceTerm(pin).net, old);
  EXPECT_EQ(graph.blockTerm(port).net, old);
  EXPECT_TRUE(graph.instanceTerms(target).empty());
  EXPECT_TRUE(graph.blockTerms(target).empty());
  EXPECT_NO_THROW(design.validate());
}

TEST_F(ConnectivityServiceTest, PublishesOnlyChangedEndpointSetsAndPreservesRegularBindings)
{
  struct Observer final : DatabaseObserver
  {
    void afterChange(const DatabaseChange& change) noexcept override
    {
      geometry.push_back(includes(change.domains, DatabaseChangeDomain::kGeometry));
      net_count = change.nets.size();
    }
    std::vector<bool> geometry;
    std::size_t net_count = 0;
  } observer;
  auto& graph = design.netlistStorage();
  const auto instance = graph.createInstance(createInstance("cell"));
  const auto input = graph.findInstanceTerm(instance, "A");
  const auto output = graph.findInstanceTerm(instance, "Y");
  const auto first = service->createBlockTerm({.name = "first"});
  const auto second = service->createBlockTerm({.name = "second"});
  const auto signal = service->createNet({.name = "signal"});
  const auto source = service->createNet({.name = "source"}, true);
  const auto target = service->createNet({.name = "target"}, true);
  service->connect(output, signal);
  service->connect(second, signal);
  service->connect(second, source);
  context->addObserver(observer);
  service->replaceNetConnections(target, std::array{input}, {});
  service->replaceNetConnections(target, std::array{output}, {});
  service->replaceNetConnections(target, std::array{output}, std::array{first});
  const auto revision = context->revision();
  service->replaceNetConnections(target, graph.instanceTerms(target), graph.blockTerms(target));
  EXPECT_THROW(service->replaceNetConnections(target, std::array{output}, std::array{second}, std::array{target}), std::invalid_argument);
  EXPECT_EQ(context->revision(), revision);
  EXPECT_EQ(graph.blockTerm(first).special_net, target);
  EXPECT_EQ(graph.blockTerm(second).special_net, source);
  service->replaceNetConnections(target, std::array{output}, std::array{second}, std::array{source});
  EXPECT_EQ(observer.net_count, 2u);
  EXPECT_TRUE(graph.blockTerms(source).empty());
  EXPECT_FALSE(graph.blockTerm(first).special_net);
  EXPECT_EQ(graph.blockTerm(second).special_net, target);
  service->replaceNetConnections(target, std::array{output}, {});
  context->removeObserver(observer);
  EXPECT_EQ(observer.geometry, (std::vector<bool>{false, false, true, true, true}));
  EXPECT_FALSE(graph.instanceTerm(input).special_net);
  EXPECT_EQ(graph.instanceTerm(output).special_net, target);
  EXPECT_EQ(graph.instanceTerm(output).net, signal);
  EXPECT_FALSE(graph.blockTerm(second).special_net);
  EXPECT_EQ(graph.blockTerm(second).net, signal);
  EXPECT_NO_THROW(design.validate());
}

TEST_F(ConnectivityServiceTest, ScopedBatchReplacementRetriesWithoutPublishingPartialEndpointChanges)
{
  struct Observer final : DatabaseObserver
  {
    void afterChange(const DatabaseChange& change) noexcept override
    {
      ++count;
      domains = change.domains;
      nets.assign(change.nets.begin(), change.nets.end());
      instances.assign(change.instances.begin(), change.instances.end());
    }
    unsigned count = 0;
    DatabaseChangeDomain domains = DatabaseChangeDomain::kNone;
    std::vector<DesignNetId> nets;
    std::vector<DesignInstanceId> instances;
  } observer;

  auto& graph = design.netlistStorage();
  const auto target = service->createNet({.name = "target"});
  const auto pin_source = service->createNet({.name = "pin_source"});
  const auto port_source = service->createNet({.name = "port_source"});
  const auto existing = graph.createInstance(createInstance("existing"));
  const auto incoming = graph.createInstance(createInstance("incoming"));
  const auto outgoing = graph.createInstance(createInstance("outgoing"));
  const auto kept_pin = graph.findInstanceTerm(existing, "A");
  const auto added_pin = graph.findInstanceTerm(existing, "Y");
  const auto moved_pin = graph.findInstanceTerm(incoming, "A");
  const auto spare_pin = graph.findInstanceTerm(incoming, "Y");
  const auto removed_pin = graph.findInstanceTerm(outgoing, "A");
  const auto kept_port = service->createBlockTerm({.name = "kept"});
  const auto added_port = service->createBlockTerm({.name = "added"});
  const auto moved_port = service->createBlockTerm({.name = "moved"});
  const auto spare_port = service->createBlockTerm({.name = "spare"});
  const auto removed_port = service->createBlockTerm({.name = "removed"});
  const std::array old_pins{removed_pin, kept_pin};
  const std::array old_ports{kept_port, removed_port};
  const std::array source_pins{moved_pin, spare_pin};
  const std::array source_ports{spare_port, moved_port};
  service->replaceNetConnections(target, old_pins, old_ports);
  service->replaceNetConnections(pin_source, source_pins, {});
  service->replaceNetConnections(port_source, {}, source_ports);

  const auto expect_connections = [&](DesignNetId net, std::span<const DesignInstanceTermId> pins,
                                      std::span<const DesignBlockTermId> ports) {
    EXPECT_TRUE(std::ranges::equal(graph.instanceTerms(net), pins));
    EXPECT_TRUE(std::ranges::equal(graph.blockTerms(net), ports));
    for (const auto pin : pins) EXPECT_EQ(graph.instanceTerm(pin).net, net);
    for (const auto port : ports) EXPECT_EQ(graph.blockTerm(port).net, net);
  };
  const std::array pins{added_pin, kept_pin, moved_pin};
  const std::array ports{added_port, kept_port, moved_port};
  const auto revision = context->revision();
  const auto epoch = design.designRegistry().geometryEpoch();
  context->addObserver(observer);
  for (const auto allowed : {port_source, pin_source}) {
    EXPECT_THROW(service->replaceNetConnections(target, pins, ports, std::array{allowed}), std::invalid_argument);
    expect_connections(target, old_pins, old_ports);
    expect_connections(pin_source, source_pins, {});
    expect_connections(port_source, {}, source_ports);
    EXPECT_FALSE(graph.instanceTerm(added_pin).net);
    EXPECT_FALSE(graph.blockTerm(added_port).net);
    EXPECT_EQ(observer.count, 0u);
    EXPECT_EQ(context->revision(), revision);
    EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  }

  const std::array allowed{pin_source, port_source};
  service->replaceNetConnections(target, pins, ports, allowed);
  expect_connections(target, pins, ports);
  expect_connections(pin_source, std::array{spare_pin}, {});
  expect_connections(port_source, {}, std::array{spare_port});
  EXPECT_FALSE(graph.instanceTerm(removed_pin).net);
  EXPECT_FALSE(graph.blockTerm(removed_port).net);
  EXPECT_EQ(observer.count, 1u);
  EXPECT_EQ(observer.domains, DatabaseChangeDomain::kConnectivity | DatabaseChangeDomain::kGeometry);
  EXPECT_TRUE(std::ranges::is_permutation(observer.nets, std::array{target, pin_source, port_source}));
  EXPECT_TRUE(std::ranges::is_permutation(observer.instances, std::array{existing, incoming, outgoing}));

  service->replaceNetConnections(target, pins, ports, allowed);
  service->reconnect(moved_pin, target, allowed);
  service->reconnect(moved_port, target, allowed);
  context->removeObserver(observer);
  EXPECT_EQ(observer.count, 1u);
  EXPECT_EQ(context->revision(), revision + 1);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 1);
  EXPECT_NO_THROW(design.validate());
}

TEST_F(ConnectivityServiceTest, MatchingResolvedBatchPreservesWildcardUntilMembershipChanges)
{
  auto& graph = design.netlistStorage();
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto input = graph.findInstanceTerm(cell, "A");
  const auto output = graph.findInstanceTerm(cell, "Y");
  const auto port = service->createBlockTerm({.name = "supply"});
  const auto rail = service->createNet({.name = "rail"}, true);
  const auto signal = service->createNet({.name = "signal"});
  service->replaceNetConnections(signal, std::array{input, output}, std::array{port});
  service->setSpecialNetWildcards(rail, std::array<std::string_view, 1>{"A"});
  service->connect(port, rail);
  const auto revision = context->revision();
  service->replaceNetConnections(rail, std::array{input}, std::array{port});
  EXPECT_EQ(context->revision(), revision);
  EXPECT_NE(graph.specialNetWildcard(rail), nullptr);
  EXPECT_TRUE(graph.instanceTerms(rail).empty());
  EXPECT_FALSE(graph.instanceTerm(input).special_net);
  EXPECT_EQ(graph.specialNetForInstanceTerm(input), rail);

  const auto next = graph.createInstance(createInstance("next"));
  const auto next_input = graph.findInstanceTerm(next, "A");
  EXPECT_EQ(graph.specialNetForInstanceTerm(next_input), rail);
  const std::array replacement{input, output};
  service->replaceNetConnections(rail, replacement, {});
  EXPECT_EQ(context->revision(), revision + 1);
  EXPECT_EQ(graph.specialNetWildcard(rail), nullptr);
  EXPECT_FALSE(graph.specialNetForInstanceTerm(next_input));
  EXPECT_TRUE(std::ranges::equal(graph.instanceTerms(rail), replacement));
  EXPECT_TRUE(graph.blockTerms(rail).empty());
  EXPECT_FALSE(graph.blockTerm(port).special_net);
  EXPECT_TRUE(std::ranges::equal(graph.instanceTerms(signal), replacement));
  EXPECT_TRUE(std::ranges::equal(graph.blockTerms(signal), std::array{port}));
  EXPECT_EQ(graph.blockTerm(port).net, signal);
  for (const auto pin : replacement) {
    EXPECT_EQ(graph.instanceTerm(pin).special_net, rail);
    EXPECT_EQ(graph.instanceTerm(pin).net, signal);
  }
  EXPECT_NO_THROW(design.validate());
}

TEST_F(ConnectivityServiceTest, MustJoinReplacementRequiresOnePinAndNoPort)
{
  auto& graph = design.netlistStorage();
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto input = graph.findInstanceTerm(cell, "A");
  const auto output = graph.findInstanceTerm(cell, "Y");
  const auto port = service->createBlockTerm({.name = "IN"});
  const auto special = service->createNet({.name = "VSS"}, true);
  const auto joined = service->createNet({.name = "joined", .flags = DesignNetFlag::kMustJoin});
  service->connect(input, joined);
  service->connect(output, special);
  auto properties = graph.net(special);
  properties.flags |= DesignNetFlag::kMustJoin;
  const auto revision = context->revision();
  EXPECT_THROW(service->setNetProperties(special, properties), std::invalid_argument);
  EXPECT_THROW(service->replaceNetConnections(joined, std::array{output}, std::array{port}), std::invalid_argument);
  EXPECT_THROW(service->replaceNetConnections(joined, {}, {}), std::invalid_argument);
  EXPECT_EQ(context->revision(), revision);
  EXPECT_EQ(graph.instanceTerm(input).net, joined);
  EXPECT_FALSE(graph.blockTerm(port).net);
  service->replaceNetConnections(joined, std::array{output}, {});
  service->setNetProperties(joined, graph.net(joined));
  EXPECT_FALSE(graph.instanceTerm(input).net);
  EXPECT_EQ(graph.instanceTerm(output).net, joined);
  EXPECT_EQ(graph.instanceTerm(output).special_net, special);
  EXPECT_NO_THROW(design.validate());
}

TEST_F(ConnectivityServiceTest, DisconnectsSpecialOnlyPinsAndBlockOnlyNets)
{
  auto& graph = design.netlistStorage();
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  const auto port = service->createBlockTerm({.name = "IN"});
  const auto rail = service->createNet({.name = "VSS"}, true);
  service->connect(pin, rail);
  service->connect(port, rail);
  const auto revision = context->revision();
  service->disconnect(pin);
  EXPECT_FALSE(graph.instanceTerm(pin).special_net);
  EXPECT_EQ(graph.blockTerm(port).special_net, rail);
  service->disconnectAll(rail);
  EXPECT_FALSE(graph.blockTerm(port).special_net);
  EXPECT_TRUE(graph.blockTerms(rail).empty());
  EXPECT_EQ(context->revision(), revision + 2);
}

TEST_F(ConnectivityServiceTest, LatestWildcardWinsAcrossRebuildUntilAnExplicitBindingOverridesIt)
{
  auto& graph = design.netlistStorage();
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  const auto other = graph.findInstanceTerm(cell, "Y");
  const auto regular = service->createNet({.name = "signal"});
  const auto first = service->createNet({.name = "first"}, true);
  const auto last = service->createNet({.name = "last"}, true);
  EXPECT_THROW(graph.addSpecialNetWildcard(regular, "A"), std::invalid_argument);
  EXPECT_THROW(graph.addSpecialNetWildcard(first, ""), std::invalid_argument);
  EXPECT_EQ(graph.specialNetWildcard(first), nullptr);
  graph.addSpecialNetWildcard(first, "A");
  graph.addSpecialNetWildcard(first, "absent");
  graph.addSpecialNetWildcard(last, "A");
  graph.addSpecialNetWildcard(first, "A");
  EXPECT_EQ(graph.specialNetWildcard(first)->selectors.size(), 2u);
  EXPECT_EQ(graph.specialNetForInstanceTerm(pin), last);
  EXPECT_FALSE(graph.specialNetForInstanceTerm(other));
  graph.rebuildSpecialNetWildcards();
  EXPECT_TRUE(graph.resolvedInstanceTerms(first).empty());
  EXPECT_EQ(graph.resolvedInstanceTerms(last), std::vector{pin});
  service->connect(pin, first);
  EXPECT_EQ(graph.resolvedInstanceTerms(first), std::vector{pin});
  EXPECT_TRUE(graph.resolvedInstanceTerms(last).empty());
  service->disconnect(pin, first);
  EXPECT_EQ(graph.specialNetForInstanceTerm(pin), last);
  service->disconnectAll(last);
  EXPECT_EQ(graph.specialNetForInstanceTerm(pin), first);
  EXPECT_EQ(graph.resolvedInstanceTerms(first), std::vector{pin});
  EXPECT_NO_THROW(design.validate());
}

TEST_F(ConnectivityServiceTest, RebuildRejectsMalformedRestoredSelectorsWithoutLosingTheLiveIndex)
{
  auto& graph = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  const auto regular = service->createNet({.name = "signal"});
  const auto live = service->createNet({.name = "live"}, true);
  const auto restored = service->createNet({.name = "restored"}, true);
  graph.addSpecialNetWildcard(live, "A");
  const auto reject = [&](DesignNetId owner, DesignSpecialNetWildcard record) {
    registry.emplace<DesignSpecialNetWildcard>(owner.entity(), std::move(record));
    EXPECT_THROW(graph.rebuildSpecialNetWildcards(), std::logic_error);
    EXPECT_EQ(graph.specialNetForInstanceTerm(pin), live);
    registry.remove<DesignSpecialNetWildcard>(owner.entity());
  };
  constexpr auto limit = std::numeric_limits<std::uint64_t>::max();
  reject(regular, {.selectors = {{"A", 1}}});
  reject(restored, {});
  reject(restored, {.selectors = {{"", 1}}});
  reject(restored, {.selectors = {{"A", limit}}});
  registry.emplace<DesignSpecialNetWildcard>(restored.entity(), DesignSpecialNetWildcard{.selectors = {{"A", limit - 1}}});
  graph.rebuildSpecialNetWildcards();
  EXPECT_EQ(graph.specialNetForInstanceTerm(pin), restored);
  EXPECT_THROW(graph.addSpecialNetWildcard(live, "Y"), std::length_error);
  EXPECT_EQ(graph.specialNetWildcard(live)->selectors.size(), 1u);
  graph.clearSpecialNetWildcards(restored);
  graph.rebuildSpecialNetWildcards();
  graph.addSpecialNetWildcard(live, "Y");
  EXPECT_EQ(graph.specialNetForInstanceTerm(pin), live);
  EXPECT_EQ(graph.specialNetWildcard(live)->selectors.back().order, 1u);
  EXPECT_NO_THROW(design.validate());
}

TEST_F(ConnectivityServiceTest, WildcardsIgnoreMissingAndWrongKindRestoredMasterReferences)
{
  auto& graph = design.netlistStorage();
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  const auto rail = service->createNet({.name = "rail"}, true);
  graph.addSpecialNetWildcard(rail, "A");
  auto& term = design.designRegistry().registry().get<DesignInstanceTerm>(pin.entity());
  for (const auto invalid : {LibraryMasterTermId{}, LibraryMasterTermId{site.entity()}}) {
    term.master_term = invalid;
    EXPECT_FALSE(graph.specialNetForInstanceTerm(pin));
  }
  term.master_term = input_term;
  EXPECT_EQ(graph.specialNetForInstanceTerm(pin), rail);
  EXPECT_NO_THROW(design.validate());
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
