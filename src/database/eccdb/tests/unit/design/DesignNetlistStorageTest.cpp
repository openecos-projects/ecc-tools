// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "DesignTestFixture.h"

namespace eccdb {
namespace {

struct InstanceTermTestMarker
{
  int value = 0;
};

TEST_F(DesignStorageTest, BlockPinsHaveIndependentIdentityAndOwnedLifecycle)
{
  auto& netlist = design.netlistStorage();
  const auto terminal = netlist.createBlockTerm(
      DesignBlockTerm{.name = "IN"},
      {{.flags = DesignBlockPinFlag::kExplicit,
        .rectangles = {{.layer = layer, .rectangle = {0, 0, 20, 20}}}},
       {.flags = DesignBlockPinFlag::kExplicit,
        .rectangles = {{.layer = layer, .rectangle = {100, 0, 120, 20}}}}});
  const auto ids = netlist.blockPins(terminal);
  ASSERT_EQ(ids.size(), 2u);
  const auto first = ids[0];
  const auto second = ids[1];
  EXPECT_NE(first.entity(), terminal.entity());
  EXPECT_NE(first, second);
  EXPECT_TRUE(design.designRegistry().registry().all_of<DesignBlockPin>(first.entity()));
  EXPECT_EQ(netlist.blockPin(first).term, terminal);
  EXPECT_EQ(netlist.blockPin(second).term, terminal);
  const auto first_shape = netlist.blockPin(first).rectangles.front();
  const auto original_second_shape = netlist.blockPin(second).rectangles.front();
  EXPECT_EQ(first_shape.rectangle, (Rect{0, 0, 20, 20}));

  auto changed = netlist.blockPin(second);
  changed.term = {};
  changed.rectangles = {{.layer = layer, .rectangle = {200, 0, 220, 20}}};
  netlist.updateBlockPin(second, changed);
  EXPECT_EQ(netlist.blockPin(second).term, terminal);
  EXPECT_EQ(netlist.blockPin(first).rectangles.front(), first_shape);
  const auto updated_second_shape = netlist.blockPin(second).rectangles.front();
  EXPECT_EQ(updated_second_shape.rectangle, (Rect{200, 0, 220, 20}));
  EXPECT_NE(updated_second_shape, original_second_shape);

  auto metadata = netlist.blockTerm(terminal);
  metadata.direction = DesignBlockTermDirection::kInput;
  netlist.updateBlockTerm(terminal, metadata);
  EXPECT_EQ(netlist.blockPins(terminal)[1], second);
  EXPECT_TRUE(netlist.destroyBlockPin(first));
  EXPECT_FALSE(netlist.contains(first));
  ASSERT_EQ(netlist.blockPins(terminal).size(), 1u);
  EXPECT_EQ(netlist.blockPins(terminal).front(), second);
  const auto replacement = netlist.createBlockPin(terminal, changed);
  EXPECT_NE(replacement, first);
  EXPECT_FALSE(netlist.contains(first));
  EXPECT_EQ(netlist.blockPin(replacement).term, terminal);
  EXPECT_EQ(netlist.blockPinCount(), 2u);
  EXPECT_TRUE(netlist.destroyBlockTerm(terminal));
  EXPECT_FALSE(netlist.contains(second));
  EXPECT_FALSE(netlist.contains(replacement));
  EXPECT_EQ(netlist.blockPinCount(), 0u);
}

TEST_F(DesignStorageTest, AppendingExplicitBlockPinsUsesGeometricOwnerCapacity)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto term = netlist.createBlockTerm(DesignBlockTerm{.name = "MULTI_PORT"});
  std::vector<DesignBlockPinId> created;
  created.reserve(17);

  for (int32_t index = 0; index < 17; ++index) {
    const auto& before = registry.get<const DesignBlockTerm>(term.entity()).pins;
    const auto old_size = before.size();
    const auto old_capacity = before.capacity();
    const auto id = netlist.createBlockPin(
        term,
        DesignBlockPin{.flags = DesignBlockPinFlag::kExplicit,
                            .rectangles = {{.layer = layer, .rectangle = {index * 20, 0, index * 20 + 10, 10}}}});
    created.push_back(id);

    const auto& pins = registry.get<const DesignBlockTerm>(term.entity()).pins;
    ASSERT_EQ(pins.size(), old_size + 1u);
    EXPECT_EQ(pins.back(), id);
    if (old_size == old_capacity) {
      EXPECT_GE(pins.capacity(), old_capacity == 0u ? 1u : old_capacity * 2u);
    } else {
      EXPECT_EQ(pins.capacity(), old_capacity);
    }
  }

