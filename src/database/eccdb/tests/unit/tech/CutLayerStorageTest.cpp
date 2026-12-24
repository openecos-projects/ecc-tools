// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

#include "TechConstructionFailure.h"
#include "tech/cut_layer/storage/CutLayerStorage.h"

namespace eccdb {
namespace {

static_assert(std::is_same_v<decltype(TechCutLef58CutClassRule::name), std::string>);
static_assert(std::is_same_v<decltype(TechCutLef58SpacingTableRule::cutclass1_names), std::vector<std::string>>);

class CutLayerStorageTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    TechLayerInfo base{.name = "V1", .mask_count = 1};

    TechCutLayer cut;
    cut.flags = TechCutLayerFlag::kHasWidth | TechCutLayerFlag::kHasResistance;
    cut.width = 90;
    cut.resistance_per_cut = 1.5;

    layer = storage.createLayer(std::move(base), std::move(cut));
  }

  template <typename Rule>
  using RuleId = EnttId<TechEntity, Rule>;

  template <typename Rule>
  void checkRuleLifecycle(RuleId<Rule> id, bool (TechCutLayerStorage::*has)(RuleId<Rule>) const,
                          RuleId<Rule> (TechCutLayerStorage::*find)(uint32_t) const,
                          const Rule& (TechCutLayerStorage::*read)(RuleId<Rule>) const,
                          TechCutLayerId (TechCutLayerStorage::*owner)(RuleId<Rule>) const,
                          bool (TechCutLayerStorage::*destroy)(RuleId<Rule>))
  {
    const auto count = storage.ruleCount(layer);
    ASSERT_TRUE((storage.*has)(id));
    EXPECT_EQ((storage.*find)(id.packed()), id);
    EXPECT_EQ(&(storage.*read)(id), &storage.registry().get<Rule>(id.entity()));
    EXPECT_EQ((storage.*owner)(id), layer);
    const RuleId<Rule> wrong_kind{layer.entity()};
    EXPECT_FALSE((storage.*has)(wrong_kind));
    EXPECT_FALSE((storage.*find)(wrong_kind.packed()));
    EXPECT_FALSE((storage.*destroy)(wrong_kind));
    ASSERT_TRUE((storage.*destroy)(id));
    EXPECT_EQ(storage.ruleCount(layer), count - 1);
    EXPECT_FALSE((storage.*has)(id));
    EXPECT_FALSE((storage.*find)(id.packed()));
    EXPECT_THROW((void) (storage.*read)(id), std::out_of_range);
    EXPECT_THROW((void) (storage.*owner)(id), std::out_of_range);
    EXPECT_FALSE((storage.*destroy)(id));
  }

  template <typename Rule>
  void checkSingletonReferences(RuleId<Rule> (TechCutLayerStorage::*set)(TechCutLayerId, Rule),
                                RuleId<Rule> (TechCutLayerStorage::*get)(TechCutLayerId) const,
                                bool (TechCutLayerStorage::*destroy)(RuleId<Rule>))
  {
    using Reference = TechRuleRef<RuleId<Rule>>;
    auto& entities = storage.registry();
    EXPECT_FALSE((storage.*get)(layer));
    entities.emplace<Reference>(layer.entity());
    EXPECT_FALSE((storage.*get)(layer));
    EXPECT_EQ(storage.ruleCount(layer), 0u);
    const auto id = (storage.*set)(layer, {});
    ASSERT_EQ((storage.*get)(layer), id);
    EXPECT_EQ((storage.*set)(layer, {}), id);
    EXPECT_EQ(storage.ruleCount(layer), 1u);
    entities.get<Reference>(layer.entity()).rule = RuleId<Rule>{layer.entity()};
    EXPECT_THROW((void) (storage.*get)(layer), std::logic_error);
    EXPECT_THROW((void) (storage.*set)(layer, {}), std::logic_error);
    EXPECT_THROW((void) (storage.*destroy)(id), std::logic_error);
    entities.remove<Reference>(layer.entity());
    EXPECT_THROW((void) (storage.*destroy)(id), std::logic_error);
    ASSERT_TRUE(entities.valid(id.entity()));
    entities.emplace<Reference>(layer.entity(), Reference{id});
    EXPECT_TRUE((storage.*destroy)(id));
    EXPECT_FALSE(entities.all_of<Reference>(layer.entity()));
  }

