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

}  // namespace
}  // namespace eccdb