  const std::vector<DesignBlockPinId> ports{netlist.blockPins(term).begin(), netlist.blockPins(term).end()};
  EXPECT_EQ(ports, created);
  for (const auto id : created) {
    EXPECT_TRUE(netlist.contains(id));
    EXPECT_EQ(netlist.blockPin(id).term, term);
  }
}

TEST_F(DesignStorageTest, RollsBackBlockTermWhenALaterBlockPinIsInvalid)
{
  auto& netlist = design.netlistStorage();
  const auto term_count = netlist.blockTermCount();
  const auto pin_count = netlist.blockPinCount();
  EXPECT_THROW(
      (void) netlist.createBlockTerm(
          DesignBlockTerm{.name = "IN"},
          {{.flags = DesignBlockPinFlag::kExplicit,
            .rectangles = {{.layer = layer, .rectangle = {0, 0, 20, 20}}}},
           {.flags = DesignBlockPinFlag::kExplicit,
            .rectangles = {{.layer = {}, .rectangle = {100, 0, 120, 20}}}}}),
      std::invalid_argument);
  EXPECT_FALSE(netlist.findBlockTerm("IN"));
  EXPECT_EQ(netlist.blockTermCount(), term_count);
  EXPECT_EQ(netlist.blockPinCount(), pin_count);
  EXPECT_NO_THROW(netlist.rebuildNameIndexes());

  const auto replacement = netlist.createBlockTerm(DesignBlockTerm{.name = "IN"});
  EXPECT_EQ(netlist.findBlockTerm("IN"), replacement);
  EXPECT_TRUE(netlist.blockPins(replacement).empty());
}

TEST_F(DesignStorageTest, ValidatesBlockTermMetadataAndKeepsConnectionsManaged)
{
  auto& netlist = design.netlistStorage();
  const auto signal = netlist.createNet({.name = "signal"});
  const auto power = netlist.createSpecialNet({.name = "VDD"});
  const auto existing = netlist.createBlockTerm({.name = "A"});
  EXPECT_THROW((void) netlist.createBlockTerm({}), std::invalid_argument);
  EXPECT_THROW((void) netlist.createBlockTerm({.name = "A"}), std::invalid_argument);
  EXPECT_THROW((void) netlist.createBlockTerm({.name = "B", .use = static_cast<DesignSignalUse>(255)}), std::invalid_argument);
  EXPECT_THROW((void) netlist.createBlockTerm({.name = "B", .flags = 1u << 31}), std::invalid_argument);
  EXPECT_THROW((void) netlist.createBlockTerm({.name = "B", .net = signal}), std::invalid_argument);
  EXPECT_THROW((void) netlist.createBlockTerm({.name = "B", .special_net = power}), std::invalid_argument);
  EXPECT_FALSE(netlist.findBlockTerm("B"));
  EXPECT_EQ(netlist.blockTermCount(), 1u);

  const auto term = netlist.createBlockTerm({.name = "B", .direction = DesignBlockTermDirection::kFeedThru});
  EXPECT_THROW(netlist.updateBlockTerm(term, {.name = "A"}), std::invalid_argument);
  EXPECT_THROW(netlist.updateBlockTerm(term, {.name = "C", .net = signal}), std::invalid_argument);
  EXPECT_THROW(netlist.updateBlockTerm(term, {.name = "C", .special_net = power}), std::invalid_argument);
  EXPECT_EQ(netlist.findBlockTerm("A"), existing);
  EXPECT_EQ(netlist.findBlockTerm("B"), term);
  EXPECT_FALSE(netlist.findBlockTerm("C"));
  EXPECT_TRUE(netlist.blockTerms(signal).empty());
  EXPECT_TRUE(netlist.blockTerms(power).empty());
  EXPECT_EQ(netlist.blockTerm(term).direction, DesignBlockTermDirection::kFeedThru);

  netlist.connect(term, power);
  auto edit = netlist.blockTerm(term);
  edit.name = "C";
  netlist.updateBlockTerm(term, edit);
  EXPECT_FALSE(netlist.findBlockTerm("B"));
  EXPECT_EQ(netlist.findBlockTerm("C"), term);
  EXPECT_FALSE(netlist.destroyBlockTerm(term));
  netlist.disconnect(term);
  netlist.connect(term, signal);
  netlist.updateBlockTerm(term, netlist.blockTerm(term));
  EXPECT_FALSE(netlist.destroyBlockTerm(term));
  netlist.disconnect(term);
  EXPECT_TRUE(netlist.destroyBlockTerm(term));
  EXPECT_FALSE(netlist.destroyBlockTerm(term));
  EXPECT_THROW((void) netlist.blockTerm(term), std::out_of_range);
  EXPECT_FALSE(netlist.contains(DesignBlockTermId{signal.entity()}));
}

TEST_F(DesignStorageTest, RejectsEditsToBlockTermsWithStaleOrWrongKindRestoredNets)
{
  auto& netlist = design.netlistStorage();
  const auto signal = netlist.createNet({.name = "signal"});
  const auto power = netlist.createSpecialNet({.name = "VDD"});
  const auto stale = netlist.createNet({.name = "retired"});
  ASSERT_TRUE(netlist.destroyNet(stale));
  const auto term = netlist.createBlockTerm({.name = "A"});
  auto& stored = design.designRegistry().registry().get<DesignBlockTerm>(term.entity());
  for (const auto& damaged : {DesignBlockTerm{.name = "A", .net = stale}, DesignBlockTerm{.name = "A", .net = power},
                              DesignBlockTerm{.name = "A", .special_net = stale}, DesignBlockTerm{.name = "A", .special_net = signal}}) {
    stored = damaged;
    auto edit = stored;
    edit.name = "B";
    EXPECT_THROW(netlist.updateBlockTerm(term, edit), std::invalid_argument);
    EXPECT_EQ(stored.name, "A");
    EXPECT_EQ(netlist.findBlockTerm("A"), term);
    EXPECT_FALSE(netlist.findBlockTerm("B"));
  }
}

TEST_F(DesignStorageTest, RejectsUnflaggedBlockPinPlacementAndInvalidEnumsBeforeUpdatingGeometry)
{
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm({.name = "A"});
  const auto pin = netlist.createBlockPin(term, {.flags = DesignBlockPinFlag::kHasPlacement,
                                                .placement_status = DesignPlacementStatus::kFixed,
                                                .origin = {1, 2},
                                                .orientation = DesignOrientation::kE});
  const auto epoch = design.designRegistry().geometryEpoch();
  const DesignBlockPin invalid[] = {{.flags = 1u << 31},
                                    {.flags = DesignBlockPinFlag::kHasPlacement, .placement_status = static_cast<DesignPlacementStatus>(255)},
                                    {.flags = DesignBlockPinFlag::kHasPlacement, .orientation = static_cast<DesignOrientation>(255)},
                                    {.placement_status = DesignPlacementStatus::kFixed},
                                    {.origin = {0, 1}},
                                    {.orientation = DesignOrientation::kE}};
  for (const auto& edit : invalid) {
    EXPECT_THROW(netlist.updateBlockPin(pin, edit), std::invalid_argument);
    EXPECT_EQ(netlist.blockPin(pin).placement_status, DesignPlacementStatus::kFixed);
    EXPECT_EQ(netlist.blockPin(pin).origin, (Point{1, 2}));
    EXPECT_EQ(netlist.blockPin(pin).orientation, DesignOrientation::kE);
    EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  }
}

TEST_F(DesignStorageTest, ValidatesBlockPinLayerShapeMeasuresAndPolygonCardinality)
{
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm({.name = "A"});
  const auto retired = tech.registry().create();
  tech.registry().destroy(retired);
  constexpr Rect unit{0, 0, 1, 1};
  using namespace DesignPinShapeFlag;
  const DesignPinRectangle invalid[] = {
      {.layer = TechLayerId{retired}, .rectangle = unit},
      {.layer = TechLayerId{tech_via.entity()}, .rectangle = unit},
      {.layer = layer, .rectangle = {0, 0, 0, 1}},
      {.layer = layer, .rectangle = unit, .mask = 1},
      {.layer = layer, .rectangle = unit, .flags = kHasMask},
      {.layer = layer, .rectangle = unit, .spacing = 1},
      {.layer = layer, .rectangle = unit, .flags = kHasSpacing},
      {.layer = layer, .rectangle = unit, .flags = kHasSpacing, .spacing = -1},
      {.layer = layer, .rectangle = unit, .design_rule_width = 1},
      {.layer = layer, .rectangle = unit, .flags = kHasDesignRuleWidth},
      {.layer = layer, .rectangle = unit, .flags = kHasDesignRuleWidth, .design_rule_width = -1},
      {.layer = layer, .rectangle = unit, .flags = kHasSpacing | kHasDesignRuleWidth, .spacing = 1, .design_rule_width = 1}};
  for (const auto& rectangle : invalid) {
    EXPECT_THROW((void) netlist.createBlockPin(term, {.rectangles = {rectangle}}), std::invalid_argument);
  }
  DesignPinPolygon triangle{.layer = layer, .points = {{0, 0}, {1, 0}}, .flags = kHasDesignRuleWidth, .design_rule_width = 1};
  EXPECT_THROW((void) netlist.createBlockPin(term, {.polygons = {triangle}}), std::invalid_argument);
  EXPECT_TRUE(netlist.blockPins(term).empty());
  EXPECT_EQ(netlist.blockPinCount(), 0u);
  triangle.points.push_back({0, 1});
  const DesignPinRectangle rectangle{.layer = layer, .rectangle = unit, .flags = kHasMask | kHasSpacing, .mask = 1, .spacing = 1};
  const auto pin = netlist.createBlockPin(term, {.rectangles = {rectangle}, .polygons = {triangle}});
  EXPECT_EQ(netlist.blockPin(pin).rectangles, std::vector<DesignPinRectangle>{rectangle});
  EXPECT_EQ(netlist.blockPin(pin).polygons, std::vector<DesignPinPolygon>{triangle});
}

TEST_F(DesignStorageTest, ValidatesEachBlockPinViaMaskAndRequiresAReference)
{
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm({.name = "A"});
  const std::vector<DesignPinVia> vias{{.tech_via = tech_via},
                                       {.tech_via = tech_via, .flags = DesignPinViaFlag::kHasMask, .top_mask = 1},
                                       {.tech_via = tech_via, .flags = DesignPinViaFlag::kHasMask, .cut_mask = 2},
                                       {.tech_via = tech_via, .flags = DesignPinViaFlag::kHasMask, .bottom_mask = 3}};
  const auto pin = netlist.createBlockPin(term, {.vias = vias});
  const DesignPinVia invalid[] = {{.tech_via = tech_via, .flags = 1u << 31},
                                  {.tech_via = tech_via, .flags = DesignPinViaFlag::kHasMask},
                                  {.tech_via = tech_via, .bottom_mask = 1},
                                  {}};
  for (const auto& via : invalid) {
    EXPECT_THROW(netlist.updateBlockPin(pin, {.vias = {via}}), std::invalid_argument);
    EXPECT_EQ(netlist.blockPin(pin).vias, vias);
  }
}

TEST_F(DesignStorageTest, ReplacesExplicitAndImplicitBlockPinsAsOneOrderedRelation)
{
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm({.name = "A"});
  const auto other = netlist.createBlockTerm({.name = "B"});
  const auto implicit = netlist.createBlockPin(term, {});
  const DesignBlockPin port{.flags = DesignBlockPinFlag::kExplicit};
  EXPECT_THROW((void) netlist.createBlockPin(term, {}), std::invalid_argument);
  EXPECT_THROW((void) netlist.createBlockPin(term, port), std::invalid_argument);
  EXPECT_THROW((void) netlist.replaceBlockPins(other, std::array{implicit}, {port}), std::invalid_argument);
  EXPECT_THROW((void) netlist.replaceBlockPins(term, std::array{implicit, implicit}, {}), std::invalid_argument);
  EXPECT_THROW((void) netlist.replaceBlockPins(term, {}, {{}}), std::invalid_argument);
  EXPECT_THROW((void) netlist.replaceBlockPins(term, {}, {port}), std::invalid_argument);
  EXPECT_EQ(netlist.blockTerm(term).pins, std::vector<DesignBlockPinId>{implicit});
  EXPECT_TRUE(netlist.blockPins(other).empty());
  const auto explicit_ids = netlist.replaceBlockPins(term, std::array{implicit}, {port, port, port});
  ASSERT_EQ(explicit_ids.size(), 3u);
  EXPECT_FALSE(netlist.contains(implicit));
  EXPECT_FALSE(netlist.destroyBlockPin(implicit));
  EXPECT_THROW((void) netlist.blockPin(implicit), std::out_of_range);
  EXPECT_FALSE(netlist.contains(DesignBlockPinId{}));
  EXPECT_FALSE(netlist.contains(DesignBlockPinId{term.entity()}));
  EXPECT_THROW(netlist.updateBlockPin(explicit_ids[1], {}), std::invalid_argument);
  EXPECT_EQ(netlist.blockPin(explicit_ids[1]).flags, DesignBlockPinFlag::kExplicit);

  const auto replaced = netlist.replaceBlockPins(term, std::array{explicit_ids[2], explicit_ids[0]}, {port});
  ASSERT_EQ(replaced.size(), 1u);
  EXPECT_EQ(netlist.blockTerm(term).pins, (std::vector{replaced.front(), explicit_ids[1]}));
  const auto appended = netlist.replaceBlockPins(term, {}, {port});
  ASSERT_EQ(appended.size(), 1u);
  EXPECT_EQ(netlist.blockTerm(term).pins, (std::vector{replaced.front(), explicit_ids[1], appended.front()}));
  const auto remaining = netlist.blockTerm(term).pins;
  const auto single = netlist.replaceBlockPins(term, remaining, {{}});
  ASSERT_EQ(single.size(), 1u);
  EXPECT_EQ(netlist.blockPin(single.front()).flags, 0u);
  EXPECT_TRUE(netlist.replaceBlockPins(term, single, {}).empty());
  EXPECT_TRUE(netlist.blockPins(term).empty());
  EXPECT_EQ(netlist.blockPinCount(), 0u);
  EXPECT_NO_THROW(netlist.validateRestoredBlockPins());
}

TEST_F(DesignStorageTest, RejectsOrphanDuplicateStaleAndMismatchedRestoredBlockPins)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto term = netlist.createBlockTerm({.name = "A"});
  const auto other = netlist.createBlockTerm({.name = "B"});
  const DesignBlockPin port{.flags = DesignBlockPinFlag::kExplicit};
  const auto first = netlist.createBlockPin(term, port);
  const auto second = netlist.createBlockPin(term, port);
  auto& pins = registry.get<DesignBlockTerm>(term.entity()).pins;
  auto& owner = registry.get<DesignBlockPin>(second.entity()).term;
  EXPECT_NO_THROW(netlist.validateRestoredBlockPins());
  pins.pop_back();
  EXPECT_THROW(netlist.validateRestoredBlockPins(), std::runtime_error);
  EXPECT_THROW((void) netlist.destroyBlockPin(second), std::logic_error);
  pins.push_back(first);
  EXPECT_THROW(netlist.validateRestoredBlockPins(), std::runtime_error);
  pins.back() = second;
  owner = other;
  EXPECT_THROW(netlist.validateRestoredBlockPins(), std::runtime_error);
  EXPECT_THROW((void) netlist.createBlockPin(term, port), std::logic_error);
  EXPECT_THROW((void) netlist.destroyBlockTerm(term), std::logic_error);
  EXPECT_TRUE(netlist.contains(first));
  owner = term;
  ASSERT_TRUE(netlist.destroyBlockPin(second));
  pins.push_back(second);
  EXPECT_THROW(netlist.validateRestoredBlockPins(), std::runtime_error);
  EXPECT_THROW((void) netlist.createBlockPin(term, port), std::logic_error);
  EXPECT_THROW((void) netlist.destroyBlockTerm(term), std::logic_error);
  EXPECT_TRUE(netlist.contains(first));
  pins.pop_back();
  EXPECT_NO_THROW(netlist.validateRestoredBlockPins());
  EXPECT_TRUE(netlist.destroyBlockTerm(term));
}