  template <typename Rule>
  void checkSingletonPublicationRollback(const char* name, RuleId<Rule> (TechCutLayerStorage::*set)(TechCutLayerId, Rule),
                                         RuleId<Rule> (TechCutLayerStorage::*get)(TechCutLayerId) const)
  {
    SCOPED_TRACE(name);
    auto& entities = storage.registry();
    const auto owner = storage.createLayer({.name = name}, {});
    const auto live = entities.storage<TechEntity>().free_list();
    {
      test::FailingTechObserver observer;
      entt::scoped_connection failure{
          entities.on_construct<TechRuleRef<RuleId<Rule>>>().template connect<&test::FailingTechObserver::fail>(observer)};
      EXPECT_THROW((void) (storage.*set)(owner, {}), test::TechConstructionFailure);
      EXPECT_EQ(observer.observed, owner.entity());
    }
    EXPECT_EQ(entities.storage<TechEntity>().free_list(), live);
    EXPECT_EQ(storage.ruleCount(owner), 0u);
    RuleId<Rule> current;
    EXPECT_NO_THROW(current = (storage.*get)(owner));
    EXPECT_FALSE(current);
    RuleId<Rule> retry;
    ASSERT_NO_THROW(retry = (storage.*set)(owner, {}));
    EXPECT_EQ((storage.*get)(owner), retry);
    EXPECT_EQ(storage.ruleCount(owner), 1u);
  }

  TechRegistry registry;
  TechCutLayerStorage storage{registry};
  TechCutLayerId layer;
};

TEST_F(CutLayerStorageTest, CreatesLayerInSharedRegistry)
{
  EXPECT_TRUE(storage.contains(layer));
  EXPECT_EQ(storage.layerInfo(layer).name, "V1");
  EXPECT_EQ(storage.layerInfo(layer).mask_count, 1u);
  EXPECT_EQ(storage.cutLayer(layer).width, 90);
  EXPECT_TRUE((storage.cutLayer(layer).flags & TechCutLayerFlag::kHasResistance) != 0u);
  EXPECT_TRUE((storage.registry().all_of<TechLayerInfo, TechCutLayer>(layer.entity())));
}

TEST_F(CutLayerStorageTest, RejectsInvalidLayerMetadataAndNonLayerHandles)
{
  EXPECT_THROW((void) storage.createLayer({}, {}), std::invalid_argument);
  EXPECT_THROW((void) storage.createLayer({.name = "V2", .mask_count = 0}, {}), std::invalid_argument);
  const auto& view = std::as_const(storage);
  EXPECT_EQ(&view.registry(), &registry.registry());
  EXPECT_EQ(view.layerInfo(layer).name, "V1");
  EXPECT_EQ(view.cutLayer(layer).width, 90);
  EXPECT_EQ(view.findLayerById(layer.packed()), layer);
  const auto rule = storage.addSpacingRule(layer, {.spacing = 8});
  for (auto invalid : {TechCutLayerId{}, TechCutLayerId{rule.entity()}}) {
    EXPECT_FALSE(view.contains(invalid));
    EXPECT_FALSE(view.findLayerById(invalid.packed()));
    EXPECT_THROW((void) storage.addEnclosureRule(invalid, {}), std::out_of_range);
  }
  EXPECT_EQ(storage.ruleCount(layer), 1u);
}

TEST_F(CutLayerStorageTest, RollsBackPartiallyConstructedEntities)
{
  auto& entities = storage.registry();
  test::expectTechRollback<TechCutLayer>(entities, [&] { return storage.createLayer({.name = "V2"}, {}); });
  test::expectTechRollback<TechRuleOwner>(entities, [&] { return storage.addSpacingRule(layer, {}); });
  test::expectTechRollback<TechCutSpacingRule>(entities, [&] { return storage.addSpacingRule(layer, {}); });
  test::expectTechRollback<TechCutArraySpacingRule>(entities, [&] { return storage.setArraySpacingRule(layer, {}); });
  test::expectTechRollback<TechCutLef58EolEnclosureRule>(entities, [&] { return storage.setLef58EolEnclosureRule(layer, {}); });
  test::expectTechRollback<TechCutLef58EolSpacingRule>(entities, [&] { return storage.setLef58EolSpacingRule(layer, {}); });
  EXPECT_EQ(storage.ruleCount(layer), 0u);
  EXPECT_TRUE(storage.spacingRules(layer).empty());
  EXPECT_TRUE(storage.addSpacingRule(layer, {.spacing = 8}));
}

TEST_F(CutLayerStorageTest, FailedSingletonReferencePublicationLeavesLayerReusable)
{
  using Storage = TechCutLayerStorage;
  checkSingletonPublicationRollback("ARRAY", &Storage::setArraySpacingRule, &Storage::arraySpacingRule);
  checkSingletonPublicationRollback("EOL_ENCLOSURE", &Storage::setLef58EolEnclosureRule, &Storage::lef58EolEnclosureRule);
  checkSingletonPublicationRollback("EOL_SPACING", &Storage::setLef58EolSpacingRule, &Storage::lef58EolSpacingRule);
}

