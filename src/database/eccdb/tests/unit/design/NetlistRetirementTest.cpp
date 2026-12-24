// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <array>
#include <stdexcept>

#include "DesignTestFixture.h"
#include "design/floorplan/model/DefFloorplanComponents.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/routing/RoutingService.h"

namespace eccdb {
namespace {

class NetlistRetirementTest : public DesignStorageTest
{
 protected:
  DatabaseContext context{design};
  ConnectivityService service{context};
};

TEST_F(NetlistRetirementTest, DeletesAWholeChainAndDetachesOnlyItsExplicitSupplyPins)
{
  auto& graph = design.netlistStorage();
  const auto supply_term = library.masterTermStorage().createMasterTerm(
      master, LibraryMasterTerm{.name = "VPWR", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kPower});
  const auto first = graph.createInstance(createInstance("first"));
  const auto second = graph.createInstance(createInstance("second"));
  const auto keep = graph.createInstance(createInstance("keep"));
  const auto signal = service.createNet(DesignNet{.name = "middle"});
  const auto rail = service.createNet(DesignNet{.name = "VDD", .use = DesignSignalUse::kPower}, true);
  const auto input = graph.findInstanceTerm(second, "A");
  const auto output = graph.findInstanceTerm(first, output_term);
  service.connect(input, signal);
  service.connect(output, signal);
  for (const auto inst : {first, second, keep}) {
    service.connect(graph.findInstanceTerm(inst, supply_term), rail);
  }
  const auto retained = graph.findInstanceTerm(keep, supply_term);
  const auto revision = context.revision();
  service.retireInstancesAndNets(std::array{first, second}, std::array{signal});
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_FALSE(graph.contains(first));
  EXPECT_FALSE(graph.contains(second));
  EXPECT_FALSE(graph.contains(input));
  EXPECT_FALSE(graph.contains(output));
  EXPECT_FALSE(graph.contains(signal));
  EXPECT_FALSE(graph.findInstance("first"));
  EXPECT_FALSE(graph.findRegularNet("middle"));
  ASSERT_EQ(graph.instanceTerms(rail).size(), 1U);
  EXPECT_EQ(graph.instanceTerms(rail).front(), retained);
  EXPECT_EQ(graph.instanceTerm(retained).special_net, rail);
  EXPECT_NO_THROW(design.validate());
}

TEST_F(NetlistRetirementTest, StaleDuplicateProtectedAndConnectedTargetsFailBeforeAnyDeletion)
{
  auto& graph = design.netlistStorage();
  const auto cell = graph.createInstance(createInstance("first"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  const auto net = service.createNet(DesignNet{.name = "signal"});
  service.connect(pin, net);
  const auto stale = graph.createInstance(createInstance("reused"));
  ASSERT_TRUE(graph.destroyInstance(stale));
  const auto live = graph.createInstance(createInstance("reused"));
  const auto protected_net = service.createNet(DesignNet{.name = "protected", .flags = DesignNetFlag::kUnmodeledRouting});
  const auto revision = context.revision();
  EXPECT_NO_THROW(service.retireInstancesAndNets({}, {}));
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell, stale}, std::array{net}), std::invalid_argument);
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell, cell}, std::array{net}), std::invalid_argument);
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, {}), std::invalid_argument);
  EXPECT_THROW(service.retireInstancesAndNets({}, std::array{net}), std::invalid_argument);
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, std::array{net, protected_net}), std::invalid_argument);
  EXPECT_FALSE(graph.destroyNet(protected_net));
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(graph.findInstance("first"), cell);
  EXPECT_EQ(graph.findInstance("reused"), live);
  EXPECT_EQ(graph.instanceTerm(pin).net, net);
  ASSERT_EQ(graph.instanceTerms(net).size(), 1U);
  EXPECT_EQ(graph.instanceTerms(net).front(), pin);
}