TEST_F(DesignStorageTest, RejectsMixedAndMultipleImplicitPortsDuringRestore)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto term = netlist.createBlockTerm({.name = "A"});
  const DesignBlockPin port{.flags = DesignBlockPinFlag::kExplicit};
  const auto first = netlist.createBlockPin(term, port);
  const auto second = netlist.createBlockPin(term, port);
  registry.get<DesignBlockPin>(first.entity()).flags = 0;
  EXPECT_THROW(netlist.validateRestoredBlockPins(), std::runtime_error);
  registry.get<DesignBlockPin>(second.entity()).flags = 0;
  EXPECT_THROW(netlist.validateRestoredBlockPins(), std::runtime_error);
  ASSERT_TRUE(netlist.destroyBlockPin(second));
  EXPECT_NO_THROW(netlist.validateRestoredBlockPins());
}

void rejectBlockChange()
{
  throw std::runtime_error("injected block observer failure");
}

TEST_F(DesignStorageTest, DiscardsStagedBlockPinEntitiesIfConstructionFails)
{
  auto& registry = design.designRegistry().registry();
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm({.name = "A"});
  const DesignBlockPin port{.flags = DesignBlockPinFlag::kExplicit};
  const auto original = netlist.createBlockPin(term, port);
  const auto epoch = design.designRegistry().geometryEpoch();
  const auto live = registry.storage<DesignEntity>().free_list();
  {
    entt::scoped_connection failure{registry.on_construct<DesignBlockPin>().connect<&rejectBlockChange>()};
    EXPECT_THROW((void) netlist.createBlockPin(term, port), std::runtime_error);
    EXPECT_THROW((void) netlist.replaceBlockPins(term, std::array{original}, {port, port}), std::runtime_error);
  }
  EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
  EXPECT_EQ(netlist.blockTerm(term).pins, std::vector<DesignBlockPinId>{original});
  EXPECT_EQ(netlist.blockPinCount(), 1u);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  EXPECT_NO_THROW(netlist.validateRestoredBlockPins());
  EXPECT_EQ(netlist.replaceBlockPins(term, std::array{original}, {port, port}).size(), 2u);
}

void claimPendingBlockTermName(DesignNetlistStorage& netlist)
{
  (void) netlist.createBlockTerm({.name = "pending", .direction = DesignBlockTermDirection::kOutput});
}

TEST_F(DesignStorageTest, RollsBackOnlyThePendingBlockTermWhenObserversIndexItsName)
{
  auto& registry = design.designRegistry().registry();
  auto& netlist = design.netlistStorage();
  {
    entt::scoped_connection rebuild{registry.on_construct<DesignBlockTerm>().connect<&DesignNetlistStorage::rebuildNameIndexes>(netlist)};
    EXPECT_THROW((void) netlist.createBlockTerm({.name = "pending"}, {{}}), std::logic_error);
  }
  EXPECT_FALSE(netlist.findBlockTerm("pending"));
  EXPECT_EQ(netlist.blockTermCount(), 0u);
  EXPECT_EQ(netlist.blockPinCount(), 0u);
  {
    entt::scoped_connection claim{registry.on_construct<DesignBlockPin>().connect<&claimPendingBlockTermName>(netlist)};
    EXPECT_THROW((void) netlist.createBlockTerm({.name = "pending"}, {{}}), std::logic_error);
  }
  const auto survivor = netlist.findBlockTerm("pending");
  ASSERT_TRUE(netlist.contains(survivor));
  EXPECT_EQ(netlist.blockTerm(survivor).direction, DesignBlockTermDirection::kOutput);
  EXPECT_EQ(netlist.blockTermCount(), 1u);
  EXPECT_EQ(netlist.blockPinCount(), 0u);
  EXPECT_NO_THROW(netlist.validateRestoredBlockPins());
}

void abortOwnerDuringPinConstruction(bool& destroy_owner, DesignRegistry::registry_type& registry, DesignEntity entity)
{
  const auto owner = registry.get<DesignBlockPin>(entity).term.entity();
  if (destroy_owner) {
    registry.destroy(owner);
  } else {
    registry.remove<DesignBlockTerm>(owner);
  }
  rejectBlockChange();
}

TEST_F(DesignStorageTest, CleansUpFailedPinConstructionWhenItsOwnerHasAlreadyBeenRemoved)
{
  auto& registry = design.designRegistry().registry();
  auto& netlist = design.netlistStorage();
  const auto live = registry.storage<DesignEntity>().free_list();
  for (bool destroy_owner : {false, true}) {
    entt::scoped_connection abort{registry.on_construct<DesignBlockPin>().connect<&abortOwnerDuringPinConstruction>(destroy_owner)};
    EXPECT_THROW((void) netlist.createBlockTerm({.name = "pending"}, {{}}), std::runtime_error);
    EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
    EXPECT_FALSE(netlist.findBlockTerm("pending"));
    EXPECT_EQ(netlist.blockTermCount(), 0u);
    EXPECT_EQ(netlist.blockPinCount(), 0u);
  }
}

struct BlockTermRenameRollback
{
  DesignNetlistStorage& netlist;
  DesignBlockTerm original;
  bool reuse_name;

  void restore(DesignRegistry::registry_type& registry, DesignEntity entity)
  {
    registry.get<DesignBlockTerm>(entity) = original;
    netlist.rebuildNameIndexes();
    if (reuse_name) {
      claimPendingBlockTermName(netlist);
    }
    rejectBlockChange();
  }
};

TEST_F(DesignStorageTest, PreservesRebuiltNameIndexAfterAnObserverRollsBackABlockTermRename)
{
  auto& registry = design.designRegistry().registry();
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm({.name = "A"});
  for (const bool reuse_name : {false, true}) {
    BlockTermRenameRollback rollback{netlist, netlist.blockTerm(term), reuse_name};
    entt::scoped_connection abort{registry.on_update<DesignBlockTerm>().connect<&BlockTermRenameRollback::restore>(rollback)};
    EXPECT_THROW(netlist.updateBlockTerm(term, {.name = "pending"}), std::runtime_error);
    EXPECT_EQ(netlist.findBlockTerm("A"), term);
    EXPECT_EQ(netlist.blockTerm(term).name, "A");
    const auto pending = netlist.findBlockTerm("pending");
    EXPECT_EQ(netlist.contains(pending), reuse_name);
    EXPECT_NE(pending, term);
  }
}

TEST_F(DesignStorageTest, FailedBlockTermRenameRestoresMetadataAndNameLookups)
{
  auto& registry = design.designRegistry().registry();
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm({.name = "A", .direction = DesignBlockTermDirection::kInput});
  const auto pin = netlist.createBlockPin(term, {});
  {
    entt::scoped_connection failure{registry.on_update<DesignBlockTerm>().connect<&rejectBlockChange>()};
    EXPECT_THROW(netlist.updateBlockTerm(term, {.name = "B", .direction = DesignBlockTermDirection::kOutput}), std::runtime_error);
  }
  EXPECT_EQ(netlist.findBlockTerm("A"), term);
  EXPECT_FALSE(netlist.findBlockTerm("B"));
  EXPECT_EQ(netlist.blockTerm(term).name, "A");
  EXPECT_EQ(netlist.blockTerm(term).direction, DesignBlockTermDirection::kInput);
  EXPECT_EQ(netlist.blockTerm(term).pins, std::vector<DesignBlockPinId>{pin});
}

TEST_F(DesignStorageTest, MaterializesInstancePinsAndConnectsBothPinKinds)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("u1", Point{200, 400}));
  const auto signal = netlist.createNet(DesignNet{.name = "n1", .use = DesignSignalUse::kSignal});
  const auto power = netlist.createSpecialNet(DesignNet{.name = "VDD", .use = DesignSignalUse::kPower});
  const auto io = netlist.createBlockTerm(DesignBlockTerm{.name = "IN",
                                                  .direction = DesignBlockTermDirection::kInput,
                                                  .use = DesignSignalUse::kSignal},
                                                  {{.flags = DesignBlockPinFlag::kHasPlacement,
                                                             .placement_status = DesignPlacementStatus::kFixed,
                                                             .origin = {0, 500},
                                                             .rectangles = {{.layer = layer, .rectangle = {-10, -10, 10, 10}}}}});

  ASSERT_EQ(netlist.instanceTerms(instance).size(), 2u);
  const auto a = netlist.findInstanceTerm(instance, input_term);
  const auto y = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(a);
  ASSERT_TRUE(y);
  EXPECT_EQ(netlist.instanceTerm(a).instance, instance);
  EXPECT_EQ(netlist.instanceTerm(y).master_term, output_term);

  netlist.connect(a, signal);
  netlist.connect(io, signal);
  netlist.connect(y, power);
  netlist.connect(a, power);
  netlist.connect(io, power);

  ASSERT_EQ(netlist.instanceTerms(signal).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), a);
  ASSERT_EQ(netlist.blockTerms(signal).size(), 1u);
  EXPECT_EQ(netlist.blockTerms(signal).front(), io);
  const auto power_pins = netlist.instanceTerms(power);
  ASSERT_EQ(power_pins.size(), 2u);
  EXPECT_NE(std::find(power_pins.begin(), power_pins.end(), a), power_pins.end());
  EXPECT_NE(std::find(power_pins.begin(), power_pins.end(), y), power_pins.end());
  ASSERT_EQ(netlist.blockTerms(power).size(), 1u);
  EXPECT_EQ(netlist.blockTerms(power).front(), io);
  EXPECT_EQ(netlist.instanceTerm(a).net, signal);
  EXPECT_EQ(netlist.instanceTerm(a).special_net, power);
  EXPECT_EQ(netlist.blockTerm(io).net, signal);
  EXPECT_EQ(netlist.blockTerm(io).special_net, power);
  EXPECT_TRUE(netlist.isSpecialNet(power));
  EXPECT_FALSE(netlist.isSpecialNet(signal));
  EXPECT_EQ(netlist.regularNets().size(), 1u);
  EXPECT_EQ(netlist.specialNets().size(), 1u);
  EXPECT_TRUE(netlist.referencesMaster(master));
  EXPECT_TRUE(netlist.referencesMasterTerm(input_term));
  EXPECT_EQ(netlist.instanceCount(), 1u);
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
  EXPECT_EQ(netlist.blockTermCount(), 1u);
  EXPECT_EQ(netlist.netCount(), 2u);

  std::vector<DesignInstanceTermId> visited_instance_pins;
  netlist.forEachInstanceTerm([&](DesignInstanceTermId id, const DesignInstanceTerm& pin) {
    visited_instance_pins.push_back(id);
    EXPECT_EQ(pin.instance, instance);
  });
  EXPECT_EQ(visited_instance_pins.size(), 2u);
  EXPECT_NE(std::find(visited_instance_pins.begin(), visited_instance_pins.end(), a), visited_instance_pins.end());
  EXPECT_NE(std::find(visited_instance_pins.begin(), visited_instance_pins.end(), y), visited_instance_pins.end());

  std::vector<DesignBlockTermId> visited_io_pins;
  netlist.forEachBlockTerm([&](DesignBlockTermId id, const DesignBlockTerm& pin) {
    visited_io_pins.push_back(id);
    EXPECT_EQ(pin.name, "IN");
  });
  EXPECT_EQ(visited_io_pins, (std::vector<DesignBlockTermId>{io}));

  std::vector<DesignInstanceId> visited_instances;
  netlist.forEachInstance([&](DesignInstanceId id, const DesignInstance& value, std::span<const DesignInstanceTermId> pins) {
    visited_instances.push_back(id);
    EXPECT_EQ(value.name, "u1");
    EXPECT_EQ(pins.size(), 2u);
  });
  EXPECT_EQ(visited_instances.size(), 1u);
  EXPECT_EQ(visited_instances.front(), instance);

  std::vector<DesignNetId> visited_regular_nets;
  netlist.forEachRegularNet([&](DesignNetId id, const DesignNet& value) {
    visited_regular_nets.push_back(id);
    EXPECT_EQ(value.name, "n1");
  });
  EXPECT_EQ(visited_regular_nets, (std::vector<DesignNetId>{signal}));

  std::vector<DesignNetId> visited_special_nets;
  netlist.forEachSpecialNet([&](DesignNetId id, const DesignNet& value) {
    visited_special_nets.push_back(id);
    EXPECT_EQ(value.name, "VDD");
  });
  EXPECT_EQ(visited_special_nets, (std::vector<DesignNetId>{power}));

  EXPECT_FALSE(netlist.destroyNet(signal));
  EXPECT_FALSE(netlist.destroyInstance(instance));
  EXPECT_FALSE(netlist.destroyBlockTerm(io));

  netlist.disconnect(a, signal);
  netlist.disconnect(io, signal);
  EXPECT_EQ(netlist.instanceTerm(a).special_net, power);
  EXPECT_EQ(netlist.blockTerm(io).special_net, power);
  netlist.disconnect(a);
  netlist.disconnect(io);
  netlist.disconnect(y);
  EXPECT_TRUE(netlist.destroyNet(signal));
  EXPECT_TRUE(netlist.destroyNet(power));
  EXPECT_TRUE(netlist.destroyBlockTerm(io));
  EXPECT_TRUE(netlist.destroyInstance(instance));
  EXPECT_EQ(netlist.instanceTermCount(), 0u);
}