TEST_F(CutLayerStorageTest, ValidatesSpacingQualifiersBeforeAttachingRules)
{
  using namespace TechCutSpacingRuleFlag;
  const auto reject = [&](TechCutSpacingRule rule) {
    EXPECT_THROW((void) storage.addSpacingRule(layer, std::move(rule)), std::invalid_argument);
    EXPECT_EQ(storage.ruleCount(layer), 0u);
  };
  reject({.spacing = -1});
  reject({.flags = kSameNetPgOnly});
  reject({.flags = kHasSecondLayer});
  reject({.flags = kStack});
  reject({.flags = kExceptSamePgNet});
  reject({.flags = kHasCutArea, .cut_area = -1});
  const auto same_net = storage.addSpacingRule(layer, {.flags = kSameNetPgOnly | kSameNet});
  const auto stacked = storage.addSpacingRule(layer, {.flags = kHasSecondLayer | kStack, .second_layer_name = "V2"});
  const auto adjacent = storage.addSpacingRule(layer, {.flags = kHasAdjacentCuts | kExceptSamePgNet,
                                                       .adjacent_cut_count = 2, .adjacent_cut_within = 10});
  const auto area = storage.addSpacingRule(layer, {.flags = kHasCutArea, .cut_area = 0});
  EXPECT_EQ(storage.spacingRules(layer), (std::vector{same_net, stacked, adjacent, area}));
  EXPECT_EQ(storage.spacingRule(stacked).second_layer_name, "V2");
}

TEST_F(CutLayerStorageTest, PreservesArraySpacingOnMalformedReplacement)
{
  TechCutArraySpacingRule initial{.flags = TechCutArraySpacingRuleFlag::kHasViaWidth, .via_width = 0, .items = {{1, 0}, {2, 8}}};
  const auto id = storage.setArraySpacingRule(layer, initial);
  const auto reject = [&](TechCutArraySpacingRule rule) {
    EXPECT_THROW((void) storage.setArraySpacingRule(layer, std::move(rule)), std::invalid_argument);
    ASSERT_EQ(storage.arraySpacingRule(layer), id);
    ASSERT_EQ(storage.arraySpacingRule(id).items.size(), 2u);
    EXPECT_EQ(storage.arraySpacingRule(id).items.back().spacing, 8);
  };
  reject({.flags = TechCutArraySpacingRuleFlag::kHasViaWidth, .via_width = -1});
  reject({.items = {{0, 10}}});
  reject({.items = {{2, 10}, {2, 11}}});
  reject({.items = {{2, 10}, {1, 11}}});
  reject({.items = {{1, -1}}});
}

TEST_F(CutLayerStorageTest, RejectsEmptyOrNegativeOrthogonalSpacingRows)
{
  EXPECT_THROW((void) storage.addOrthogonalSpacingTableRule(layer, {}), std::invalid_argument);
  EXPECT_THROW((void) storage.addOrthogonalSpacingTableRule(layer, {.items = {{-1, 0}}}), std::invalid_argument);
  EXPECT_THROW((void) storage.addOrthogonalSpacingTableRule(layer, {.items = {{0, 0}, {1, -1}}}), std::invalid_argument);
  EXPECT_TRUE(storage.orthogonalSpacingTableRules(layer).empty());
  EXPECT_EQ(storage.ruleCount(layer), 0u);
}

TEST_F(CutLayerStorageTest, DetectsBrokenForwardAndReverseSpacingRelations)
{
  const auto id = storage.addSpacingRule(layer, {.spacing = 8});
  const auto other = storage.createLayer({.name = "V2"}, {});
  auto& entities = storage.registry();
  auto& owner = entities.get<TechRuleOwner>(id.entity()).owner;
  owner = other.entity();
  EXPECT_THROW((void) storage.spacingRules(layer), std::logic_error);
  EXPECT_THROW((void) storage.destroySpacingRule(id), std::logic_error);
  owner = layer.entity();
  auto& refs = entities.get<TechRuleRefs<TechCutSpacingRuleId>>(layer.entity()).values;
  refs.front() = TechCutSpacingRuleId{other.entity()};
  EXPECT_THROW((void) storage.spacingRules(layer), std::logic_error);
  EXPECT_THROW((void) storage.destroySpacingRule(id), std::logic_error);
  entities.destroy(other.entity());
  EXPECT_THROW((void) storage.spacingRules(layer), std::logic_error);
  refs.front() = id;
  EXPECT_TRUE(storage.destroySpacingRule(id));
  EXPECT_TRUE(storage.spacingRules(layer).empty());
}

TEST_F(CutLayerStorageTest, RepairsEmptySingletonSlotsAndRejectsDanglingReferences)
{
  using Storage = TechCutLayerStorage;
  checkSingletonReferences(&Storage::setArraySpacingRule, &Storage::arraySpacingRule, &Storage::destroyArraySpacingRule);
  checkSingletonReferences(&Storage::setLef58EolEnclosureRule, &Storage::lef58EolEnclosureRule, &Storage::destroyLef58EolEnclosureRule);
  checkSingletonReferences(&Storage::setLef58EolSpacingRule, &Storage::lef58EolSpacingRule, &Storage::destroyLef58EolSpacingRule);
}