TEST_F(NetlistRetirementTest, PreservesAliasesOptionsAndObjectProperties)
{
  auto& graph = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto cell = graph.createInstance(createInstance("first"));
  const auto net = service.createNet(DesignNet{.name = "signal"});
  const auto tagged = service.createNet(DesignNet{.name = "tagged"});
  const auto alias = service.createNet(DesignNet{.name = "alias"});
  const auto options = service.createNet(DesignNet{.name = "options"});
  registry.emplace<DesignObjectProperties>(cell.entity());
  registry.emplace<DesignObjectProperties>(tagged.entity());
  graph.setNetAliases(alias, DesignNetAliases{.names = {"another_name"}});
  graph.setNetOptions(options, DesignNetOptions{.flags = DesignNetOptionsFlag::kHasStyle, .style = 0});
  const auto revision = context.revision();
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, std::array{net}), std::invalid_argument);
  for (const auto protected_net : {tagged, alias, options}) {
    EXPECT_THROW(service.retireInstancesAndNets({}, std::array{net, protected_net}), std::invalid_argument);
    EXPECT_TRUE(graph.contains(protected_net));
  }
  EXPECT_TRUE(graph.contains(cell));
  EXPECT_TRUE(graph.contains(net));
  EXPECT_EQ(context.revision(), revision);
}

TEST_F(NetlistRetirementTest, RejectsDanglingDefPinPropertiesAndUnmodeledWildcardSupply)
{
  auto& graph = design.netlistStorage();
  const auto cell = graph.createInstance(createInstance("first"));
  auto& properties = design.floorplanStorage().editDefExtensions().pin_properties;
  properties.push_back({.instance = "first", .pin = "A"});
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, {}), std::invalid_argument);
  properties.clear();
  const auto rail
      = service.createNet(DesignNet{.name = "VDD", .use = DesignSignalUse::kPower, .flags = DesignNetFlag::kUnmodeledRouting}, true);
  service.setSpecialNetWildcards(rail, std::array{std::string_view{"A"}});
  const auto pin = graph.findInstanceTerm(cell, "A");
  ASSERT_EQ(graph.specialNetForInstanceTerm(pin), rail);
  EXPECT_FALSE(graph.instanceTerm(pin).special_net);
  const auto revision = context.revision();
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, {}), std::invalid_argument);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(graph.findInstance("first"), cell);
  EXPECT_EQ(graph.specialNetForInstanceTerm(pin), rail);
}

TEST_F(NetlistRetirementTest, RetiresDualBoundTermAndNotifiesImplicitSupply)
{
  struct NetObserver final : DatabaseObserver
  {
    void afterChange(const DatabaseChange& change) noexcept override
    {
      EXPECT_EQ(change.nets.size(), 3U);
      ++calls;
    }
    int calls = 0;
  };
  auto& graph = design.netlistStorage();
  const auto cell = graph.createInstance(createInstance("first"));
  const auto net = service.createNet(DesignNet{.name = "signal"});
  const auto vdd = service.createNet(DesignNet{.name = "VDD", .use = DesignSignalUse::kPower}, true);
  const auto vss = service.createNet(DesignNet{.name = "VSS", .use = DesignSignalUse::kGround}, true);
  const auto output = graph.findInstanceTerm(cell, output_term);
  service.connect(output, net);
  service.connect(output, vdd);
  service.setSpecialNetWildcards(vss, std::array{std::string_view{"A"}});
  NetObserver observer;
  context.addObserver(observer);
  service.retireInstancesAndNets(std::array{cell}, std::array{net});
  context.removeObserver(observer);
  EXPECT_EQ(observer.calls, 1);
  EXPECT_FALSE(graph.contains(net));
  EXPECT_FALSE(graph.contains(output));
  EXPECT_TRUE(graph.instanceTerms(vdd).empty());
  EXPECT_TRUE(graph.resolvedInstanceTerms(vss).empty());
  EXPECT_NO_THROW(design.validate());
}