TEST_F(DesignStorageTest, ReconnectsBothPinKindsAfterExplicitDisconnect)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto pin = netlist.findInstanceTerm(instance, "A");
  const auto io = netlist.createBlockTerm(DesignBlockTerm{.name = "IN"});
  const auto signal = netlist.createNet(DesignNet{.name = "n1"});
  const auto next_signal = netlist.createNet(DesignNet{.name = "n2"});
  const auto power = netlist.createSpecialNet(DesignNet{.name = "VDD"});
  const auto next_power = netlist.createSpecialNet(DesignNet{.name = "VDD2"});

  for (const auto [original, replacement] : {std::pair{signal, next_signal}, std::pair{power, next_power}}) {
    netlist.connect(pin, original);
    netlist.connect(io, original);
    ASSERT_EQ(netlist.instanceTerms(original).size(), 1u);
    EXPECT_EQ(netlist.instanceTerms(original).front(), pin);
    ASSERT_EQ(netlist.blockTerms(original).size(), 1u);
    EXPECT_EQ(netlist.blockTerms(original).front(), io);
    EXPECT_FALSE(registry.all_of<DesignNetInstanceTerms>(replacement.entity()));
    EXPECT_FALSE(registry.all_of<DesignNetBlockTerms>(replacement.entity()));

    netlist.disconnect(pin, original);
    netlist.disconnect(io, original);
    EXPECT_TRUE(netlist.instanceTerms(original).empty());
    EXPECT_TRUE(netlist.blockTerms(original).empty());
    netlist.connect(pin, replacement);
    netlist.connect(io, replacement);
    ASSERT_EQ(netlist.instanceTerms(replacement).size(), 1u);
    EXPECT_EQ(netlist.instanceTerms(replacement).front(), pin);
    ASSERT_EQ(netlist.blockTerms(replacement).size(), 1u);
    EXPECT_EQ(netlist.blockTerms(replacement).front(), io);
  }

  EXPECT_EQ(netlist.instanceTerm(pin).net, next_signal);
  EXPECT_EQ(netlist.instanceTerm(pin).special_net, next_power);
  EXPECT_EQ(netlist.blockTerm(io).net, next_signal);
  EXPECT_EQ(netlist.blockTerm(io).special_net, next_power);
}

TEST_F(DesignStorageTest, StoresIndependentInstanceTermEntitiesAndInvalidatesDeletedIds)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto first = netlist.createInstance(createInstance("first"));
  const auto first_pin = netlist.findInstanceTerm(first, "A");
  const auto& terms = registry.get<const DesignInstanceTerms>(first.entity());
  ASSERT_EQ(terms.values.size(), 2u);
  EXPECT_EQ(terms.values.front(), first_pin);
  ASSERT_TRUE(registry.valid(first_pin.entity()));
  ASSERT_TRUE(registry.all_of<DesignInstanceTerm>(first_pin.entity()));
  const auto* pin = &registry.get<const DesignInstanceTerm>(first_pin.entity());
  ASSERT_NE(pin, nullptr);
  EXPECT_EQ(pin, &netlist.instanceTerm(first_pin));
  EXPECT_EQ(pin, netlist.findInstanceTermData(first, "A"));
  EXPECT_EQ(pin->instance, first);
  EXPECT_EQ(pin->master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(first_pin).instance, first);
  EXPECT_EQ(netlist.instanceTerm(first_pin).master_term, input_term);
  registry.emplace<InstanceTermTestMarker>(first_pin.entity(), InstanceTermTestMarker{.value = 7});
  EXPECT_EQ(registry.get<const InstanceTermTestMarker>(first_pin.entity()).value, 7);

  const auto survivor = netlist.createInstance(createInstance("survivor"));
  const auto survivor_pin = netlist.findInstanceTerm(survivor, "A");
  const auto signal = netlist.createNet(DesignNet{.name = "survivor_signal"});
  netlist.connect(survivor_pin, signal);
  ASSERT_TRUE(netlist.destroyInstance(first));
  EXPECT_FALSE(netlist.contains(first_pin));
  EXPECT_FALSE(registry.valid(first_pin.entity()));
  EXPECT_FALSE(registry.all_of<DesignInstanceTerm>(first_pin.entity()));
  EXPECT_FALSE(registry.all_of<InstanceTermTestMarker>(first_pin.entity()));
  EXPECT_THROW((void) netlist.instanceTerm(first_pin), std::out_of_range);
  EXPECT_TRUE(netlist.contains(survivor_pin));
  EXPECT_EQ(netlist.findInstanceTerm(survivor, "A"), survivor_pin);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).instance, survivor);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).net, signal);
  ASSERT_EQ(netlist.instanceTerms(signal).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), survivor_pin);
  const auto replacement = netlist.createInstance(createInstance("replacement"));
  const auto replacement_pin = netlist.findInstanceTerm(replacement, "A");
  EXPECT_NE(first_pin, replacement_pin);
  const auto replacement_terms = netlist.instanceTerms(replacement);
  const auto reused_slot = std::find_if(replacement_terms.begin(), replacement_terms.end(), [first_pin](const auto id) {
    return entt::to_entity(id.entity()) == entt::to_entity(first_pin.entity());
  });
  ASSERT_NE(reused_slot, replacement_terms.end());
  EXPECT_NE(*reused_slot, first_pin);
  EXPECT_FALSE(registry.valid(first_pin.entity()));
  EXPECT_FALSE(registry.all_of<DesignInstanceTerm>(first_pin.entity()));

  netlist.rebuildNameIndexes();
  netlist.validateRestoredInstanceTerms();
  EXPECT_FALSE(netlist.contains(first_pin));
  EXPECT_EQ(netlist.findInstanceTerm(survivor, "A"), survivor_pin);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).instance, survivor);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(survivor_pin).net, signal);
  ASSERT_EQ(netlist.instanceTerms(signal).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), survivor_pin);
  EXPECT_EQ(netlist.instanceTermCount(), 4u);
}

TEST_F(DesignStorageTest, ExposesInstanceTermsThroughRegistryViewsWithOptionalComponents)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto first = netlist.createInstance(createInstance("first"));
  const auto second = netlist.createInstance(createInstance("second"));
  const auto first_input = netlist.findInstanceTerm(first, "A");
  const auto first_output = netlist.findInstanceTerm(first, "Y");
  const auto second_input = netlist.findInstanceTerm(second, "A");
  const auto second_output = netlist.findInstanceTerm(second, "Y");
  registry.emplace<InstanceTermTestMarker>(second_input.entity(), InstanceTermTestMarker{.value = 23});

  std::vector<DesignInstanceTermId> all_terms;
  const auto all_terms_view = registry.view<const DesignInstanceTerm>();
  for (const auto entity : all_terms_view) {
    const DesignInstanceTermId id{entity};
    all_terms.push_back(id);
    EXPECT_EQ(&registry.get<const DesignInstanceTerm>(entity), &netlist.instanceTerm(id));
  }
  EXPECT_EQ(all_terms.size(), 4u);
  for (const auto id : std::array{first_input, first_output, second_input, second_output}) {
    EXPECT_NE(std::find(all_terms.begin(), all_terms.end(), id), all_terms.end());
  }

  std::vector<DesignInstanceTermId> marked_terms;
  const auto marked_terms_view = registry.view<const DesignInstanceTerm, const InstanceTermTestMarker>();
  for (const auto entity : marked_terms_view) {
    marked_terms.emplace_back(entity);
    EXPECT_EQ(registry.get<const InstanceTermTestMarker>(entity).value, 23);
  }
  EXPECT_EQ(marked_terms, (std::vector<DesignInstanceTermId>{second_input}));
}