TEST_F(CutLayerStorageTest, TracksNativeRulesByTypeAndInvalidatesDeletedIds)
{
  using Storage = TechCutLayerStorage;
  const auto spacing = storage.addSpacingRule(layer, {.spacing = 10});
  const auto enclosure = storage.addEnclosureRule(layer, {.side = CutLayerSide::kBelow, .overhang1 = 2});
  const auto array = storage.setArraySpacingRule(layer, {.items = {{1, 8}}});
  const auto table = storage.addOrthogonalSpacingTableRule(layer, {.items = {{2, 5}}});
  ASSERT_EQ(storage.ruleCount(layer), 4u);
  EXPECT_FALSE(storage.enclosureRule(layer, CutLayerSide::kAbove));
  EXPECT_EQ(storage.enclosureRule(enclosure).overhang1, 2);
  EXPECT_EQ(storage.orthogonalSpacingTableRules(layer), std::vector{table});
  checkRuleLifecycle(spacing, &Storage::hasSpacingRule, &Storage::findSpacingRuleById, &Storage::spacingRule,
                     &Storage::spacingRuleOwner, &Storage::destroySpacingRule);
  checkRuleLifecycle(enclosure, &Storage::hasEnclosureRule, &Storage::findEnclosureRuleById, &Storage::enclosureRule,
                     &Storage::enclosureRuleOwner, &Storage::destroyEnclosureRule);
  checkRuleLifecycle(array, &Storage::hasArraySpacingRule, &Storage::findArraySpacingRuleById, &Storage::arraySpacingRule,
                     &Storage::arraySpacingRuleOwner, &Storage::destroyArraySpacingRule);
  checkRuleLifecycle(table, &Storage::hasOrthogonalSpacingTableRule, &Storage::findOrthogonalSpacingTableRuleById,
                     &Storage::orthogonalSpacingTableRule, &Storage::orthogonalSpacingTableRuleOwner, &Storage::destroyOrthogonalSpacingTableRule);
  EXPECT_THROW((void) storage.spacingRule(spacing), std::out_of_range);
  EXPECT_THROW((void) storage.orthogonalSpacingTableRule(table), std::out_of_range);
  EXPECT_EQ(storage.ruleCount(layer), 0u);
}

TEST_F(CutLayerStorageTest, TracksLef58AndDensityRulesByTypeAndInvalidatesDeletedIds)
{
  using Storage = TechCutLayerStorage;
  const auto cut_class = storage.addLef58CutClassRule(layer, {.name = "A", .via_width = 10});
  const auto enclosure = storage.addLef58EnclosureRule(layer, {.cutclass_name = "A", .overhang1 = 5});
  const auto edge = storage.addLef58EnclosureEdgeRule(layer, {.cutclass_name = "A", .overhang = 4});
  const auto eol = storage.setLef58EolEnclosureRule(layer, {.eol_width = 8});
  const auto spacing = storage.setLef58EolSpacingRule(layer, {.cutclass_name = "A", .cut_spacing1 = 9});
  const auto table = storage.addLef58SpacingTableRule(layer, {.cutclass1_names = {"A"}, .cutclass2_names = {"B"}, .cells = {{}}});
  const auto density = storage.addCurrentDensityRule(layer, {.table_entries = {1.5}});
  ASSERT_EQ(storage.ruleCount(layer), 7u);
  EXPECT_EQ(storage.lef58CutClassRules(layer), std::vector{cut_class});
  EXPECT_EQ(storage.lef58EnclosureRules(layer), std::vector{enclosure});
  EXPECT_EQ(storage.lef58EnclosureEdgeRules(layer), std::vector{edge});
  EXPECT_EQ(storage.lef58SpacingTableRules(layer), std::vector{table});
  EXPECT_EQ(storage.currentDensityRules(layer), std::vector{density});
  EXPECT_EQ(storage.lef58EnclosureRule(enclosure).overhang1, 5);
  EXPECT_EQ(storage.lef58EnclosureEdgeRule(edge).overhang, 4);
  EXPECT_EQ(storage.setLef58EolEnclosureRule(layer, {.eol_width = 12}), eol);
  EXPECT_EQ(storage.lef58EolEnclosureRule(eol).eol_width, 12);
  checkRuleLifecycle(enclosure, &Storage::hasLef58EnclosureRule, &Storage::findLef58EnclosureRuleById,
                     &Storage::lef58EnclosureRule, &Storage::lef58EnclosureRuleOwner, &Storage::destroyLef58EnclosureRule);
  checkRuleLifecycle(edge, &Storage::hasLef58EnclosureEdgeRule, &Storage::findLef58EnclosureEdgeRuleById,
                     &Storage::lef58EnclosureEdgeRule, &Storage::lef58EnclosureEdgeRuleOwner, &Storage::destroyLef58EnclosureEdgeRule);
  checkRuleLifecycle(eol, &Storage::hasLef58EolEnclosureRule, &Storage::findLef58EolEnclosureRuleById,
                     &Storage::lef58EolEnclosureRule, &Storage::lef58EolEnclosureRuleOwner, &Storage::destroyLef58EolEnclosureRule);
  checkRuleLifecycle(spacing, &Storage::hasLef58EolSpacingRule, &Storage::findLef58EolSpacingRuleById,
                     &Storage::lef58EolSpacingRule, &Storage::lef58EolSpacingRuleOwner, &Storage::destroyLef58EolSpacingRule);
  checkRuleLifecycle(table, &Storage::hasLef58SpacingTableRule, &Storage::findLef58SpacingTableRuleById,
                     &Storage::lef58SpacingTableRule, &Storage::lef58SpacingTableRuleOwner, &Storage::destroyLef58SpacingTableRule);
  checkRuleLifecycle(cut_class, &Storage::hasLef58CutClassRule, &Storage::findLef58CutClassRuleById,
                     &Storage::lef58CutClassRule, &Storage::lef58CutClassRuleOwner, &Storage::destroyLef58CutClassRule);
  checkRuleLifecycle(density, &Storage::hasCurrentDensityRule, &Storage::findCurrentDensityRuleById,
                     &Storage::currentDensityRule, &Storage::currentDensityRuleOwner, &Storage::destroyCurrentDensityRule);
  EXPECT_THROW((void) storage.lef58CutClassRule(cut_class), std::out_of_range);
  EXPECT_THROW((void) storage.lef58EnclosureRule(enclosure), std::out_of_range);
  EXPECT_THROW((void) storage.lef58EnclosureEdgeRule(edge), std::out_of_range);
  EXPECT_THROW((void) storage.lef58EolEnclosureRule(eol), std::out_of_range);
  EXPECT_EQ(storage.ruleCount(layer), 0u);
}