TEST_F(NetlistRetirementTest, PublishesARouteAndRetirementTogetherOnlyForValidLiveTargets)
{
  struct RetirementObserver final : DatabaseObserver
  {
    void beforeChange(const DatabaseChange& change) noexcept override
    {
      ++before;
      EXPECT_EQ(change.nets.size(), 2U);
      EXPECT_TRUE(includes(change.domains, DatabaseChangeDomain::kRouting));
      EXPECT_TRUE(includes(change.domains, DatabaseChangeDomain::kConnectivity));
    }
    void afterChange(const DatabaseChange& change) noexcept override
    {
      ++after;
      EXPECT_EQ(change.nets.size(), 2U);
    }
    int before = 0;
    int after = 0;
  };
  auto& graph = design.netlistStorage();
  const auto net = service.createNet(DesignNet{.name = "retiring"});
  const auto stale = service.createNet(DesignNet{.name = "stale"});
  ASSERT_TRUE(service.deleteNet(stale));
  const auto source = service.createNet(DesignNet{.name = "source"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = source, .status = DesignWireStatus::kRouted});
  const auto revision = context.revision();
  RetirementObserver observer;
  context.addObserver(observer);
  for (const auto invalid : {stale, net, DesignNetId{}}) {
    const std::array routes{RoutedNetResult{.net = invalid, .outcome = RoutedResultOutcome::kPreserve}};
    EXPECT_THROW(service.retireInstancesAndNets({}, std::array{net}, routes), std::invalid_argument);
  }
  EXPECT_EQ(observer.before, 0);
  EXPECT_EQ(observer.after, 0);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(design.routingStorage().wireIds(source).front(), wire);
  const std::array routes{RoutedNetResult{.net = source, .outcome = RoutedResultOutcome::kClear}};
  service.retireInstancesAndNets({}, std::array{net}, routes);
  context.removeObserver(observer);
  EXPECT_TRUE(design.routingStorage().wireIds(source).empty());
  EXPECT_FALSE(graph.contains(net));
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_EQ(observer.before, 1);
  EXPECT_EQ(observer.after, 1);
}

TEST_F(NetlistRetirementTest, LateRouteValidationFailurePreservesIdsConnectionsAndExistingWire)
{
  auto& graph = design.netlistStorage();
  const auto cell = graph.createInstance(createInstance("first"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  const auto net = service.createNet(DesignNet{.name = "signal"});
  service.connect(pin, net);
  const auto source = service.createNet(DesignNet{.name = "source"});
  const auto target = service.createNet(DesignNet{.name = "target"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = source, .status = DesignWireStatus::kRouted});
  const auto revision = context.revision();
  // The second, invalid replacement fails after staging an earlier clear.
  const std::array routes{RoutedNetResult{.net = source, .outcome = RoutedResultOutcome::kClear},
                          RoutedNetResult{.net = target, .outcome = RoutedResultOutcome::kReplace}};
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, std::array{net}, routes), std::invalid_argument);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(graph.findInstance("first"), cell);
  EXPECT_EQ(graph.instanceTerm(pin).net, net);
  ASSERT_EQ(graph.instanceTerms(net).size(), 1U);
  EXPECT_EQ(graph.instanceTerms(net).front(), pin);
  ASSERT_EQ(design.routingStorage().wireIds(source).size(), 1U);
  EXPECT_EQ(design.routingStorage().wireIds(source).front(), wire);
}

TEST_F(NetlistRetirementTest, RouteOnlyCommitChecksKindProtectionAndOutcomeBeforeClearing)
{
  auto& routing = design.routingStorage();
  const auto live = service.createNet({.name = "live"});
  const auto special = service.createNet({.name = "VDD", .use = DesignSignalUse::kPower}, true);
  const auto protected_net = service.createNet({.name = "opaque", .flags = DesignNetFlag::kUnmodeledRouting});
  const auto wire = routing.createWire({.net = live, .status = DesignWireStatus::kRouted});
  const auto revision = context.revision();
  const RoutedNetResult clear{.net = live, .outcome = RoutedResultOutcome::kClear};
  for (const auto invalid : {RoutedNetResult{.net = special, .outcome = RoutedResultOutcome::kClear},
                             RoutedNetResult{.net = protected_net, .outcome = RoutedResultOutcome::kClear},
                             RoutedNetResult{.net = live, .outcome = RoutedResultOutcome::kPreserve},
                             RoutedNetResult{.net = live, .outcome = RoutedResultOutcome::kSkipped},
                             RoutedNetResult{.net = live, .outcome = RoutedResultOutcome::kFailed}}) {
    EXPECT_THROW(service.retireInstancesAndNets({}, {}, std::array{invalid}), std::invalid_argument);
    EXPECT_TRUE(routing.contains(wire));
    EXPECT_EQ(context.revision(), revision);
  }
  service.retireInstancesAndNets({}, {}, std::array{clear});
  EXPECT_FALSE(routing.contains(wire));
  EXPECT_TRUE(routing.wireIds(live).empty());
  EXPECT_TRUE(design.netlistStorage().contains(live));
  EXPECT_EQ(context.revision(), revision + 1);
}