TEST_F(DesignStorageTest, RollsBackIndependentTermsWhenMasterHasDuplicateTermName)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  auto& malformed_master = library.libraryRegistry().registry().get<LibraryCellMaster>(master.entity());
  malformed_master.terms.push_back(input_term);
  const auto term_count = [&registry] {
    std::size_t count = 0;
    for (const auto entity : registry.view<const DesignInstanceTerm>()) {
      static_cast<void>(entity);
      ++count;
    }
    return count;
  };

  EXPECT_EQ(term_count(), 0u);
  EXPECT_THROW((void) netlist.createInstance(createInstance("malformed")), std::logic_error);
  EXPECT_EQ(term_count(), 0u);
  EXPECT_EQ(netlist.instanceCount(), 0u);
  EXPECT_FALSE(netlist.findInstance("malformed"));
  EXPECT_NO_THROW(netlist.rebuildNameIndexes());
}

TEST_F(DesignStorageTest, KeepsDefQuotingOnlyWhileTheImportedNameIsUnchanged)
{
  auto& netlist = design.netlistStorage();
  auto source = createInstance(R"(rf\[0\]_reg)");
  source.flags = DesignInstanceFlag::kDefNameEscapes;
  const auto instance = netlist.createInstance(source);

  auto moved = createInstance(source.name);
  moved.origin = {30, 40};
  netlist.updateInstance(instance, moved);
  EXPECT_EQ(netlist.instance(instance).flags & DesignInstanceFlag::kDefNameEscapes, DesignInstanceFlag::kDefNameEscapes);

  auto renamed = netlist.instance(instance);
  renamed.name = R"(literal\[1\]_name)";
  netlist.updateInstance(instance, renamed);
  EXPECT_EQ(netlist.instance(instance).flags & DesignInstanceFlag::kDefNameEscapes, 0u);
}

TEST_F(DesignStorageTest, RejectsBrokenNetlistReferencesAndManagedFieldUpdates)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto net = netlist.createNet(DesignNet{.name = "n1"});

  EXPECT_THROW((void) netlist.createInstance(createInstance("u1")), std::invalid_argument);
  EXPECT_THROW((void) netlist.createNet(DesignNet{.name = "n1"}), std::invalid_argument);

  auto replacement = createInstance("u1_new");
  const auto other_master = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "BUF"});
  replacement.master = other_master;
  EXPECT_THROW(netlist.updateInstance(instance, replacement), std::invalid_argument);

  replacement.master = master;
  netlist.updateInstance(instance, replacement);
  EXPECT_EQ(netlist.findInstance("u1"), DesignInstanceId{});
  EXPECT_EQ(netlist.findInstance("u1_new"), instance);
  EXPECT_TRUE(netlist.findInstanceTerm(instance, "A"));

  EXPECT_TRUE(netlist.destroyNet(net));
  EXPECT_TRUE(netlist.destroyInstance(instance));
}

TEST_F(DesignStorageTest, FindsInstancePinsByIndexedMasterTermNameAfterMasterTermFinalization)
{
  auto& netlist = design.netlistStorage();
  library.masterTermStorage().updateMasterTerm(
      output_term, LibraryMasterTerm{.name = "Z", .direction = LibraryMasterTermDirection::kOutput});
  const auto instance = netlist.createInstance(createInstance("u1"));

  const auto a = netlist.findInstanceTerm(instance, input_term);
  ASSERT_TRUE(a);
  EXPECT_EQ(netlist.instanceTerm(a).master_term, input_term);
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "Y"));
  const auto z = netlist.findInstanceTerm(instance, "Z");
  ASSERT_TRUE(z);
  EXPECT_EQ(netlist.instanceTerm(z).master_term, output_term);
}

TEST_F(DesignStorageTest, UsesRenamedMasterTermWithoutMovingInstancePin)
{
  auto& netlist = design.netlistStorage();
  const auto& registry = design.designRegistry().registry();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto& initial_terms = registry.get<const DesignInstanceTerms>(instance.entity());
  ASSERT_EQ(initial_terms.values.size(), 2u);
  const auto output_pin = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(output_pin);
  const auto* const original_term = &registry.get<const DesignInstanceTerm>(output_pin.entity());

  library.masterTermStorage().updateMasterTerm(
      output_term, LibraryMasterTerm{.name = "Z", .direction = LibraryMasterTermDirection::kOutput});
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "Y"));
  EXPECT_EQ(netlist.findInstanceTerm(instance, "Z"), output_pin);
  netlist.validateRestoredInstanceTerms();
  EXPECT_EQ(&registry.get<const DesignInstanceTerm>(output_pin.entity()), original_term);
  EXPECT_EQ(netlist.findInstanceTermData(instance, "Z"), &netlist.instanceTerm(output_pin));
  EXPECT_EQ(netlist.findInstanceTerm(instance, "Z"), output_pin);
}

TEST_F(DesignStorageTest, IgnoresDeletedAndReusedMasterTermHandles)
{
  auto& netlist = design.netlistStorage();
  auto& master_terms = library.masterTermStorage();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto old_input = netlist.findInstanceTerm(instance, "A");
  const auto output = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(old_input);
  ASSERT_TRUE(output);
  ASSERT_TRUE(master_terms.destroyMasterTerm(input_term));
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
  EXPECT_FALSE(netlist.findInstanceTerm(instance, input_term));
  EXPECT_EQ(netlist.findInstanceTerm(instance, "Y"), output);
  EXPECT_EQ(netlist.instanceTerm(old_input).master_term, input_term);
  const auto new_input = master_terms.createMasterTerm(master, {.name = "A"});
  EXPECT_NE(new_input, input_term);
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
  EXPECT_FALSE(netlist.findInstanceTerm(instance, new_input));
  EXPECT_EQ(netlist.findInstanceTerm(instance, "Y"), output);
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
  EXPECT_TRUE(netlist.destroyInstance(instance));
  EXPECT_EQ(netlist.instanceTermCount(), 0u);
}

TEST_F(DesignStorageTest, FindsPinOrdinalsAfterMasterTermsAreFinalized)
{
  auto& netlist = design.netlistStorage();
  auto& terms = library.masterTermStorage();
  const auto added = terms.createMasterTerm(
      master, LibraryMasterTerm{.name = "NEW", .direction = LibraryMasterTermDirection::kInput});
  ASSERT_TRUE(terms.destroyMasterTerm(input_term));
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto output_pin = netlist.findInstanceTerm(instance, "Y");
  const auto added_pin = netlist.findInstanceTerm(instance, "NEW");
  ASSERT_TRUE(output_pin);
  ASSERT_TRUE(added_pin);
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "MISSING"));
  EXPECT_EQ(netlist.instanceTerm(output_pin).master_term, output_term);
  EXPECT_EQ(netlist.instanceTerm(added_pin).master_term, added);
  ASSERT_EQ(netlist.instanceTerms(instance).size(), 2u);
  EXPECT_EQ(netlist.instanceTerms(instance)[0], output_pin);
  EXPECT_EQ(netlist.instanceTerms(instance)[1], added_pin);
}

TEST_F(DesignStorageTest, ReturnsNoPinForMasterWithoutTerms)
{
  auto& netlist = design.netlistStorage();
  const auto empty_master = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "EMPTY"});
  const auto instance = netlist.createInstance(DesignInstance{.name = "empty", .master = empty_master});
  EXPECT_TRUE(netlist.instanceTerms(instance).empty());
  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
}

