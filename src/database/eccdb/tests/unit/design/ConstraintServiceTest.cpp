// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <array>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

#include "DesignTestFixture.h"
#include "context/DatabaseContext.h"
#include "service/constraint/ConstraintService.h"

namespace eccdb {
namespace {

class ConstraintServiceTest : public DesignStorageTest
{
 protected:
  void SetUp() override
  {
    DesignStorageTest::SetUp();
    context = std::make_unique<DatabaseContext>(design);
    service = std::make_unique<ConstraintService>(*context);
  }

  std::unique_ptr<DatabaseContext> context;
  std::unique_ptr<ConstraintService> service;
};

TEST_F(ConstraintServiceTest, RegionRenameRejectsConflictsAndInvalidGeometryWithoutChangingLookup)
{
  auto& constraints = design.constraintStorage();
  const auto region = service->createRegion({.name = "OLD", .rectangles = {{0, 0, 10, 20}}});
  const auto other = service->createRegion({.name = "OTHER", .rectangles = {{10, 0, 20, 20}}});
  const DesignRegion guide{.name = "NEW", .type = DesignRegionType::kGuide, .rectangles = {{2, 3, 6, 7}}};
  service->updateRegion(region, guide);
  EXPECT_FALSE(constraints.findRegion("OLD"));
  EXPECT_EQ(constraints.findRegion("NEW"), region);
  for (const auto& invalid : {DesignRegion{.rectangles = guide.rectangles},
                              DesignRegion{.name = "OTHER", .rectangles = guide.rectangles},
                              DesignRegion{.name = "NEW", .type = static_cast<DesignRegionType>(255), .rectangles = guide.rectangles},
                              DesignRegion{.name = "NEW"},
                              DesignRegion{.name = "NEW", .rectangles = {{1, 2, 3, 4}, {1, 2, 1, 4}}}}) {
    EXPECT_THROW(service->updateRegion(region, invalid), std::invalid_argument);
    EXPECT_EQ(constraints.region(region).type, guide.type);
    EXPECT_EQ(constraints.region(region).rectangles, guide.rectangles);
    EXPECT_EQ(constraints.findRegion("OTHER"), other);
    EXPECT_EQ(constraints.findRegion("NEW"), region);
  }
  ASSERT_TRUE(service->deleteRegion(region));
  EXPECT_FALSE(service->deleteRegion(region));
  EXPECT_THROW(service->updateRegion(region, guide), std::invalid_argument);
  EXPECT_EQ(constraints.regions(), std::vector<DesignRegionId>{other});
}

TEST_F(ConstraintServiceTest, NamedRegionReassignmentAndClearingProtectOnlyCurrentReferences)
{
  auto& constraints = design.constraintStorage();
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto group = service->createGroup({.name = "G", .instances = {instance}});
  const auto first = service->createRegion({.name = "A", .rectangles = {{0, 0, 5, 5}}});
  const auto second = service->createRegion({.name = "B", .rectangles = {{5, 0, 10, 5}}});
  for (const auto region : {first, first, second}) {
    service->assignInstanceRegion(instance, region);
    service->assignGroupRegion(group, region);
    EXPECT_EQ(netlist.instance(instance).region, region);
    EXPECT_EQ(constraints.group(group).region, region);
    EXPECT_FALSE(constraints.destroyRegion(region));
  }
  ASSERT_TRUE(constraints.destroyRegion(first));
  EXPECT_THROW(service->assignInstanceRegion(instance, first), std::invalid_argument);
  EXPECT_THROW(service->assignGroupRegion(group, first), std::invalid_argument);
  EXPECT_TRUE(service->clearInstanceRegion(instance));
  EXPECT_FALSE(service->clearInstanceRegion(instance));
  EXPECT_FALSE(constraints.destroyRegion(second));
  service->assignGroupRegion(group, std::nullopt);
  EXPECT_FALSE(constraints.group(group).region);
  EXPECT_EQ(constraints.group(group).flags & DesignGroupFlag::kHasRegion, 0u);
  EXPECT_TRUE(constraints.destroyRegion(second));
  EXPECT_THROW(service->assignInstanceRegion({}, std::nullopt), std::invalid_argument);
}

TEST_F(ConstraintServiceTest, GroupAndBlockageReverseReferencesFollowIndependentOwnerChanges)
{
  auto& constraints = design.constraintStorage();
  auto& netlist = design.netlistStorage();
  const auto first = netlist.createInstance(createInstance("u1"));
  const auto second = netlist.createInstance(createInstance("u2"));
  const auto group = service->createGroup({.name = "G", .instances = {first, second}});
  DesignBlockage value{.flags = DesignBlockageFlag::kHasComponent, .component = first, .geometry = {.rects = {{1, 1, 5, 5}}}};
  const auto blockage = service->createBlockage(value);
  ASSERT_EQ(constraints.instanceConstraints(first).size(), 2u);
  service->replaceGroupMembers(group, std::array{second});
  ASSERT_EQ(constraints.instanceConstraints(first).size(), 1u);
  EXPECT_EQ(constraints.instanceConstraints(first).front(), blockage.entity());
  value.component = second;
  service->updateBlockage(blockage, value);
  service->updateBlockage(blockage, value);
  EXPECT_FALSE(constraints.referencesInstance(first));
  EXPECT_EQ(constraints.instanceConstraints(second).size(), 2u);
  constraints.validateRestoredState();
  constraints.rebuildInstanceReferences();
  EXPECT_FALSE(constraints.referencesInstance(first));
  EXPECT_EQ(constraints.instanceConstraints(second).size(), 2u);
  ASSERT_TRUE(service->deleteGroup(group));
  EXPECT_FALSE(service->deleteGroup(group));
  EXPECT_THROW(service->replaceGroupMembers(group, {}), std::invalid_argument);
  ASSERT_EQ(constraints.instanceConstraints(second).size(), 1u);
  EXPECT_EQ(constraints.instanceConstraints(second).front(), blockage.entity());
  service->updateBlockage(blockage, {.geometry = value.geometry});
  EXPECT_FALSE(constraints.referencesInstance(second));
  ASSERT_TRUE(service->deleteBlockage(blockage));
  EXPECT_FALSE(service->deleteBlockage(blockage));
  EXPECT_THROW(service->updateBlockage(blockage, value), std::invalid_argument);
}

TEST_F(ConstraintServiceTest, GroupRenameRejectsDanglingAndMismatchedRelationships)
{
  auto& constraints = design.constraintStorage();
  const auto region = service->createRegion({.name = "R", .rectangles = {{0, 0, 5, 5}}});
  const auto first = service->createGroup({.name = "A"});
  const auto second = service->createGroup({.name = "B"});
  service->updateGroup(first, {.name = "RENAMED"});
  EXPECT_FALSE(constraints.findGroup("A"));
  for (const auto& invalid : {DesignGroup{}, DesignGroup{.name = "B"}, DesignGroup{.name = "G", .flags = 1u << 31},
                              DesignGroup{.name = "G", .region = region}, DesignGroup{.name = "G", .flags = DesignGroupFlag::kHasRegion},
                              DesignGroup{.name = "G", .instances = {DesignInstanceId{}}},
                              DesignGroup{.name = "G", .instances = {DesignInstanceId{region.entity()}}}}) {
    EXPECT_THROW(service->updateGroup(first, invalid), std::invalid_argument);
  }
  ASSERT_TRUE(service->deleteRegion(region));
  EXPECT_THROW(service->updateGroup(first, {.name = "G", .flags = DesignGroupFlag::kHasRegion, .region = region}), std::invalid_argument);
  EXPECT_EQ(constraints.findGroup("RENAMED"), first);
  EXPECT_EQ(constraints.findGroup("B"), second);
  EXPECT_EQ(constraints.groupCount(), 2u);
}

TEST_F(ConstraintServiceTest, RegionAssignmentRepairsMismatchedRestoredPresenceFlags)
{
  auto& registry = design.designRegistry().registry();
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("owner"));
  const auto region = service->createRegion({.name = "fence", .rectangles = {{0, 0, 50, 100}}});
  const auto group = service->createGroup({.name = "group", .instances = {instance}});
  registry.get<DesignInstance>(instance.entity()).region = region;
  registry.get<DesignGroup>(group.entity()).region = region;
  service->assignInstanceRegion(instance, region);
  service->assignGroupRegion(group, region);
  EXPECT_NE(netlist.instance(instance).flags & DesignInstanceFlag::kHasRegion, 0u);
  EXPECT_NE(design.constraintStorage().group(group).flags & DesignGroupFlag::kHasRegion, 0u);
  EXPECT_NO_THROW(design.constraintStorage().validateRestoredState());
  registry.get<DesignInstance>(instance.entity()).region = {};
  ASSERT_TRUE(service->clearInstanceRegion(instance));
  EXPECT_EQ(netlist.instance(instance).flags & DesignInstanceFlag::kHasRegion, 0u);
  EXPECT_FALSE(service->clearInstanceRegion(instance));
}

TEST_F(ConstraintServiceTest, RestoredConstraintReferencesRequireLiveInstancesAndCanBeRebuiltAfterRepair)
{
  auto& constraints = design.constraintStorage();
  auto& registry = design.designRegistry().registry();
  auto& netlist = design.netlistStorage();
  const auto stale = netlist.createInstance(createInstance("retired"));
  ASSERT_TRUE(netlist.destroyInstance(stale));
  const auto owner = netlist.createInstance(createInstance("owner"));
  const auto group = service->createGroup({.name = "group", .instances = {owner}});
  const DesignBlockage value{.flags = DesignBlockageFlag::kHasComponent, .component = owner,
                             .geometry = {.rects = {{0, 0, 4, 5}}}};
  const auto blockage = service->createBlockage(value);
  ASSERT_TRUE(service->createBlockage({.geometry = value.geometry}));
  for (const auto invalid : {stale, DesignInstanceId{group.entity()}}) {
    SCOPED_TRACE(invalid.packed());
    auto replacement = value;
    replacement.component = invalid;
    EXPECT_THROW(service->updateBlockage(blockage, replacement), std::invalid_argument);
    EXPECT_THROW(service->replaceGroupMembers(group, std::array{invalid}), std::invalid_argument);
    EXPECT_EQ(constraints.blockage(blockage).component, owner);
    EXPECT_EQ(constraints.group(group).instances, std::vector<DesignInstanceId>{owner});
    registry.get<DesignBlockage>(blockage.entity()).component = invalid;
    EXPECT_THROW(constraints.validateRestoredState(), std::invalid_argument);
    EXPECT_THROW(constraints.rebuildInstanceReferences(), std::logic_error);
    registry.get<DesignBlockage>(blockage.entity()).component = owner;
    constraints.rebuildInstanceReferences();
    EXPECT_EQ(constraints.instanceConstraints(owner).size(), 2u);
  }
  EXPECT_NO_THROW(constraints.validateRestoredState());
  EXPECT_FALSE(constraints.destroyRegion(DesignRegionId{group.entity()}));
  EXPECT_THROW((void) constraints.region(DesignRegionId{group.entity()}), std::out_of_range);
  EXPECT_TRUE(constraints.destroyGroup(group));
  EXPECT_FALSE(constraints.destroyGroup(group));
  EXPECT_THROW((void) constraints.group(group), std::out_of_range);
  EXPECT_TRUE(constraints.destroyBlockage(blockage));
  EXPECT_THROW((void) constraints.blockage(blockage), std::out_of_range);
  EXPECT_FALSE(constraints.referencesInstance(owner));
}

TEST_F(ConstraintServiceTest, RestoredBlockagesValidateLayerKindsMeasuresAndPlacementOnlyOptions)
{
  using namespace DesignBlockageFlag;
  auto& constraints = design.constraintStorage();
  auto& registry = design.designRegistry().registry();
  const auto other = tech.registry().create();
  tech.registry().emplace<TechLayerInfo>(other, TechLayerInfo{.name = "OVERLAP"});
  const auto stale = tech.registry().create();
  tech.registry().destroy(stale);
  const PlanarGeometry geometry{.rects = {{0, 0, 5, 5}}};
  const auto id = service->createBlockage({.geometry = geometry});
  auto& stored = registry.get<DesignBlockage>(id.entity());
  const auto reject = [&](DesignBlockage invalid) {
    stored = invalid;
    EXPECT_THROW(constraints.validateRestoredState(), std::invalid_argument);
  };
  for (const auto bad : {TechLayerId{other}, TechLayerId{stale}}) {
    reject({.kind = DesignBlockageKind::kRouting, .flags = kHasLayer, .layer = bad, .geometry = geometry});
  }
  reject({.kind = DesignBlockageKind::kRouting, .flags = kHasLayer | kHasSpacing,
          .layer = layer, .spacing = -1, .geometry = geometry});
  reject({.kind = DesignBlockageKind::kRouting, .flags = kHasLayer | kHasDesignRuleWidth,
          .layer = layer, .design_rule_width = -1, .geometry = geometry});
  reject({.flags = kSlots, .geometry = geometry});
  reject({.geometry = {.polygons = {{.points = {{0, 0}, {3, 0}, {3, 2}, {0, 2}}}}}});
  reject({.partial = 1.0, .geometry = geometry});
  for (const auto partial : {-1.0, 101.0}) {
    reject({.flags = kHasPartial, .partial = partial, .geometry = geometry});
  }
  stored = {.flags = kHasPartial, .partial = 50.0, .geometry = geometry};
  EXPECT_NO_THROW(constraints.validateRestoredState());
}

TEST_F(ConstraintServiceTest, RemovingGroupMissingFromRestoredReverseListKeepsOtherConstraints)
{
  auto& constraints = design.constraintStorage();
  const auto owner = design.netlistStorage().createInstance(createInstance("owner"));
  const auto group = service->createGroup({.name = "group", .instances = {owner}});
  const auto sibling = service->createGroup({.name = "sibling", .instances = {owner}});
  auto& registry = design.designRegistry().registry();
  registry.get<DesignInstanceConstraintReferences>(owner.entity()).values = {sibling.entity()};
  ASSERT_TRUE(service->deleteGroup(group));
  ASSERT_EQ(constraints.instanceConstraints(owner).size(), 1u);
  EXPECT_EQ(constraints.instanceConstraints(owner).front(), sibling.entity());
  EXPECT_TRUE(constraints.contains(sibling));
  EXPECT_FALSE(design.netlistStorage().destroyInstance(owner));
}

void failConstraintConstruction()
{
  throw std::runtime_error("injected constraint construction failure");
}

TEST_F(ConstraintServiceTest, FailedConstraintConstructionReleasesEntitiesWithoutPublishingReferences)
{
  auto& registry = design.designRegistry().registry();
  auto& constraints = design.constraintStorage();
  const auto member = design.netlistStorage().createInstance(createInstance("member"));
  const auto live = registry.storage<DesignEntity>().free_list();
  const auto revision = context->revision();
  const auto epoch = design.designRegistry().geometryEpoch();
  entt::scoped_connection region{registry.on_construct<DesignRegion>().connect<&failConstraintConstruction>()};
  entt::scoped_connection group{registry.on_construct<DesignGroup>().connect<&failConstraintConstruction>()};
  entt::scoped_connection blockage{registry.on_construct<DesignBlockage>().connect<&failConstraintConstruction>()};
  EXPECT_THROW((void) service->createRegion({.name = "region", .rectangles = {{0, 0, 10, 10}}}), std::runtime_error);
  EXPECT_THROW((void) service->createGroup({.name = "group", .instances = {member}}), std::runtime_error);
  EXPECT_THROW((void) service->createBlockage({.flags = DesignBlockageFlag::kHasComponent, .component = member,
                                              .geometry = {.rects = {{0, 0, 10, 10}}}}), std::runtime_error);
  EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
  EXPECT_EQ(context->revision(), revision);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  EXPECT_FALSE(constraints.referencesInstance(member));
  EXPECT_EQ(constraints.regionCount(), 0u);
  EXPECT_EQ(constraints.groupCount(), 0u);
  EXPECT_EQ(constraints.blockageCount(), 0u);
}

TEST_F(ConstraintServiceTest, PartialPlacementRequiresFinitePercentageWithinClosedInterval)
{
  auto& constraints = design.constraintStorage();
  DesignBlockage value{.flags = DesignBlockageFlag::kHasPartial, .geometry = {.rects = {{0, 0, 4, 4}}}};
  const auto blockage = service->createBlockage(value);
  EXPECT_EQ(constraints.blockage(blockage).partial, 0.0);
  value.partial = 100.0;
  service->updateBlockage(blockage, value);
  for (const double partial : {-0.1, 100.1, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    SCOPED_TRACE(partial);
    value.partial = partial;
    EXPECT_THROW(service->updateBlockage(blockage, value), std::invalid_argument);
    EXPECT_EQ(constraints.blockage(blockage).partial, 100.0);
  }
}

TEST_F(ConstraintServiceTest, RoutingBlockageOptionsRequireMatchingFlagsAndCompatibleLayers)
{
  using namespace DesignBlockageFlag;
  auto& constraints = design.constraintStorage();
  const DesignBlockage routing{.kind = DesignBlockageKind::kRouting, .flags = kHasLayer, .layer = layer,
                               .geometry = {.rects = {{0, 0, 10, 10}}}};
  const auto blockage = service->createBlockage(routing);
  const auto reject = [&](auto mutate) {
    auto invalid = routing;
    mutate(invalid);
    EXPECT_THROW(service->updateBlockage(blockage, invalid), std::invalid_argument);
    EXPECT_EQ(constraints.blockage(blockage).flags, routing.flags);
    EXPECT_EQ(constraints.blockage(blockage).layer, layer);
  };
  for (const auto flag : {kSoft, kHasPartial, kHasComponent, kHasSpacing, kHasDesignRuleWidth, kHasMask, 1u << 31}) {
    SCOPED_TRACE(flag);
    reject([flag](auto& value) { value.flags |= flag; });
  }
  reject([](auto& value) { value.kind = static_cast<DesignBlockageKind>(255); });
  reject([](auto& value) { value.kind = DesignBlockageKind::kPlacement; });
  reject([](auto& value) { value.geometry = {}; });
  reject([](auto& value) { value.flags = 0; });
  reject([](auto& value) { value.layer = {}; });
  reject([&](auto& value) { value.layer = TechLayerId{tech_via.entity()}; });
  reject([](auto& value) { value.partial = 12.5; });
  reject([](auto& value) { value.mask = 1; });
  reject([](auto& value) { value.spacing = 10; });
  reject([](auto& value) { value.design_rule_width = 10; });
  reject([](auto& value) {
    value.flags |= kHasSpacing | kHasDesignRuleWidth;
    value.spacing = 10;
    value.design_rule_width = 5;
  });
  auto valid = routing;
  valid.flags |= kHasMask | kHasSpacing;
  valid.mask = 1;
  valid.spacing = 10;
  service->updateBlockage(blockage, valid);
  EXPECT_EQ(constraints.blockage(blockage).spacing, 10);
  EXPECT_EQ(constraints.blockage(blockage).mask, 1u);
}

TEST_F(ConstraintServiceTest, DeleteRegionDetachesInstancesAndGroups)
{
  auto& netlist = design.netlistStorage();
  auto& constraints = design.constraintStorage();
  const auto region = service->createRegion(
      DesignRegion{.name = "FENCE", .type = DesignRegionType::kFence, .rectangles = {{0, 0, 100, 100}}});
  const auto instance = netlist.createInstance(createInstance("u1"));
  service->assignInstanceRegion(instance, region);
  const auto group = service->createGroup(DesignGroup{.name = "G", .instances = {instance}});
  service->assignGroupRegion(group, region);

  EXPECT_TRUE(service->deleteRegion(region));
  EXPECT_FALSE(constraints.contains(region));
  EXPECT_FALSE(constraints.findRegion("FENCE"));

  const auto& stored_instance = netlist.instance(instance);
  EXPECT_FALSE(stored_instance.region);
  EXPECT_EQ(stored_instance.flags & DesignInstanceFlag::kHasRegion, 0u);

  const auto& stored_group = constraints.group(group);
  EXPECT_FALSE(stored_group.region);
  EXPECT_EQ(stored_group.flags & DesignGroupFlag::kHasRegion, 0u);
}

TEST_F(ConstraintServiceTest, InvalidGroupMemberReplacementLeavesExistingMembershipUntouched)
{
  auto& netlist = design.netlistStorage();
  auto& constraints = design.constraintStorage();
  const auto first = netlist.createInstance(createInstance("u1"));
  const auto second = netlist.createInstance(createInstance("u2"));
  const auto group = service->createGroup(DesignGroup{.name = "G", .instances = {first}});

  const std::array duplicate_members{second, second};
  EXPECT_THROW(service->replaceGroupMembers(group, duplicate_members), std::invalid_argument);
  ASSERT_EQ(constraints.group(group).instances.size(), 1u);
  EXPECT_EQ(constraints.group(group).instances.front(), first);
}

TEST_F(ConstraintServiceTest, DeleteBlockagePreservesComponent)
{
  auto& netlist = design.netlistStorage();
  auto& constraints = design.constraintStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto blockage = service->createBlockage(DesignBlockage{.kind = DesignBlockageKind::kPlacement,
                                                                       .flags = DesignBlockageFlag::kHasComponent,
                                                                       .component = instance,
                                                                       .geometry = {.rects = {{10, 20, 60, 80}}}});

  EXPECT_TRUE(service->deleteBlockage(blockage));
  EXPECT_FALSE(constraints.contains(blockage));
  EXPECT_TRUE(netlist.contains(instance));
}

TEST_F(ConstraintServiceTest, GroupAndRegionDeletionNotifyIndirectlyConstrainedMembers)
{
  struct Observer final : DatabaseObserver {
    std::vector<DesignInstanceId> instances;
    void afterChange(const DatabaseChange& change) noexcept override {
      instances.assign(change.instances.begin(), change.instances.end());
    }
  } observer;
  const auto region = service->createRegion(
      DesignRegion{.name = "R", .rectangles = {{0, 0, 100, 100}}});
  const auto other_region = service->createRegion(
      DesignRegion{.name = "OTHER", .rectangles = {{100, 0, 200, 100}}});
  const auto instance = design.netlistStorage().createInstance(createInstance("u1"));
  service->assignInstanceRegion(instance, other_region);
  const auto group = service->createGroup(DesignGroup{.name = "G", .instances = {instance}});
  service->assignGroupRegion(group, region);
  context->addObserver(observer);
  ASSERT_TRUE(service->deleteRegion(region));
  EXPECT_EQ(observer.instances, (std::vector<DesignInstanceId>{instance}));
  EXPECT_EQ(design.netlistStorage().instance(instance).region, other_region);
  observer.instances.clear();
  ASSERT_TRUE(service->deleteGroup(group));
  EXPECT_EQ(observer.instances, (std::vector<DesignInstanceId>{instance}));
}

}  // namespace
}  // namespace eccdb