TEST_F(CutLayerStorageTest, MaintainsTypedSpacingRuleReferences)
{
  const auto first = storage.addSpacingRule(layer, TechCutSpacingRule{.spacing = 80});
  const auto second = storage.addSpacingRule(
      layer, TechCutSpacingRule{
                 .flags = TechCutSpacingRuleFlag::kHasAdjacentCuts, .spacing = 100, .adjacent_cut_count = 2, .adjacent_cut_within = 200});

  const auto rules = storage.spacingRules(layer);
  ASSERT_EQ(rules.size(), 2u);
  EXPECT_EQ(rules[0], first);
  EXPECT_EQ(rules[1], second);
  EXPECT_EQ(storage.spacingRuleOwner(first), layer);
  EXPECT_EQ(storage.spacingRuleOwner(second), layer);
  EXPECT_TRUE((storage.registry().all_of<TechRuleOwner, TechCutSpacingRule>(first.entity())));
  EXPECT_TRUE((storage.registry().all_of<TechRuleRefs<TechCutSpacingRuleId>>(layer.entity())));

  EXPECT_TRUE(storage.destroySpacingRule(first));
  const auto remaining = storage.spacingRules(layer);
  ASSERT_EQ(remaining.size(), 1u);
  EXPECT_EQ(remaining.front(), second);
}

TEST_F(CutLayerStorageTest, PreservesRepeatableEnclosuresAndOrthogonalTableOrder)
{
  const auto unqualified = storage.addEnclosureRule(
      layer, TechCutEnclosureRule{.flags = TechCutEnclosureRuleFlag::kHasMinLength,
                                  .side = CutLayerSide::kUnknown,
                                  .overhang1 = 10,
                                  .overhang2 = 20,
                                  .min_length = 70});
  const auto first_below = storage.addEnclosureRule(
      layer, TechCutEnclosureRule{.side = CutLayerSide::kBelow, .overhang1 = 30, .overhang2 = 40});
  const auto second_below = storage.addEnclosureRule(
      layer, TechCutEnclosureRule{.flags = TechCutEnclosureRuleFlag::kHasMinWidth,
                                  .side = CutLayerSide::kBelow,
                                  .overhang1 = 50,
                                  .overhang2 = 60,
                                  .min_width = 100});

  const auto enclosures = storage.enclosureRules(layer);
  ASSERT_EQ(enclosures.size(), 3u);
  EXPECT_EQ(enclosures[0], unqualified);
  EXPECT_EQ(enclosures[1], first_below);
  EXPECT_EQ(enclosures[2], second_below);
  EXPECT_EQ(storage.enclosureRule(layer, CutLayerSide::kBelow), first_below);

  TechCutOrthogonalSpacingTableRule table;
  table.items = {{.within = 300, .spacing = 200}, {.within = 100, .spacing = 150}};
  const auto table_id = storage.addOrthogonalSpacingTableRule(layer, std::move(table));
  const auto& stored = storage.orthogonalSpacingTableRule(table_id);
  ASSERT_EQ(stored.items.size(), 2u);
  EXPECT_EQ(stored.items[0].within, 300);
  EXPECT_EQ(stored.items[1].within, 100);
  EXPECT_EQ(storage.orthogonalSpacingTableRuleOwner(table_id), layer);
}