TEST_F(DesignStorageTest, KeepsInstancePinPointersAndRelationsAcrossOtherInstanceDeletionAndUpdate)
{
  auto& netlist = design.netlistStorage();
  const auto& registry = design.designRegistry().registry();
  const auto first = netlist.createInstance(createInstance("first"));
  const auto second = netlist.createInstance(createInstance("second"));
  const auto pin = netlist.findInstanceTerm(second, "A");
  const auto net = netlist.createNet(DesignNet{.name = "n1"});
  ASSERT_TRUE(pin);
  netlist.connect(pin, net);
  const auto* cached_pin = netlist.findInstanceTermData(second, "A");
  ASSERT_NE(cached_pin, nullptr);
  const auto* const registry_pin = &registry.get<const DesignInstanceTerm>(pin.entity());
  EXPECT_EQ(cached_pin, &netlist.instanceTerm(pin));
  EXPECT_EQ(cached_pin, registry_pin);
  EXPECT_EQ(netlist.instanceTerm(pin).instance, second);
  EXPECT_EQ(netlist.instanceTerm(pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(pin).net, net);
  EXPECT_EQ(netlist.findInstanceTerm(second, "A"), pin);

  ASSERT_TRUE(netlist.destroyInstance(first));
  EXPECT_EQ(netlist.instanceCount(), 1u);
  EXPECT_EQ(netlist.findInstanceTerm(second, "A"), pin);
  EXPECT_EQ(&netlist.instanceTerm(pin), cached_pin);
  EXPECT_EQ(&registry.get<const DesignInstanceTerm>(pin.entity()), registry_pin);
  EXPECT_EQ(netlist.instanceTerm(pin).instance, second);
  EXPECT_EQ(netlist.instanceTerm(pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(pin).net, net);
  ASSERT_EQ(netlist.instanceTerms(net).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(net).front(), pin);

  netlist.updateInstance(second, createInstance("second_renamed"));
  EXPECT_EQ(netlist.findInstance("second_renamed"), second);
  EXPECT_EQ(netlist.findInstanceTerm(second, "A"), pin);
  EXPECT_EQ(&netlist.instanceTerm(pin), cached_pin);
  EXPECT_EQ(&registry.get<const DesignInstanceTerm>(pin.entity()), registry_pin);
  EXPECT_EQ(netlist.instanceTerm(pin).instance, second);
  EXPECT_EQ(netlist.instanceTerm(pin).master_term, input_term);
  EXPECT_EQ(netlist.instanceTerm(pin).net, net);
  ASSERT_EQ(netlist.instanceTerms(net).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(net).front(), pin);
}

TEST_F(DesignStorageTest, FindsInstancePinsAfterRemovingMasterTermBeforeInstanceCreation)
{
  auto& netlist = design.netlistStorage();
  ASSERT_TRUE(library.masterTermStorage().destroyMasterTerm(input_term));
  const auto instance = netlist.createInstance(createInstance("u1"));

  EXPECT_FALSE(netlist.findInstanceTerm(instance, "A"));
  const auto y = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(y);
  EXPECT_EQ(netlist.instanceTerm(y).master_term, output_term);
}

TEST_F(DesignStorageTest, RejectsInvalidNetlistEnums)
{
  auto& netlist = design.netlistStorage();

  auto instance = createInstance("u1");
  instance.placement_status = static_cast<DesignPlacementStatus>(255);
  EXPECT_THROW((void) netlist.createInstance(instance), std::invalid_argument);

  auto io = DesignBlockTerm{.name = "IN"};
  io.direction = static_cast<DesignBlockTermDirection>(255);
  EXPECT_THROW((void) netlist.createBlockTerm(io), std::invalid_argument);

  auto net = DesignNet{.name = "n1"};
  net.source = static_cast<DesignNetSource>(255);
  EXPECT_THROW((void) netlist.createNet(net), std::invalid_argument);
}

TEST_F(DesignStorageTest, StoresComponentConstraintsAndNetNonDefaultRule)
{
  auto& constraints = design.constraintStorage();
  const auto region = constraints.createRegion(
      DesignRegion{.name = "FENCE", .type = DesignRegionType::kFence, .rectangles = {{0, 0, 1000, 1000}}});

  auto named = createInstance("named");
  named.flags
      = DesignInstanceFlag::kHasRegion | DesignInstanceFlag::kHasHalo | DesignInstanceFlag::kHaloSoft | DesignInstanceFlag::kHasRouteHalo;
  named.region = region;
  named.halo = DesignInstanceHalo{.left = 10, .bottom = 20, .right = 30, .top = 40};
  named.route_halo = DesignInstanceRouteHalo{.distance = 50, .min_layer = routing_layer, .max_layer = routing_layer};
  const auto named_id = design.netlistStorage().createInstance(named);

  auto bounded = createInstance("bounded");
  bounded.flags = DesignInstanceFlag::kHasRegionBounds;
  const std::array<Rect, 2> region_bounds{{{100, 200, 300, 400}, {500, 600, 700, 800}}};
  const auto bounded_id = design.netlistStorage().createInstance(bounded, region_bounds);

  const auto net = design.netlistStorage().createNet(
      DesignNet{.name = "wide_net", .flags = DesignNetFlag::kHasNonDefaultRule, .non_default_rule = non_default_rule});

  const auto& stored_named = design.netlistStorage().instance(named_id);
  EXPECT_EQ(stored_named.region, region);
  EXPECT_EQ(stored_named.halo.left, 10);
  EXPECT_EQ(stored_named.route_halo.distance, 50);
  const auto stored_bounds = design.netlistStorage().instance(bounded_id).region_bounds;
  ASSERT_EQ(stored_bounds.size(), 2u);
  EXPECT_EQ(stored_bounds, (std::vector<Rect>{region_bounds.begin(), region_bounds.end()}));
  EXPECT_EQ(design.netlistStorage().net(net).non_default_rule, non_default_rule);
  EXPECT_FALSE(constraints.destroyRegion(region));

  EXPECT_TRUE(design.netlistStorage().destroyNet(net));
  EXPECT_TRUE(design.netlistStorage().destroyInstance(named_id));
  EXPECT_TRUE(design.netlistStorage().destroyInstance(bounded_id));
  EXPECT_FALSE(design.netlistStorage().contains(bounded_id));
  EXPECT_TRUE(constraints.destroyRegion(region));
}

TEST_F(DesignStorageTest, PreservesZeroDistanceRouteHaloAndRejectsNegativeDistance)
{
  auto instance = createInstance("zero_route_halo");
  instance.flags = DesignInstanceFlag::kHasRouteHalo;
  instance.route_halo = {.distance = 0, .min_layer = routing_layer, .max_layer = routing_layer};
  const auto id = design.netlistStorage().createInstance(instance);
  const auto& stored = design.netlistStorage().instance(id);
  EXPECT_NE(stored.flags & DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_EQ(stored.route_halo.distance, 0);
  EXPECT_EQ(stored.route_halo.min_layer, routing_layer);
  EXPECT_EQ(stored.route_halo.max_layer, routing_layer);

  instance.name = "negative_route_halo";
  instance.route_halo.distance = -1;
  EXPECT_THROW((void) design.netlistStorage().createInstance(instance), std::invalid_argument);
}

TEST_F(DesignStorageTest, InlineRegionValuesSurviveMetadataUpdatesAndRejectInvalidReplacement)
{
  auto& netlist = design.netlistStorage();
  auto instance = createInstance("bounded_values");
  instance.flags = DesignInstanceFlag::kHasRegionBounds;
  instance.region_bounds = {{100, 200, 300, 400}, {500, 600, 700, 800}};
  const auto bounds = instance.region_bounds;
  const auto id = netlist.createInstance(instance);

  auto metadata = createInstance("bounded_renamed");
  metadata.origin = {70, 80};
  netlist.updateInstance(id, metadata);
  EXPECT_EQ(netlist.instance(id).name, "bounded_renamed");
  EXPECT_EQ(netlist.instance(id).origin, (Point{70, 80}));
  EXPECT_EQ(netlist.instance(id).region_bounds, bounds);
  EXPECT_NE(netlist.instance(id).flags & DesignInstanceFlag::kHasRegionBounds, 0u);

  auto invalid = netlist.instance(id);
  invalid.name = "rejected";
  invalid.region_bounds = {{100, 200, 100, 400}};
  const auto epoch = design.routingStorage().geometryEpoch();
  EXPECT_THROW(netlist.updateInstance(id, invalid), std::invalid_argument);
  EXPECT_FALSE(netlist.findInstance("rejected"));
  EXPECT_EQ(netlist.findInstance("bounded_renamed"), id);
  EXPECT_EQ(netlist.instance(id).region_bounds, bounds);
  EXPECT_EQ(design.routingStorage().geometryEpoch(), epoch);
}

TEST_F(DesignStorageTest, RejectsInconsistentComponentConstraintAndNetNdrFields)
{
  auto instance = createInstance("u1");
  instance.flags = DesignInstanceFlag::kHaloSoft;
  EXPECT_THROW((void) design.netlistStorage().createInstance(instance), std::invalid_argument);

  instance = createInstance("u2");
  instance.flags = DesignInstanceFlag::kHasRegionBounds;
  EXPECT_THROW((void) design.netlistStorage().createInstance(instance), std::invalid_argument);

  instance = createInstance("u3");
  instance.flags = DesignInstanceFlag::kHasRouteHalo;
  instance.route_halo.distance = 10;
  instance.route_halo.min_layer = routing_layer;
  EXPECT_THROW((void) design.netlistStorage().createInstance(instance), std::invalid_argument);

  EXPECT_THROW((void) design.netlistStorage().createNet(DesignNet{.name = "broken", .flags = DesignNetFlag::kHasNonDefaultRule}),
               std::invalid_argument);
}

TEST_F(DesignStorageTest, StoresAndValidatesOptionalNetOptions)
{
  auto& netlist = design.netlistStorage();
  const auto regular = netlist.createNet(DesignNet{.name = "signal"});
  const auto special = netlist.createSpecialNet(DesignNet{.name = "VDD"});

  netlist.setNetOptions(regular,
                        DesignNetOptions{.flags = DesignNetOptionsFlag::kHasOriginal | DesignNetOptionsFlag::kHasPattern
                                                  | DesignNetOptionsFlag::kHasEstimatedCapacitance | DesignNetOptionsFlag::kHasFrequency
                                                  | DesignNetOptionsFlag::kHasXTalk | DesignNetOptionsFlag::kHasStyle,
                                         .original = "source_signal",
                                         .pattern = DesignNetPattern::kSteiner,
                                         .estimated_capacitance = 1.25,
                                         .frequency = 2.5,
                                         .xtalk = 4,
                                         .style = 0});
  netlist.setNetOptions(
      special,
      DesignNetOptions{
          .flags = DesignNetOptionsFlag::kHasVoltage,
          .voltage = 900,
          .spacing_rules
          = {{.layer = routing_layer, .spacing = 12, .flags = DesignNetSpacingRuleFlag::kHasRange, .range_left = 20, .range_right = 40}}});

  const auto* regular_options = netlist.netOptions(regular);
  ASSERT_NE(regular_options, nullptr);
  EXPECT_EQ(regular_options->pattern, DesignNetPattern::kSteiner);
  EXPECT_EQ(regular_options->style, 0);
  const auto* special_options = netlist.netOptions(special);
  ASSERT_NE(special_options, nullptr);
  EXPECT_EQ(special_options->voltage, 900);
  ASSERT_EQ(special_options->spacing_rules.size(), 1u);
  EXPECT_EQ(special_options->spacing_rules[0].range_right, 40);

  EXPECT_THROW(netlist.setNetOptions(regular, DesignNetOptions{.flags = DesignNetOptionsFlag::kHasVoltage, .voltage = 900}),
               std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(special, DesignNetOptions{.flags = DesignNetOptionsFlag::kHasXTalk, .xtalk = 1}),
               std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(special, DesignNetOptions{.spacing_rules = {{.layer = routing_layer,
                                                                                  .spacing = 10,
                                                                                  .flags = DesignNetSpacingRuleFlag::kHasRange,
                                                                                  .range_left = 40,
                                                                                  .range_right = 20}}}),
               std::invalid_argument);

  EXPECT_TRUE(netlist.destroyNet(regular));
  EXPECT_TRUE(netlist.destroyNet(special));
}

void rejectNetChange()
{
  throw std::runtime_error("injected net observer failure");
}

void renameExistingSpecialNet(DesignNetlistStorage& netlist)
{
  netlist.updateNet(netlist.findSpecialNet("existing"), {.name = "pending"});
}

TEST_F(DesignStorageTest, FailedNetConstructionReleasesOnlyItsOwnNameAndEntity)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto existing = netlist.createSpecialNet({.name = "existing"});
  const auto live = registry.storage<DesignEntity>().free_list();
  {
    entt::scoped_connection failure{registry.on_construct<DesignNet>().connect<&rejectNetChange>()};
    EXPECT_THROW((void) netlist.createNet({.name = "pending"}), std::runtime_error);
  }
  EXPECT_FALSE(netlist.findRegularNet("pending"));
  {
    entt::scoped_connection rebuild{registry.on_construct<DesignNet>().connect<&DesignNetlistStorage::rebuildNameIndexes>(netlist)};
    EXPECT_THROW((void) netlist.createNet({.name = "pending"}), std::logic_error);
  }
  EXPECT_FALSE(netlist.findRegularNet("pending"));
  {
    entt::scoped_connection claim{registry.on_construct<DesignSpecialNet>().connect<&renameExistingSpecialNet>(netlist)};
    EXPECT_THROW((void) netlist.createSpecialNet({.name = "pending"}), std::logic_error);
  }
  EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
  EXPECT_EQ(netlist.netCount(), 1u);
  EXPECT_EQ(netlist.findSpecialNet("pending"), existing);
  EXPECT_FALSE(netlist.findSpecialNet("existing"));
  const auto retry = netlist.createNet({.name = "pending"});
  EXPECT_EQ(netlist.findRegularNet("pending"), retry);
  EXPECT_NE(retry, existing);
}

struct NetRenameRollback
{
  DesignNetlistStorage& netlist;
  DesignNet original;
  bool rebuild;
  bool reuse_name;

  void restore(DesignRegistry::registry_type& registry, DesignEntity entity)
  {
    registry.get<DesignNet>(entity) = original;
    if (rebuild) netlist.rebuildNameIndexes();
    if (reuse_name) (void) netlist.createNet({.name = "pending"});
    rejectNetChange();
  }
};

TEST_F(DesignStorageTest, NetRenameCleanupPreservesTheNameClaimedDuringObserverRollback)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = netlist.createNet({.name = "original"});
  for (const auto [rebuild, reuse] : {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}}) {
    NetRenameRollback rollback{netlist, netlist.net(net), rebuild, reuse};
    entt::scoped_connection failure{registry.on_update<DesignNet>().connect<&NetRenameRollback::restore>(rollback)};
    EXPECT_THROW(netlist.updateNet(net, {.name = "pending"}), std::runtime_error);
    EXPECT_EQ(netlist.findRegularNet("original"), net);
    EXPECT_EQ(netlist.net(net).name, "original");
    const auto pending = netlist.findRegularNet("pending");
    EXPECT_EQ(netlist.contains(pending), reuse);
    EXPECT_NE(pending, net);
  }
}