TEST_F(NetlistRetirementTest, PinPropertiesProtectOnlyTheirOwningCellAndTerminal)
{
  auto& graph = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto cell = graph.createInstance(createInstance("retire"));
  const auto keeper = graph.createInstance(createInstance("keep"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  const auto spare = service.createNet({.name = "unused"});
  EXPECT_THROW(service.retireInstancesAndNets({}, std::array{spare, spare}), std::invalid_argument);
  auto& properties = design.floorplanStorage().editDefExtensions().pin_properties;
  properties.push_back({.instance = "PIN", .pin = "IO"});
  properties.push_back({.instance = "keep", .pin = "A"});
  service.retireInstancesAndNets({}, std::array{spare});
  EXPECT_FALSE(graph.contains(spare));
  const auto revision = context.revision();
  registry.emplace<DesignObjectProperties>(pin.entity());
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, {}), std::invalid_argument);
  EXPECT_EQ(context.revision(), revision);
  ASSERT_TRUE(graph.contains(pin));
  registry.remove<DesignObjectProperties>(pin.entity());
  service.retireInstancesAndNets(std::array{cell}, {});
  EXPECT_FALSE(graph.contains(cell));
  EXPECT_TRUE(graph.contains(keeper));
  EXPECT_EQ(properties.size(), 2u);
  EXPECT_EQ(context.revision(), revision + 1);
}

TEST_F(NetlistRetirementTest, RejectsFixedCoverWeightedAndSignalSpecialConnections)
{
  auto& graph = design.netlistStorage();
  const auto spare = service.createNet({.name = "spare"});
  const auto special = service.createNet({.name = "clock", .use = DesignSignalUse::kSignal}, true);
  auto fixed = createInstance("fixed");
  fixed.placement_status = DesignPlacementStatus::kFixed;
  auto cover = createInstance("cover");
  cover.placement_status = DesignPlacementStatus::kCover;
  auto weighted = createInstance("weighted");
  weighted.flags = DesignInstanceFlag::kHasWeight;
  weighted.weight = 3;
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  service.connect(pin, special);
  const auto revision = context.revision();
  for (const auto protected_cell : {graph.createInstance(fixed), graph.createInstance(cover), graph.createInstance(weighted), cell}) {
    EXPECT_THROW(service.retireInstancesAndNets(std::array{protected_cell}, std::array{spare}), std::invalid_argument);
    EXPECT_TRUE(graph.contains(protected_cell));
    EXPECT_TRUE(graph.contains(spare));
    EXPECT_EQ(context.revision(), revision);
  }
  EXPECT_EQ(graph.instanceTerm(pin).special_net, special);
  EXPECT_NO_THROW(design.validate());
}