TEST_F(CutLayerStorageTest, ReplacesArraySpacingWithoutChangingRuleId)
{
  TechCutArraySpacingRule initial;
  initial.cut_spacing = 100;
  initial.items = {{.array_cut_count = 2, .spacing = 120}, {.array_cut_count = 4, .spacing = 150}};

  const auto id = storage.setArraySpacingRule(layer, std::move(initial));
  ASSERT_EQ(storage.arraySpacingRule(id).items.size(), 2u);
  EXPECT_EQ(storage.arraySpacingRule(id).items[1].spacing, 150);

  TechCutArraySpacingRule replacement;
  replacement.flags = TechCutArraySpacingRuleFlag::kLongArray;
  replacement.cut_spacing = 140;
  replacement.items = {{.array_cut_count = 8, .spacing = 210}};

  const auto replacement_id = storage.setArraySpacingRule(layer, std::move(replacement));
  EXPECT_EQ(replacement_id, id);
  EXPECT_EQ(storage.arraySpacingRule(id).cut_spacing, 140);
  ASSERT_EQ(storage.arraySpacingRule(id).items.size(), 1u);
  EXPECT_EQ(storage.arraySpacingRule(id).items.front().array_cut_count, 8u);
}

TEST_F(CutLayerStorageTest, StoresRuleNamesAndChildrenAsOwnedStrings)
{
  const auto cutclass = storage.addLef58CutClassRule(layer, TechCutLef58CutClassRule{.name = "CUT_A", .via_width = 80, .via_length = 120});

  TechCutLef58EolSpacingRule eol;
  eol.cutclass_name = "CUT_A";
  eol.cut_spacing1 = 90;
  eol.cut_spacing2 = 100;
  eol.to_classes = {{.cutclass_name = "CUT_B", .cut_spacing1 = 120, .cut_spacing2 = 130}};
  const auto eol_id = storage.setLef58EolSpacingRule(layer, std::move(eol));

  EXPECT_EQ(storage.lef58CutClassRule(cutclass).name, "CUT_A");
  ASSERT_EQ(storage.lef58EolSpacingRule(eol_id).to_classes.size(), 1u);
  EXPECT_EQ(storage.lef58EolSpacingRule(eol_id).to_classes.front().cutclass_name, "CUT_B");
  EXPECT_EQ(storage.lef58EolSpacingRule(eol_id).to_classes.front().cut_spacing2, 130);
}

TEST_F(CutLayerStorageTest, ReadsSpacingTableByClassAxes)
{
  TechCutLef58SpacingTableRule table;
  table.flags = TechCutLef58SpacingTableRuleFlag::kHasPrl;
  table.prl = 200;
  table.cutclass1_names = {"A", "B"};
  table.cutclass2_names = {"C", "D"};
  table.cells = {{.cut_spacing1 = 100, .has_cut_spacing1 = true},
                 {.cut_spacing1 = 110, .has_cut_spacing1 = true},
                 {.cut_spacing1 = 200, .has_cut_spacing1 = true},
                 {.cut_spacing1 = 210, .has_cut_spacing1 = true}};

  const auto id = storage.addLef58SpacingTableRule(layer, std::move(table));
  const auto& stored = storage.lef58SpacingTableRule(id);

  EXPECT_EQ(stored.cutclass1_names, (std::vector<std::string>{"A", "B"}));
  EXPECT_EQ(stored.cutclass2_names, (std::vector<std::string>{"C", "D"}));
  EXPECT_EQ(storage.lef58SpacingTableCell(id, 0, 0).cut_spacing1, 100);
  EXPECT_EQ(storage.lef58SpacingTableCell(id, 1, 0).cut_spacing1, 110);
  EXPECT_EQ(storage.lef58SpacingTableCell(id, 0, 1).cut_spacing1, 200);
  EXPECT_EQ(storage.lef58SpacingTableCell(id, 1, 1).cut_spacing1, 210);
}

TEST_F(CutLayerStorageTest, RejectsSpacingTableWithWrongShape)
{
  TechCutLef58SpacingTableRule table;
  table.cutclass1_names = {"A", "B"};
  table.cutclass2_names = {"C"};
  table.cells = {{.cut_spacing1 = 100, .has_cut_spacing1 = true}};

  EXPECT_THROW((void) storage.addLef58SpacingTableRule(layer, std::move(table)), std::invalid_argument);
  EXPECT_EQ(storage.ruleCount(layer), 0u);
}

TEST_F(CutLayerStorageTest, InterpolatesCurrentDensityTable)
{
  TechCutCurrentDensityRule density;
  density.signal = TechCutCurrentDensitySignal::kAc;
  density.type = TechCutCurrentDensityType::kPeak;
  density.frequencies = {10.0, 20.0};
  density.cut_areas = {100, 200};
  density.table_entries = {1.0, 2.0, 3.0, 4.0};

  const auto id = storage.addCurrentDensityRule(layer, std::move(density));

  EXPECT_DOUBLE_EQ(storage.currentDensityTableEntry(id, 1, 1), 4.0);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(id, 10.0, 100), 1.0);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(id, 15.0, 150), 2.5);
}