TEST_F(DesignStorageTest, FailedNetRenameRestoresMetadataAndNameLookups)
{
  auto& registry = design.designRegistry().registry();
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createNet({.name = "original", .flags = DesignNetFlag::kHasWeight, .weight = 4});
  const auto special = netlist.createSpecialNet({.name = "replacement"});
  {
    entt::scoped_connection failure{registry.on_update<DesignNet>().connect<&rejectNetChange>()};
    EXPECT_THROW(netlist.updateNet(net, {.name = "replacement", .flags = DesignNetFlag::kHasWeight, .weight = 8}),
                 std::runtime_error);
  }
  EXPECT_EQ(netlist.findRegularNet("original"), net);
  EXPECT_FALSE(netlist.findRegularNet("replacement"));
  EXPECT_EQ(netlist.findSpecialNet("replacement"), special);
  EXPECT_EQ(netlist.net(net).name, "original");
  EXPECT_EQ(netlist.net(net).weight, 4);
}

TEST_F(DesignStorageTest, RejectedDuplicateRestoredNamesPreserveAllPublishedIndexes)
{
  auto& registry = design.designRegistry().registry();
  auto& netlist = design.netlistStorage();
  const auto first_instance = netlist.createInstance(createInstance("first"));
  const auto second_instance = netlist.createInstance(createInstance("second"));
  const auto first_port = netlist.createBlockTerm({.name = "first"});
  const auto second_port = netlist.createBlockTerm({.name = "second"});
  const auto first_net = netlist.createNet({.name = "first"});
  const auto second_net = netlist.createNet({.name = "second"});
  const auto special = netlist.createSpecialNet({.name = "first"});
  const auto reject_duplicate = [&](std::string& name) {
    name = "first";
    EXPECT_THROW(netlist.rebuildNameIndexes(), std::logic_error);
    EXPECT_EQ(netlist.findInstance("first"), first_instance);
    EXPECT_EQ(netlist.findInstance("second"), second_instance);
    EXPECT_EQ(netlist.findBlockTerm("first"), first_port);
    EXPECT_EQ(netlist.findBlockTerm("second"), second_port);
    EXPECT_EQ(netlist.findRegularNet("first"), first_net);
    EXPECT_EQ(netlist.findRegularNet("second"), second_net);
    EXPECT_EQ(netlist.findSpecialNet("first"), special);
    name = "second";
  };
  reject_duplicate(registry.get<DesignInstance>(second_instance.entity()).name);
  reject_duplicate(registry.get<DesignBlockTerm>(second_port.entity()).name);
  reject_duplicate(registry.get<DesignNet>(second_net.entity()).name);
  registry.get<DesignNet>(second_net.entity()).name = "restored";
  EXPECT_NO_THROW(netlist.rebuildNameIndexes());
  EXPECT_EQ(netlist.findRegularNet("restored"), second_net);
  EXPECT_FALSE(netlist.findRegularNet("second"));
}

TEST_F(DesignStorageTest, OnlyAnUnreferencedNetCanBeRetiredAndReused)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto net = netlist.createSpecialNet({.name = "VDD"});
  netlist.addSpecialNetWildcard(net, "A");
  EXPECT_FALSE(netlist.destroyNet(net));
  netlist.clearSpecialNetWildcards(net);
  const auto wire = routing.createWire({.net = net});
  EXPECT_FALSE(netlist.contains(DesignNetId{wire.entity()}));
  EXPECT_FALSE(netlist.destroyNet(net));
  ASSERT_TRUE(routing.destroyWire(wire));
  ASSERT_TRUE(netlist.destroyNet(net));
  const auto replacement = netlist.createSpecialNet({.name = "VDD"});
  EXPECT_NE(net, replacement);
  EXPECT_FALSE(netlist.destroyNet(net));
  netlist.updateNet(replacement, {.name = "POWER", .flags = DesignNetFlag::kUnmodeledRouting});
  EXPECT_EQ(netlist.findSpecialNet("POWER"), replacement);
  EXPECT_EQ(netlist.findUnmodeledRouting(), replacement);
  EXPECT_FALSE(netlist.destroyNet(replacement));
}

TEST_F(DesignStorageTest, ReplacingConnectionsMovesOnlyTheSelectedNetKindAndAcceptsBorrowedInputs)
{
  auto& netlist = design.netlistStorage();
  const auto regular = netlist.createNet({.name = "signal"});
  const auto source = netlist.createSpecialNet({.name = "source"});
  const auto target = netlist.createSpecialNet({.name = "target"});
  const auto instance = netlist.createInstance(createInstance("buffer"));
  const auto input = netlist.findInstanceTerm(instance, input_term);
  const auto output = netlist.findInstanceTerm(instance, output_term);
  const auto first = netlist.createBlockTerm({.name = "first"});
  const auto second = netlist.createBlockTerm({.name = "second"});
  const auto third = netlist.createBlockTerm({.name = "third"});
  netlist.connect(input, regular);
  netlist.connect(first, regular);
  netlist.connect(input, source);
  netlist.connect(first, source);
  netlist.connect(second, source);
  netlist.connect(output, target);
  netlist.connect(third, target);
  netlist.connect(output, target);
  netlist.connect(third, target);
  EXPECT_EQ(netlist.instanceTerms(target).size(), 1u);
  EXPECT_EQ(netlist.blockTerms(target).size(), 1u);
  EXPECT_THROW(netlist.disconnect(output, source), std::logic_error);
  EXPECT_THROW(netlist.disconnect(third, source), std::logic_error);

  netlist.replaceConnections(target, netlist.instanceTerms(source), netlist.blockTerms(source).first(1));
  EXPECT_TRUE(netlist.instanceTerms(source).empty());
  ASSERT_EQ(netlist.blockTerms(source).size(), 1u);
  EXPECT_EQ(netlist.blockTerms(source).front(), second);
  EXPECT_EQ(netlist.instanceTerm(input).special_net, target);
  EXPECT_EQ(netlist.blockTerm(first).special_net, target);
  EXPECT_FALSE(netlist.instanceTerm(output).special_net);
  EXPECT_FALSE(netlist.blockTerm(third).special_net);
  EXPECT_EQ(netlist.instanceTerm(input).net, regular);
  EXPECT_EQ(netlist.blockTerm(first).net, regular);

  netlist.replaceConnections(target, netlist.instanceTerms(target), netlist.blockTerms(source));
  EXPECT_TRUE(netlist.blockTerms(source).empty());
  EXPECT_EQ(netlist.blockTerm(second).special_net, target);
  EXPECT_FALSE(netlist.blockTerm(first).special_net);
  const auto before = design.designRegistry().geometryEpoch();
  netlist.replaceConnections(target, netlist.instanceTerms(target), {});
  EXPECT_GT(design.designRegistry().geometryEpoch(), before);
  EXPECT_FALSE(netlist.blockTerm(second).special_net);
  netlist.connect(second, target);
  netlist.disconnectAll(target);
  EXPECT_FALSE(netlist.blockTerm(second).special_net);
  EXPECT_FALSE(netlist.instanceTerm(input).special_net);
  netlist.replaceConnections(regular, {}, {});
  EXPECT_FALSE(netlist.instanceTerm(input).net);
  EXPECT_FALSE(netlist.blockTerm(first).net);
  EXPECT_TRUE(netlist.destroyNet(regular));
}

TEST_F(DesignStorageTest, MissingRestoredReverseLinksAreRejectedBeforeClearingForwardLinks)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = netlist.createNet({.name = "signal"});
  const auto instance = netlist.createInstance(createInstance("buffer"));
  const auto input = netlist.findInstanceTerm(instance, input_term);
  const auto port = netlist.createBlockTerm({.name = "IN"});
  netlist.connect(input, net);
  netlist.connect(port, net);
  registry.remove<DesignNetInstanceTerms>(net.entity());
  registry.remove<DesignNetBlockTerms>(net.entity());
  EXPECT_THROW(netlist.disconnect(input, net), std::logic_error);
  EXPECT_THROW(netlist.disconnect(port, net), std::logic_error);
  EXPECT_EQ(netlist.instanceTerm(input).net, net);
  EXPECT_EQ(netlist.blockTerm(port).net, net);
  netlist.replaceConnections(net, std::array{input}, std::array{port});
  ASSERT_EQ(netlist.instanceTerms(net).size(), 1u);
  ASSERT_EQ(netlist.blockTerms(net).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(net).front(), input);
  EXPECT_EQ(netlist.blockTerms(net).front(), port);
}