TEST_F(NetlistRetirementTest, RejectsForeignAndRepeatedTerminalsInRestoredInstanceMemberships)
{
  auto& graph = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto other = graph.createInstance(createInstance("other"));
  const auto input = graph.findInstanceTerm(cell, "A");
  const auto output = graph.findInstanceTerm(cell, "Y");
  const auto foreign = graph.findInstanceTerm(other, "A");
  const auto signal = service.createNet({.name = "signal"});
  const auto supply = service.createNet({.name = "VSS", .use = DesignSignalUse::kGround}, true);
  service.connect(input, signal);
  service.connect(output, supply);
  const auto revision = context.revision();
  for (const auto extra : {foreign, input, output}) {
    registry.get<DesignInstanceTerms>(cell.entity()).values.push_back(extra);
    EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, std::array{signal}), std::invalid_argument);
    ASSERT_TRUE(graph.contains(cell));
    registry.get<DesignInstanceTerms>(cell.entity()).values.pop_back();
    EXPECT_EQ(context.revision(), revision);
    EXPECT_EQ(graph.instanceTerm(input).net, signal);
    EXPECT_EQ(graph.instanceTerm(output).special_net, supply);
    EXPECT_EQ(graph.instanceTerm(foreign).instance, other);
  }
  EXPECT_NO_THROW(design.validate());
}

TEST_F(NetlistRetirementTest, MissingOrMisdirectedReverseLinksAbortTheWholeRetirement)
{
  auto& graph = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  const auto signal = service.createNet({.name = "middle"});
  const auto other = service.createNet({.name = "other"});
  const auto supply = service.createNet({.name = "VSS", .use = DesignSignalUse::kGround}, true);
  service.connect(pin, signal);
  service.connect(pin, supply);
  const auto revision = context.revision();
  const auto unrelated = graph.findInstanceTerm(cell, "Y");
  registry.get<DesignNetInstanceTerms>(supply.entity()).append(unrelated);
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, std::array{signal}), std::invalid_argument);
  ASSERT_TRUE(graph.contains(pin));
  EXPECT_EQ(context.revision(), revision);
  registry.get<DesignNetInstanceTerms>(supply.entity()).erase(unrelated);
  for (const auto owner : {signal, supply}) {
    registry.get<DesignNetInstanceTerms>(owner.entity()).erase(pin);
    EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, std::array{signal, other}), std::invalid_argument);
    ASSERT_TRUE(graph.contains(owner));
    ASSERT_TRUE(graph.contains(pin));
    EXPECT_EQ(context.revision(), revision);
    EXPECT_EQ(graph.instanceTerm(pin).net, signal);
    EXPECT_EQ(graph.instanceTerm(pin).special_net, supply);
    registry.get<DesignNetInstanceTerms>(owner.entity()).append(pin);
  }
  auto& term = registry.get<DesignInstanceTerm>(pin.entity());
  term.net = other;
  EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, std::array{signal, other}), std::invalid_argument);
  ASSERT_TRUE(graph.contains(pin));
  term.net = signal;
  EXPECT_EQ(context.revision(), revision);
  EXPECT_NO_THROW(design.validate());
  service.retireInstancesAndNets(std::array{cell}, std::array{signal, other});
  EXPECT_FALSE(graph.contains(cell));
  EXPECT_FALSE(graph.contains(signal));
  EXPECT_TRUE(graph.instanceTerms(supply).empty());
}

TEST_F(NetlistRetirementTest, RejectsStaleOrRegularReferencesInRestoredSupplyBindings)
{
  auto& graph = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto cell = graph.createInstance(createInstance("cell"));
  const auto pin = graph.findInstanceTerm(cell, "A");
  const auto signal = service.createNet({.name = "signal"});
  const auto stale = service.createNet({.name = "old"}, true);
  ASSERT_TRUE(service.deleteNet(stale));
  const auto revision = context.revision();
  for (const auto invalid : {stale, signal}) {
    registry.get<DesignInstanceTerm>(pin.entity()).special_net = invalid;
    EXPECT_THROW(service.retireInstancesAndNets(std::array{cell}, {}), std::invalid_argument);
    ASSERT_TRUE(graph.contains(pin));
    EXPECT_EQ(context.revision(), revision);
    EXPECT_EQ(graph.instanceTerm(pin).special_net, invalid);
  }
  registry.get<DesignInstanceTerm>(pin.entity()).special_net = {};
  EXPECT_NO_THROW(design.validate());
}

}  // namespace
}  // namespace eccdb