TEST_F(CutLayerStorageTest, ReturnsScalarCurrentDensity)
{
  TechCutCurrentDensityRule density;
  density.signal = TechCutCurrentDensitySignal::kDc;
  density.type = TechCutCurrentDensityType::kAverage;
  density.flags = TechCutCurrentDensityRuleFlag::kHasScalar;
  density.scalar = 0.36;

  const auto id = storage.addCurrentDensityRule(layer, std::move(density));

  EXPECT_DOUBLE_EQ(storage.currentDensityAt(id, 0.0, 0), 0.36);
}

TEST_F(CutLayerStorageTest, InterpolatesAdjacentIntegerCutAreasBeyondExactDoublePrecision)
{
  constexpr int64_t lower = int64_t{1} << 53;
  const auto rule = storage.addCurrentDensityRule(
      layer, {.signal = TechCutCurrentDensitySignal::kDc, .cut_areas = {lower, lower + 2}, .table_entries = {4, 8}});
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(rule, 0, lower), 4.0);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(rule, 0, lower + 1), 6.0);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(rule, 0, lower + 2), 8.0);
}

TEST_F(CutLayerStorageTest, RejectsInvalidCurrentDensityAxes)
{
  TechCutCurrentDensityRule density;
  density.frequencies = {10.0, 10.0};
  density.cut_areas = {100};
  density.table_entries = {1.0, 2.0};

  EXPECT_THROW((void) storage.addCurrentDensityRule(layer, std::move(density)), std::invalid_argument);
  EXPECT_EQ(storage.ruleCount(layer), 0u);
}

TEST_F(CutLayerStorageTest, RejectsUnorderedFrequencyBeforePublishingCurrentDensity)
{
  const auto unordered = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW((void) storage.addCurrentDensityRule(layer, {.frequencies = {10, unordered, 30}, .table_entries = {1, 2, 3}}),
               std::invalid_argument);
  EXPECT_TRUE(storage.currentDensityRules(layer).empty());
  EXPECT_EQ(storage.ruleCount(layer), 0u);
}

TEST_F(CutLayerStorageTest, RejectsInvalidEolToClassesWithoutReplacingExistingRule)
{
  const auto id = storage.setLef58EolSpacingRule(layer, {.cutclass_name = "A", .to_classes = {{"B", 1, 2}}});
  for (const auto& invalid : {TechCutLef58EolSpacingToClass{"", 0, 0}, {"B", -1, 0}, {"B", 0, -1}}) {
    EXPECT_THROW((void) storage.setLef58EolSpacingRule(layer, {.to_classes = {invalid}}), std::invalid_argument);
    ASSERT_EQ(storage.lef58EolSpacingRule(layer), id);
    ASSERT_EQ(storage.lef58EolSpacingRule(id).to_classes.size(), 1u);
    EXPECT_EQ(storage.lef58EolSpacingRule(id).to_classes.front().cut_spacing2, 2);
  }
}

TEST_F(CutLayerStorageTest, ValidatesSpacingTableQualifiersAndSignedPrlEntries)
{
  using namespace TechCutLef58SpacingTableRuleFlag;
  TechCutLef58SpacingTableRule table;
  table.cutclass1_names = {"A"};
  table.cutclass2_names = {"B"};
  table.cells = {{.cut_spacing1 = 4, .has_cut_spacing1 = true}};
  const auto reject = [&](uint32_t flags) {
    table.flags = flags;
    EXPECT_THROW((void) storage.addLef58SpacingTableRule(layer, table), std::invalid_argument);
    EXPECT_TRUE(storage.lef58SpacingTableRules(layer).empty());
  };
  reject(kMaxXY);
  reject(kHasSecondLayer);
  reject(kNoStack);
  reject(kPrlForAlignedCut);
  reject(kSameNet | kSameVia);
  reject(kSameNet | kSameMetal);
  reject(kSameMetal | kSameVia);
  table.default_spacing = -1;
  reject(kHasDefault);
  table.default_spacing = 0;
  table.second_layer_name = "V2";
  constexpr auto qualified = kHasSecondLayer | kNoStack | kPrlForAlignedCut | kHasPrl | kMaxXY | kHasDefault;
  reject(qualified);
  table.prl_for_aligned_cut = {{"", "B"}};
  reject(qualified);
  table.prl_for_aligned_cut = {{"A", ""}};
  reject(qualified);
  table.prl_for_aligned_cut = {{"A", "B"}};
  table.prl_entries = {{"", "B", -5}};
  reject(qualified);
  table.prl_entries = {{"A", "", -5}};
  reject(qualified);
  table.prl_entries = {{"A", "B", -5}};
  table.prl = -12;
  const auto id = storage.addLef58SpacingTableRule(layer, table);
  const auto& stored = storage.lef58SpacingTableRule(id);
  EXPECT_EQ(stored.flags, qualified);
  EXPECT_EQ(stored.prl, -12);
  ASSERT_EQ(stored.prl_entries.size(), 1u);
  EXPECT_EQ(stored.prl_entries.front().prl, -5);
}