TEST_F(DesignStorageTest, NetIdentityWeightAndMustJoinAreValidatedBeforePublishing)
{
  auto& netlist = design.netlistStorage();
  const auto reject = [&](DesignNet value) {
    EXPECT_THROW((void) netlist.createNet(value), std::invalid_argument);
    EXPECT_EQ(netlist.netCount(), 0u);
  };
  reject({});
  reject({.name = "signal", .use = static_cast<DesignSignalUse>(255)});
  reject({.name = "signal", .flags = 1u << 31});
  reject({.name = "signal", .flags = DesignNetFlag::kHasWeight, .weight = -1});
  reject({.name = "signal", .weight = 1});
  const auto net = netlist.createNet({.name = "signal", .flags = DesignNetFlag::kHasWeight, .weight = 1});
  const auto term = netlist.createBlockTerm({.name = "OUT"});
  netlist.connect(term, net);
  EXPECT_FALSE(netlist.destroyNet(net));
  const DesignNet must_join{.name = "joined", .flags = DesignNetFlag::kMustJoin};
  EXPECT_THROW(netlist.updateNet(net, must_join), std::invalid_argument);
  EXPECT_EQ(netlist.findRegularNet("signal"), net);
  EXPECT_EQ(netlist.net(net).weight, 1);
  EXPECT_FALSE(netlist.findRegularNet("joined"));
  netlist.disconnect(term, net);
  netlist.updateNet(net, must_join);
  EXPECT_EQ(netlist.findRegularNet("joined"), net);
  EXPECT_FALSE(netlist.findRegularNet("signal"));
  EXPECT_TRUE(netlist.destroyNet(net));
  EXPECT_FALSE(netlist.destroyNet(net));
  EXPECT_THROW((void) netlist.net(net), std::out_of_range);
}

TEST_F(DesignStorageTest, NetNdrReferencesRequireOneLiveRuleAndInvalidateGeometryWhenChanged)
{
  auto& netlist = design.netlistStorage();
  auto& routing = design.routingStorage();
  const auto net = netlist.createNet({.name = "normal"});
  const auto local = routing.createNonDefaultRule({.name = "local"});
  const auto retired = routing.createNonDefaultRule({.name = "old"});
  ASSERT_TRUE(routing.destroyNonDefaultRule(retired));
  const auto stale = tech.registry().create();
  tech.registry().destroy(stale);
  const auto before = routing.geometryEpoch();
  const auto reject = [&](TechNonDefaultRuleId tech_rule, DesignNonDefaultRuleId local_rule) {
    EXPECT_THROW(netlist.updateNet(net, {.name = "wide", .flags = DesignNetFlag::kHasNonDefaultRule,
                                        .non_default_rule = tech_rule, .design_non_default_rule = local_rule}),
                 std::invalid_argument);
    EXPECT_EQ(netlist.findNet("normal"), net);
    EXPECT_FALSE(netlist.findNet("wide"));
    EXPECT_EQ(routing.geometryEpoch(), before);
  };
  reject(TechNonDefaultRuleId{stale}, {});
  reject(TechNonDefaultRuleId{tech_via.entity()}, {});
  reject({}, retired);
  reject({}, DesignNonDefaultRuleId{net.entity()});
  reject(non_default_rule, local);
  EXPECT_THROW(netlist.updateNet(net, {.name = "wide", .design_non_default_rule = local}), std::invalid_argument);

  const DesignNet wide{.name = "wide", .flags = DesignNetFlag::kHasNonDefaultRule, .non_default_rule = non_default_rule};
  netlist.updateNet(net, wide);
  EXPECT_GT(routing.geometryEpoch(), before);
  const auto wide_epoch = routing.geometryEpoch();
  netlist.updateNet(net, wide);
  EXPECT_EQ(routing.geometryEpoch(), wide_epoch);
  netlist.updateNet(net, {.name = "wide", .flags = DesignNetFlag::kHasNonDefaultRule, .design_non_default_rule = local});
  EXPECT_GT(routing.geometryEpoch(), wide_epoch);
  EXPECT_FALSE(netlist.net(net).non_default_rule);
  EXPECT_EQ(netlist.net(net).design_non_default_rule, local);
}

TEST_F(DesignStorageTest, NetOptionsAcceptEachPatternAndRequireMatchingPresenceFlags)
{
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createNet({.name = "clock"});
  for (const auto pattern : {DesignNetPattern::kBalanced, DesignNetPattern::kSteiner, DesignNetPattern::kTrunk,
                             DesignNetPattern::kWiredLogic}) {
    SCOPED_TRACE(static_cast<int>(pattern));
    netlist.setNetOptions(net, {.flags = DesignNetOptionsFlag::kHasPattern, .pattern = pattern});
    ASSERT_NE(netlist.netOptions(net), nullptr);
    EXPECT_EQ(netlist.netOptions(net)->pattern, pattern);
  }
  const auto reject = [&](DesignNetOptions value) {
    EXPECT_THROW(netlist.setNetOptions(net, value), std::invalid_argument);
    ASSERT_NE(netlist.netOptions(net), nullptr);
    EXPECT_EQ(netlist.netOptions(net)->pattern, DesignNetPattern::kWiredLogic);
  };
  reject({});
  reject({.flags = 1u << 31});
  reject({.flags = DesignNetOptionsFlag::kHasPattern});
  reject({.flags = DesignNetOptionsFlag::kHasPattern, .pattern = static_cast<DesignNetPattern>(255)});
  reject({.flags = DesignNetOptionsFlag::kHasStyle, .pattern = DesignNetPattern::kSteiner});
  reject({.flags = DesignNetOptionsFlag::kHasOriginal});
  reject({.flags = DesignNetOptionsFlag::kHasStyle, .original = "CLK"});
  reject({.spacing_rules = {{.layer = routing_layer, .spacing = 2}}});
  netlist.setNetOptions(net, {.flags = DesignNetOptionsFlag::kHasOriginal, .original = "CLK"});
  EXPECT_EQ(netlist.netOptions(net)->pattern, DesignNetPattern::kNone);
}

TEST_F(DesignStorageTest, NetOptionMeasuresRequireFiniteNonnegativeAndFlaggedValues)
{
  auto& netlist = design.netlistStorage();
  const auto net = netlist.createNet({.name = "signal"});
  const auto special = netlist.createSpecialNet({.name = "power"});
  for (const double invalid : {-1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    SCOPED_TRACE(invalid);
    EXPECT_THROW(netlist.setNetOptions(net, {.flags = DesignNetOptionsFlag::kHasEstimatedCapacitance,
                                             .estimated_capacitance = invalid}), std::invalid_argument);
    EXPECT_THROW(netlist.setNetOptions(net, {.flags = DesignNetOptionsFlag::kHasFrequency, .frequency = invalid}),
                 std::invalid_argument);
  }
  const auto style = DesignNetOptionsFlag::kHasStyle;
  EXPECT_THROW(netlist.setNetOptions(net, {.flags = style, .estimated_capacitance = 1.0}), std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(net, {.flags = style, .frequency = 1.0}), std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(net, {.flags = style, .xtalk = 1}), std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(net, {.flags = DesignNetOptionsFlag::kHasXTalk, .xtalk = -1}), std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(net, {.flags = style, .style = -1}), std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(net, {.flags = DesignNetOptionsFlag::kHasXTalk, .style = 1}), std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(special, {.flags = style, .voltage = 1}), std::invalid_argument);
  EXPECT_THROW(netlist.setNetOptions(special, {.flags = DesignNetOptionsFlag::kHasVoltage, .voltage = -1}), std::invalid_argument);
  EXPECT_EQ(netlist.netOptions(net), nullptr);
  EXPECT_EQ(netlist.netOptions(special), nullptr);
  netlist.setNetOptions(net, {.flags = style | DesignNetOptionsFlag::kHasFrequency | DesignNetOptionsFlag::kHasXTalk
                                      | DesignNetOptionsFlag::kHasEstimatedCapacitance});
  netlist.setNetOptions(special, {.flags = DesignNetOptionsFlag::kHasVoltage});
  EXPECT_EQ(netlist.netOptions(net)->estimated_capacitance, 0.0);
  EXPECT_EQ(netlist.netOptions(special)->voltage, 0);
}

TEST_F(DesignStorageTest, SpecialNetSpacingOnlyOptionsRequireRoutingLayersAndOrderedRanges)
{
  auto& netlist = design.netlistStorage();
  const auto special = netlist.createSpecialNet({.name = "power"});
  const auto stale = tech.registry().create();
  tech.registry().destroy(stale);
  const auto range = DesignNetSpacingRuleFlag::kHasRange;
  const DesignNetSpacingRule valid{.layer = routing_layer, .spacing = 0, .flags = range, .range_left = 3, .range_right = 3};
  netlist.setNetOptions(special, {.spacing_rules = {valid}});
  const auto reject = [&](DesignNetSpacingRule invalid) {
    EXPECT_THROW(netlist.setNetOptions(special, {.spacing_rules = {valid, invalid}}), std::invalid_argument);
    ASSERT_NE(netlist.netOptions(special), nullptr);
    ASSERT_EQ(netlist.netOptions(special)->spacing_rules.size(), 1u);
    EXPECT_EQ(netlist.netOptions(special)->spacing_rules.front().range_right, 3);
  };
  reject({});
  reject({.layer = TechRoutingLayerId{stale}});
  reject({.layer = TechRoutingLayerId{tech_via.entity()}});
  reject({.layer = routing_layer, .spacing = -1});
  reject({.layer = routing_layer, .flags = 2});
  reject({.layer = routing_layer, .flags = range, .range_left = -1});
  reject({.layer = routing_layer, .flags = range, .range_left = 2, .range_right = 1});
  reject({.layer = routing_layer, .range_left = 2});
  reject({.layer = routing_layer, .range_right = 2});
}

TEST_F(DesignStorageTest, StoresNetAliasesAsOptionalRawProvenance)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto net = netlist.createNet(DesignNet{.name = "canonical"});
  const std::vector<std::string> names{R"(\rtl_alias[0])", "canonical", R"(\rtl_alias[0])", ""};

  EXPECT_EQ(netlist.netAliases(net), nullptr);
  netlist.setNetAliases(net, DesignNetAliases{.names = names});
  const auto* aliases = netlist.netAliases(net);
  ASSERT_NE(aliases, nullptr);
  EXPECT_EQ(aliases->names, names);
  EXPECT_FALSE(netlist.findNet(R"(\rtl_alias[0])"));

  auto renamed = netlist.net(net);
  renamed.name = "canonical_renamed";
  netlist.updateNet(net, std::move(renamed));
  EXPECT_EQ(netlist.findNet("canonical_renamed"), net);
  ASSERT_NE(netlist.netAliases(net), nullptr);
  EXPECT_EQ(netlist.netAliases(net)->names, names);

  netlist.setNetAliases(net, {});
  EXPECT_EQ(netlist.netAliases(net), nullptr);
  netlist.setNetAliases(net, DesignNetAliases{.names = names});
  EXPECT_TRUE(netlist.destroyNet(net));
  EXPECT_FALSE(registry.all_of<DesignNetAliases>(net.entity()));
}

}  // namespace
}  // namespace eccdb