TEST_F(CutLayerStorageTest, DistinguishesCutClassEdgesAndBoundsChecksIncompleteTables)
{
  TechCutLef58SpacingTableRule table;
  const auto reject = [&] {
    EXPECT_THROW((void) storage.addLef58SpacingTableRule(layer, table), std::invalid_argument);
    EXPECT_EQ(storage.ruleCount(layer), 0u);
  };
  table.cutclass1_names = {"A"};
  reject();
  table.cutclass1_names.clear();
  table.cutclass2_names = {"B"};
  reject();
  table.cutclass1_names = {"A", ""};
  table.cells = {{}, {}};
  reject();
  table.cutclass1_names = {"A", "A"};
  reject();
  table.cutclass1_edges = {CutClassEdge::kSide};
  reject();
  table.cutclass1_edges = {CutClassEdge::kSide, CutClassEdge::kSide};
  reject();
  table.cutclass1_edges.back() = CutClassEdge::kEnd;
  table.cells.back() = {.cut_spacing1 = -1, .has_cut_spacing1 = true};
  reject();
  table.cells.back() = {.cut_spacing2 = -1, .has_cut_spacing2 = true};
  reject();
  table.cells.back() = {.cut_spacing1 = 0, .cut_spacing2 = 7, .has_cut_spacing1 = true, .has_cut_spacing2 = true};
  const auto id = storage.addLef58SpacingTableRule(layer, table);
  EXPECT_EQ(storage.lef58SpacingTableCell(id, 1, 0).cut_spacing2, 7);
  EXPECT_THROW((void) storage.lef58SpacingTableCell(id, 2, 0), std::out_of_range);
  EXPECT_THROW((void) storage.lef58SpacingTableCell(id, 1, 1), std::out_of_range);
  storage.registry().get<TechCutLef58SpacingTableRule>(id.entity()).cells.pop_back();
  EXPECT_THROW((void) storage.lef58SpacingTableCell(id, 1, 0), std::out_of_range);
}

TEST_F(CutLayerStorageTest, ValidatesDensityAxesAndNormalizesPresenceFlags)
{
  using namespace TechCutCurrentDensityRuleFlag;
  const auto reject = [&](TechCutCurrentDensityRule rule) {
    EXPECT_THROW((void) storage.addCurrentDensityRule(layer, std::move(rule)), std::invalid_argument);
    EXPECT_EQ(storage.ruleCount(layer), 0u);
  };
  reject({});
  reject({.flags = kHasScalar, .frequencies = {1}});
  reject({.flags = kHasScalar, .cut_areas = {2}});
  reject({.flags = kHasScalar, .table_entries = {3}});
  reject({.cut_areas = {3, 2}, .table_entries = {1, 2}});
  reject({.frequencies = {1, 2}, .cut_areas = {3, 4}, .table_entries = {1, 2}});
  const auto scalar = storage.addCurrentDensityRule(
      layer, {.flags = kHasScalar | kHasTableEntries | kHasFrequencies | kHasCutAreas, .scalar = 1.25});
  EXPECT_EQ(storage.currentDensityRule(scalar).flags, kHasScalar);
  EXPECT_THROW((void) storage.currentDensityTableEntry(scalar, 0, 0), std::out_of_range);
  const auto ac = storage.addCurrentDensityRule(layer, {.flags = kHasCutAreas, .frequencies = {2, 4}, .table_entries = {1, 5}});
  EXPECT_EQ(storage.currentDensityRule(ac).flags, kHasFrequencies | kHasTableEntries);
  EXPECT_EQ(storage.currentDensityRule(ac).tableEntryCount(), 2u);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(ac, 3, 100), 3.0);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(ac, 4, 0), 5.0);
  EXPECT_THROW((void) storage.currentDensityAt(ac, 1, 0), std::out_of_range);
  EXPECT_THROW((void) storage.currentDensityAt(ac, 5, 0), std::out_of_range);
  EXPECT_THROW((void) storage.currentDensityTableEntry(ac, 2, 0), std::out_of_range);
  EXPECT_THROW((void) storage.currentDensityTableEntry(ac, 0, 1), std::out_of_range);
  const auto dc = storage.addCurrentDensityRule(
      layer, {.signal = TechCutCurrentDensitySignal::kDc, .flags = kHasFrequencies, .cut_areas = {10, 20}, .table_entries = {4, 8}});
  EXPECT_EQ(storage.currentDensityRule(dc).flags, kHasCutAreas | kHasTableEntries);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(dc, 0, 15), 6.0);
  EXPECT_THROW((void) storage.currentDensityAt(dc, 0, 9), std::out_of_range);
  EXPECT_THROW((void) storage.currentDensityAt(dc, 0, 21), std::out_of_range);
  const auto single = storage.addCurrentDensityRule(layer, {.frequencies = {1}, .cut_areas = {2}, .table_entries = {0.5}});
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(single, 1, 2), 0.5);
}

}  // namespace
}  // namespace eccdb
