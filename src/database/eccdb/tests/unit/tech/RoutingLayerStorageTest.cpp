// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "TechConstructionFailure.h"
#include "tech/cut_layer/storage/CutLayerStorage.h"
#include "tech/routing_layer/storage/RoutingLayerStorage.h"

namespace eccdb {
namespace {

static_assert(std::is_same_v<decltype(TechRoutingPrlSpacingTableRule::widths), std::vector<int32_t>>);
static_assert(std::is_same_v<decltype(TechRoutingPrlSpacingTableRule::cells), std::vector<int32_t>>);
static_assert(std::is_same_v<decltype(TechRoutingCurrentDensityRule::table_entries), std::vector<double>>);
static_assert(std::is_same_v<decltype(TechRoutingLef58AreaRule::trim_layer_name), std::string>);
static_assert(std::is_same_v<decltype(TechRoutingLef58MinimumCutClass::cutclass_name), std::string>);

class RoutingLayerStorageTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    TechLayerInfo base{.name = "M1", .mask_count = 2};

    TechRoutingLayer routing;
    routing.width = 80;
    routing.min_width = 40;

    layer = storage.createLayer(std::move(base), std::move(routing));
  }

  TechRegistry registry;
  TechRoutingLayerStorage storage{registry};
  TechRoutingLayerId layer;
};

TEST_F(RoutingLayerStorageTest, CreatesLayerAndRuleInSharedRegistry)
{
  const auto rule = storage.addSpacingRule(layer, TechRoutingSpacingRule{.min_spacing = 90});

  EXPECT_TRUE(storage.contains(layer));
  EXPECT_EQ(storage.layerInfo(layer).name, "M1");
  EXPECT_EQ(storage.layerInfo(layer).mask_count, 2u);
  EXPECT_EQ(storage.routingLayer(layer).width, 80);
  EXPECT_TRUE((storage.registry().all_of<TechLayerInfo, TechRoutingLayer>(layer.entity())));
  EXPECT_TRUE((storage.registry().all_of<TechRuleOwner, TechRoutingSpacingRule>(rule.entity())));
  EXPECT_TRUE((storage.registry().all_of<TechRuleRefs<TechRoutingSpacingRuleId>>(layer.entity())));
  EXPECT_EQ(storage.ruleOwner(rule), layer);
}

TEST_F(RoutingLayerStorageTest, StoresPolyRoutingSubtypeFlag)
{
  auto& routing = storage.routingLayer(layer);
  routing.flags |= TechRoutingLayerFlag::kPolyRouting;

  const auto& stored = std::as_const(storage).routingLayer(layer);
  EXPECT_NE(stored.flags & TechRoutingLayerFlag::kPolyRouting, 0u);
}

TEST(TechRegistryTest, GivesCutAndRoutingLayersOneEntitySpace)
{
  TechRegistry registry;
  TechCutLayerStorage cut_storage{registry};
  TechRoutingLayerStorage routing_storage{registry};

  TechLayerInfo cut_base{.name = "V1"};
  TechLayerInfo routing_base{.name = "M1"};

  const auto cut_layer = cut_storage.createLayer(std::move(cut_base), TechCutLayer{});
  const auto routing_layer = routing_storage.createLayer(std::move(routing_base), TechRoutingLayer{});

  EXPECT_NE(cut_layer.entity(), routing_layer.entity());
  EXPECT_TRUE((registry.registry().all_of<TechLayerInfo, TechCutLayer>(cut_layer.entity())));
  EXPECT_TRUE((registry.registry().all_of<TechLayerInfo, TechRoutingLayer>(routing_layer.entity())));
}

TEST_F(RoutingLayerStorageTest, StoresPrlMatrixInsideItsRuleComponent)
{
  TechRoutingPrlSpacingTableRule table;
  table.widths = {100, 200};
  table.parallel_run_lengths = {0, 100};
  table.cells = {10, 20, 30, 40};
  table.except_withins = {{.width_index = 1, .low = 20, .high = 40}};
  table.influences = {{.width = 100, .within = 200, .spacing = 50}};

  const auto id = storage.addPrlSpacingTableRule(layer, std::move(table));
  const auto& stored = storage.rule(id);

  EXPECT_EQ(stored.widths, (std::vector<int32_t>{100, 200}));
  EXPECT_EQ(stored.parallel_run_lengths, (std::vector<int32_t>{0, 100}));
  EXPECT_EQ(stored.cells, (std::vector<int32_t>{10, 20, 30, 40}));
  EXPECT_EQ(storage.prlSpacingTableCell(id, 1, 0), 30);
  EXPECT_EQ(storage.prlSpacingFor(id, 150, 120, 50), 10);
  EXPECT_EQ(storage.prlSpacingFor(id, 250, 220, 150), 40);
  EXPECT_EQ(storage.prlInfluenceSpacingFor(id, 150, 100), 50);
}

TEST_F(RoutingLayerStorageTest, PreservesNonIncreasingPrlWidthsAndSelectsInSourceOrder)
{
  TechRoutingPrlSpacingTableRule table;
  table.widths = {0, 1500, 4500, 1500};
  table.parallel_run_lengths = {0};
  table.cells = {500, 650, 1500, 450};

  const auto id = storage.addPrlSpacingTableRule(layer, std::move(table));

  const auto widths = storage.prlSpacingTableWidths(id);
  EXPECT_EQ(std::vector<int32_t>(widths.begin(), widths.end()), (std::vector<int32_t>{0, 1500, 4500, 1500}));
  EXPECT_NE(storage.rule(id).flags & TechRoutingPrlSpacingTableRuleFlag::kNonIncreasingWidths, 0u);
  EXPECT_EQ(storage.prlSpacingFor(id, 1500, 1500, 0), 500);
  EXPECT_EQ(storage.prlSpacingFor(id, 3000, 3000, 0), 650);
  EXPECT_EQ(storage.prlSpacingFor(id, 4500, 4500, 0), 650);
  EXPECT_EQ(storage.prlSpacingFor(id, 5000, 5000, 0), 450);
}

TEST_F(RoutingLayerStorageTest, ReadsTwoWidthAndCurrentDensityMatrices)
{
  TechRoutingTwoWidthsSpacingTableRule two_widths;
  two_widths.widths = {{.width = 100}, {.width = 200}};
  two_widths.cells = {10, 20, 30, 40};
  const auto two_widths_id = storage.addTwoWidthsSpacingTableRule(layer, std::move(two_widths));

  EXPECT_EQ(storage.twoWidthsSpacingTableCell(two_widths_id, 1, 0), 30);
  EXPECT_EQ(storage.twoWidthsSpacingFor(two_widths_id, 250, 150, 0), 30);

  TechRoutingCurrentDensityRule density;
  density.signal = TechRoutingCurrentDensitySignal::kAc;
  density.type = TechRoutingCurrentDensityType::kPeak;
  density.frequencies = {10.0, 20.0};
  density.widths = {100, 200};
  density.table_entries = {1.0, 2.0, 3.0, 4.0};
  const auto density_id = storage.addCurrentDensityRule(layer, std::move(density));

  EXPECT_DOUBLE_EQ(storage.currentDensityTableEntry(density_id, 1, 1), 4.0);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(density_id, 15.0, 150), 2.5);
}

TEST_F(RoutingLayerStorageTest, SupportsSameWidthTwoWidthAxesWithPrlBreakpoints)
{
  TechRoutingTwoWidthsSpacingTableRule table;
  table.widths = {{.width = 0}, {.width = 0, .has_prl = true, .prl = 0}, {.width = 100, .has_prl = true, .prl = 100}};
  table.cells = {10, 20, 30, 20, 30, 40, 30, 40, 50};

  const auto id = storage.addTwoWidthsSpacingTableRule(layer, std::move(table));

  EXPECT_EQ(storage.twoWidthsSpacingFor(id, 10, 10, 0), 10);
  EXPECT_EQ(storage.twoWidthsSpacingFor(id, 10, 10, 10), 30);
}

TEST_F(RoutingLayerStorageTest, StoresNestedRowsAndNamesWithTheRule)
{
  TechRoutingLef58AreaRule area;
  area.flags = TechRoutingLef58AreaRuleFlag::kHasTrimLayer;
  area.min_area = 1200;
  area.trim_layer_name = "M2";
  area.except_min_sizes = {{.min_width = 20, .min_length = 40}, {.min_width = 30, .min_length = 60}};
  const auto area_id = storage.addLef58AreaRule(layer, std::move(area));

  TechRoutingLef58MinimumCutRule minimum_cut;
  minimum_cut.cutclasses = {{.cutclass_name = "VIA12", .num_cuts = 2}, {.cutclass_name = "VIA23", .num_cuts = 3}};
  const auto minimum_cut_id = storage.addLef58MinimumCutRule(layer, std::move(minimum_cut));

  TechRoutingLef58SpacingEolRule eol;
  eol.flags = TechRoutingLef58SpacingEolRuleFlag::kHasWithCut | TechRoutingLef58SpacingEolRuleFlag::kHasWithCutClass;
  eol.with_cut_class_name = "VIA12";
  const auto eol_id = storage.addLef58SpacingEolRule(layer, std::move(eol));

  EXPECT_EQ(storage.rule(area_id).trim_layer_name, "M2");
  ASSERT_EQ(storage.lef58AreaExceptMinSizes(area_id).size(), 2u);
  EXPECT_EQ(storage.lef58AreaExceptMinSizes(area_id)[1].min_length, 60);
  ASSERT_EQ(storage.lef58MinimumCutClasses(minimum_cut_id).size(), 2u);
  EXPECT_EQ(storage.lef58MinimumCutClasses(minimum_cut_id)[1].cutclass_name, "VIA23");
  EXPECT_TRUE((storage.rule(minimum_cut_id).flags & TechRoutingLef58MinimumCutRuleFlag::kHasCutClasses) != 0u);
  EXPECT_EQ(storage.rule(eol_id).with_cut_class_name, "VIA12");
}

TEST_F(RoutingLayerStorageTest, RejectsInvalidDenseTableShapesBeforeCreatingRule)
{
  TechRoutingPrlSpacingTableRule table;
  table.widths = {100, 200};
  table.parallel_run_lengths = {0, 100};
  table.cells = {10, 20, 30};

  EXPECT_THROW((void) storage.addPrlSpacingTableRule(layer, std::move(table)), std::invalid_argument);
  EXPECT_EQ(storage.ruleCount(layer), 0u);
}

TEST_F(RoutingLayerStorageTest, RejectsNonIncreasingCurrentDensityAxes)
{
  TechRoutingCurrentDensityRule density;
  density.frequencies = {10.0, 10.0};
  density.widths = {100};
  density.table_entries = {1.0, 2.0};

  EXPECT_THROW((void) storage.addCurrentDensityRule(layer, std::move(density)), std::invalid_argument);
  EXPECT_EQ(storage.ruleCount(layer), 0u);
}

TEST_F(RoutingLayerStorageTest, RejectsUnorderedFrequencyBeforePublishingCurrentDensity)
{
  const auto unordered = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW((void) storage.addCurrentDensityRule(layer, {.frequencies = {10, unordered, 30}, .table_entries = {1, 2, 3}}),
               std::invalid_argument);
  EXPECT_TRUE(storage.currentDensityRules(layer).empty());
  EXPECT_EQ(storage.ruleCount(layer), 0u);
}

TEST_F(RoutingLayerStorageTest, ChecksLayerAndRuleTypesAndDetectsBrokenOwnership)
{
  EXPECT_THROW((void) storage.createLayer({}, {}), std::invalid_argument);
  EXPECT_THROW((void) storage.createLayer({.name = "M2", .mask_count = 0}, {}), std::invalid_argument);
  const auto& view = std::as_const(storage);
  EXPECT_EQ(&view.registry(), &registry.registry());
  EXPECT_EQ(view.findLayerById(layer.packed()), layer);
  EXPECT_EQ(view.layerInfo(layer).mask_count, 2u);
  EXPECT_TRUE(view.spacingRules(layer).empty());
  const auto id = storage.addSpacingRule(layer, {.min_spacing = 20});
  EXPECT_EQ(view.findRuleById<TechRoutingSpacingRule>(id.packed()), id);
  EXPECT_EQ(view.spacingRules(layer), std::vector{id});
  EXPECT_EQ(view.rule(id).min_spacing, 20);
  for (auto invalid : {TechRoutingLayerId{}, TechRoutingLayerId{id.entity()}}) {
    EXPECT_FALSE(view.contains(invalid));
    EXPECT_FALSE(view.findLayerById(invalid.packed()));
    EXPECT_THROW((void) storage.addSpacingRule(invalid, {}), std::out_of_range);
  }
  for (auto invalid : {TechRoutingSpacingRuleId{}, TechRoutingSpacingRuleId{layer.entity()}}) {
    EXPECT_FALSE(view.hasRule(invalid));
    EXPECT_FALSE(view.findRuleById<TechRoutingSpacingRule>(invalid.packed()));
    EXPECT_THROW((void) view.rule(invalid), std::out_of_range);
  }
  storage.registry().get<TechRuleOwner>(id.entity()).owner = entt::null;
  EXPECT_THROW((void) view.ruleOwner(id), std::out_of_range);
  EXPECT_THROW((void) view.spacingRules(layer), std::logic_error);
  storage.registry().destroy(id.entity());
  EXPECT_THROW((void) view.spacingRules(layer), std::logic_error);
}

TEST_F(RoutingLayerStorageTest, RollsBackIncompleteLayerAndRuleCreation)
{
  auto& entities = storage.registry();
  test::expectTechRollback<TechRoutingLayer>(entities, [&] { return storage.createLayer({.name = "M2"}, {}); });
  test::expectTechRollback<TechRuleOwner>(entities, [&] { return storage.addSpacingRule(layer, {}); });
  test::expectTechRollback<TechRoutingSpacingRule>(entities, [&] { return storage.addSpacingRule(layer, {}); });
  EXPECT_EQ(storage.ruleCount(layer), 0u);
  EXPECT_TRUE(storage.spacingRules(layer).empty());
  EXPECT_TRUE(storage.addSpacingRule(layer, {.min_spacing = 10}));
}

TEST_F(RoutingLayerStorageTest, FailedDensityReferencePublicationPreservesOtherRulesAndSupportsRetry)
{
  auto& entities = storage.registry();
  const auto spacing = storage.addSpacingRule(layer, {.min_spacing = 25});
  const auto live = entities.storage<TechEntity>().free_list();
  const TechRoutingCurrentDensityRule rule{.frequencies = {10, 30}, .table_entries = {1, 5}};
  {
    test::FailingTechObserver observer;
    entt::scoped_connection failure{
        entities.on_construct<TechRuleRefs<TechRoutingCurrentDensityRuleId>>().connect<&test::FailingTechObserver::fail>(observer)};
    EXPECT_THROW((void) storage.addCurrentDensityRule(layer, rule), test::TechConstructionFailure);
    EXPECT_EQ(observer.observed, layer.entity());
  }
  EXPECT_EQ(entities.storage<TechEntity>().free_list(), live);
  EXPECT_EQ(storage.spacingRules(layer), std::vector{spacing});
  EXPECT_TRUE(storage.currentDensityRules(layer).empty());
  EXPECT_EQ(storage.ruleCount(layer), 1u);
  const auto density = storage.addCurrentDensityRule(layer, rule);
  EXPECT_EQ(storage.currentDensityRules(layer), std::vector{density});
  EXPECT_EQ(storage.ruleOwner(density), layer);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(density, 15, 0), 2.0);
  EXPECT_EQ(storage.ruleCount(layer), 2u);
}

TEST_F(RoutingLayerStorageTest, RejectsForeignMistypedAndStaleReferencesWithoutReturningPartialDensityLists)
{
  const auto other = storage.createLayer({.name = "M2"}, {});
  const auto first = storage.addCurrentDensityRule(layer, {.table_entries = {1}});
  const auto second = storage.addCurrentDensityRule(layer, {.table_entries = {2}});
  const auto foreign = storage.addCurrentDensityRule(other, {.table_entries = {3}});
  const auto spacing = storage.addSpacingRule(layer, {.min_spacing = 14});
  auto& entities = storage.registry();
  const auto stale = storage.addCurrentDensityRule(other, {.table_entries = {4}});
  entities.destroy(stale.entity());
  auto& refs = entities.get<TechRuleRefs<TechRoutingCurrentDensityRuleId>>(layer.entity()).values;
  ASSERT_EQ(refs.size(), 2u);
  for (const auto invalid : {foreign, TechRoutingCurrentDensityRuleId{spacing.entity()}, stale}) {
    SCOPED_TRACE(invalid.packed());
    refs.back() = invalid;
    EXPECT_EQ(storage.hasRule(invalid), invalid == foreign);
    EXPECT_THROW((void) storage.currentDensityRules(layer), std::logic_error);
    EXPECT_EQ(storage.ruleOwner(first), layer);
    EXPECT_EQ(storage.ruleOwner(foreign), other);
  }
  refs.back() = second;
  EXPECT_EQ(storage.currentDensityRules(layer), (std::vector{first, second}));
  EXPECT_EQ(storage.spacingRules(layer), std::vector{spacing});
}

TEST_F(RoutingLayerStorageTest, SeparatesNativeAndLef58RulesAndExposesNestedRows)
{
  const auto eol = storage.addEndOfLineSpacingRule(layer, {.min_spacing = 11});
  const auto area = storage.addMinEncloseAreaRule(layer, {.width = 12});
  const auto step = storage.addMinStepRule(layer, {.min_step_length = 13});
  const auto cut = storage.addMinimumCutRule(layer, {.width = 14});
  const auto notch = storage.addSpacingNotchLengthRule(layer, {.notch_length = 15});
  const auto area58 = storage.addLef58AreaRule(layer, {.min_area = 100});
  const auto step58 = storage.addLef58MinStepRule(layer, {.min_step_length = 16});
  const auto cut58 = storage.addLef58MinimumCutRule(layer, {.flags = TechRoutingLef58MinimumCutRuleFlag::kHasCutClasses});
  const auto notch58 = storage.addLef58SpacingNotchLengthRule(layer, {.min_notch_length = 17});
  const auto eol58 = storage.addLef58SpacingEolRule(layer, {});
  const auto fill = storage.addLef58CornerFillSpacingRule(layer, {.spacing = 18});
  const auto corner = storage.addLef58CornerSpacingRule(layer, {.width_spacings = {{10, 20}, {20, 30}}});
  const auto jog = storage.addLef58SpacingTableJogToJogRule(layer, {.widths = {{.width = 10, .long_jog_spacing = 22}}});
  EXPECT_EQ(storage.ruleCount(layer), 13u);
  EXPECT_EQ(storage.endOfLineSpacingRules(layer), std::vector{eol});
  EXPECT_EQ(storage.minEncloseAreaRules(layer), std::vector{area});
  EXPECT_EQ(storage.minStepRules(layer), std::vector{step});
  EXPECT_EQ(storage.minimumCutRules(layer), std::vector{cut});
  EXPECT_EQ(storage.spacingNotchLengthRules(layer), std::vector{notch});
  EXPECT_EQ(storage.lef58AreaRules(layer), std::vector{area58});
  EXPECT_EQ(storage.lef58MinStepRules(layer), std::vector{step58});
  EXPECT_EQ(storage.lef58MinimumCutRules(layer), std::vector{cut58});
  EXPECT_EQ(storage.lef58SpacingNotchLengthRules(layer), std::vector{notch58});
  EXPECT_EQ(storage.lef58SpacingEolRules(layer), std::vector{eol58});
  EXPECT_EQ(storage.lef58CornerFillSpacingRules(layer), std::vector{fill});
  EXPECT_EQ(storage.lef58CornerSpacingRules(layer), std::vector{corner});
  EXPECT_EQ(storage.lef58SpacingTableJogToJogRules(layer), std::vector{jog});
  EXPECT_EQ(storage.rule(cut58).flags & TechRoutingLef58MinimumCutRuleFlag::kHasCutClasses, 0u);
  ASSERT_EQ(storage.lef58CornerSpacingWidths(corner).size(), 2u);
  EXPECT_EQ(storage.lef58CornerSpacingWidths(corner).back().spacing, 30);
  ASSERT_EQ(storage.lef58JogToJogWidths(jog).size(), 1u);
  EXPECT_EQ(storage.rule(jog).widthCount(), 1u);
  EXPECT_EQ(storage.lef58JogToJogWidths(jog).front().long_jog_spacing, 22);
}

TEST_F(RoutingLayerStorageTest, AcceptsOnlyStrictlyIncreasingLef58WidthTables)
{
  EXPECT_THROW((void) storage.addLef58WidthTableRule(layer, {}), std::invalid_argument);
  EXPECT_THROW((void) storage.addLef58WidthTableRule(layer, {.widths = {2, 2}}), std::invalid_argument);
  EXPECT_THROW((void) storage.addLef58WidthTableRule(layer, {.widths = {2, 1}}), std::invalid_argument);
  const auto id = storage.addLef58WidthTableRule(layer, {.widths = {1, 2}});
  EXPECT_EQ(storage.lef58WidthTableRules(layer), std::vector{id});
  EXPECT_EQ(storage.rule(id).widthCount(), 2u);
  const auto widths = storage.lef58WidthTableWidths(id);
  EXPECT_EQ(std::vector(widths.begin(), widths.end()), (std::vector{1, 2}));
}

TEST_F(RoutingLayerStorageTest, ValidatesPrlAxesExceptionsAndInfluenceRowsBeforeInsertion)
{
  const auto reject = [&](TechRoutingPrlSpacingTableRule rule) {
    EXPECT_THROW((void) storage.addPrlSpacingTableRule(layer, std::move(rule)), std::invalid_argument);
    EXPECT_EQ(storage.ruleCount(layer), 0u);
  };
  reject({});
  reject({.widths = {10}});
  reject({.widths = {10}, .parallel_run_lengths = {2, 2}, .cells = {1, 2}});
  reject({.widths = {10}, .parallel_run_lengths = {0}, .cells = {1}, .except_withins = {{1, 2, 3}}});
  reject({.widths = {10}, .parallel_run_lengths = {0}, .cells = {1}, .except_withins = {{0, 3, 2}}});
  reject({.widths = {10}, .parallel_run_lengths = {0}, .cells = {1}, .influences = {{4, 1, 2}, {4, 2, 3}}});
  EXPECT_THROW((void) storage.addInfluenceSpacingTableRule(layer, {}), std::invalid_argument);
  EXPECT_THROW((void) storage.addInfluenceSpacingTableRule(layer, {.entries = {{2, 1, 3}, {1, 2, 4}}}), std::invalid_argument);
  EXPECT_TRUE(storage.influenceSpacingTableRules(layer).empty());
}

TEST_F(RoutingLayerStorageTest, ComparesStrictInfluenceThresholdsAndTakesMaximumApplicableSpacing)
{
  const auto prl = storage.addPrlSpacingTableRule(layer, {.widths = {10}, .parallel_run_lengths = {0}, .cells = {1},
      .except_withins = {{0, 2, 2}}, .influences = {{10, 50, 5}, {20, 50, 9}, {30, 50, 6}}});
  const auto standalone = storage.addInfluenceSpacingTableRule(layer, {.entries = {{10, 50, 5}, {20, 50, 9}, {30, 50, 6}}});
  EXPECT_EQ(storage.prlSpacingTableRules(layer), std::vector{prl});
  EXPECT_EQ(storage.influenceSpacingTableRules(layer), std::vector{standalone});
  ASSERT_EQ(storage.prlSpacingTableExceptWithins(prl).size(), 1u);
  EXPECT_EQ(storage.prlSpacingTableExceptWithins(prl).front().high, 2);
  EXPECT_EQ(storage.rule(standalone).entryCount(), 3u);
  const auto check = [&](int32_t width, int32_t distance, std::optional<int32_t> expected) {
    EXPECT_EQ(storage.prlInfluenceSpacingFor(prl, width, distance), expected);
    EXPECT_EQ(storage.influenceSpacingFor(standalone, width, distance), expected);
  };
  check(10, 49, std::nullopt);
  check(31, 50, std::nullopt);
  check(20, 49, 5);
  check(21, 49, 9);
  check(31, 49, 9);
}

TEST_F(RoutingLayerStorageTest, BoundsChecksPrlMatrixAndDetectsMissingAxes)
{
  const auto id = storage.addPrlSpacingTableRule(layer, {.widths = {10, 20}, .parallel_run_lengths = {0, 5}, .cells = {1, 2, 3, 4}});
  EXPECT_EQ(storage.prlSpacingFor(id, 10, 10, 0), 1);
  EXPECT_EQ(storage.prlSpacingFor(id, 10, 20, 5), 1);
  EXPECT_EQ(storage.prlSpacingFor(id, 10, 21, 6), 4);
  EXPECT_THROW((void) storage.prlSpacingTableCell(id, 2, 0), std::out_of_range);
  EXPECT_THROW((void) storage.prlSpacingTableCell(id, 0, 2), std::out_of_range);
  auto& table = storage.rule(id);
  table.cells.pop_back();
  EXPECT_THROW((void) storage.prlSpacingTableCell(id, 1, 1), std::out_of_range);
  table.parallel_run_lengths.clear();
  EXPECT_THROW((void) storage.prlSpacingFor(id, 1, 1, 1), std::logic_error);
  table.widths.clear();
  EXPECT_THROW((void) storage.prlSpacingFor(id, 1, 1, 1), std::logic_error);
}

TEST_F(RoutingLayerStorageTest, RejectsDecreasingTwoWidthAxesRowsColumnsAndInvalidShape)
{
  const auto reject = [&](TechRoutingTwoWidthsSpacingTableRule rule) {
    EXPECT_THROW((void) storage.addTwoWidthsSpacingTableRule(layer, std::move(rule)), std::invalid_argument);
    EXPECT_TRUE(storage.twoWidthsSpacingTableRules(layer).empty());
  };
  reject({});
  reject({.widths = {{2}, {1}}, .cells = {1, 2, 3, 4}});
  reject({.widths = {{1, true, 3}, {2, true, 2}}, .cells = {1, 2, 3, 4}});
  reject({.widths = {{1}, {2}}, .cells = {1, 2, 3}});
  reject({.widths = {{1}, {2}}, .cells = {2, 1, 3, 4}});
  reject({.widths = {{1}, {2}}, .cells = {2, 3, 1, 4}});
  const auto id = storage.addTwoWidthsSpacingTableRule(layer, {.widths = {{1, true, 3}, {2}}, .cells = {1, 2, 3, 4}});
  EXPECT_EQ(storage.twoWidthsSpacingTableRules(layer), std::vector{id});
  EXPECT_EQ(storage.twoWidthsSpacingFor(id, 2, 3, -5), 2);
  EXPECT_EQ(storage.twoWidthsSpacingFor(id, 3, 2, 5), 3);
  EXPECT_THROW((void) storage.twoWidthsSpacingTableCell(id, 2, 0), std::out_of_range);
  EXPECT_THROW((void) storage.twoWidthsSpacingTableCell(id, 0, 2), std::out_of_range);
  storage.rule(id).cells.pop_back();
  EXPECT_THROW((void) storage.twoWidthsSpacingTableCell(id, 1, 1), std::out_of_range);
  storage.rule(id).widths.clear();
  EXPECT_THROW((void) storage.twoWidthsSpacingFor(id, 1, 2, 3), std::logic_error);
}

TEST_F(RoutingLayerStorageTest, SeparatesScalarDensityFromTableInputs)
{
  using namespace TechRoutingCurrentDensityRuleFlag;
  const auto reject = [&](TechRoutingCurrentDensityRule rule) {
    EXPECT_THROW((void) storage.addCurrentDensityRule(layer, std::move(rule)), std::invalid_argument);
    EXPECT_EQ(storage.ruleCount(layer), 0u);
  };
  reject({});
  reject({.flags = kHasScalar, .frequencies = {1}});
  reject({.flags = kHasScalar, .widths = {1}});
  reject({.flags = kHasScalar, .table_entries = {1}});
  reject({.widths = {5, 4}, .table_entries = {1, 2}});
  reject({.frequencies = {1, 2}, .widths = {2, 4}, .table_entries = {1, 2, 3}});
  const auto id = storage.addCurrentDensityRule(layer, {.flags = kHasScalar | kHasFrequencies | kHasWidths | kHasTableEntries,
                                                       .scalar = 0.75});
  EXPECT_EQ(storage.rule(id).flags, kHasScalar);
  EXPECT_EQ(storage.currentDensityRules(layer), std::vector{id});
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(id, 200, 500), 0.75);
  EXPECT_THROW((void) storage.currentDensityTableEntry(id, 0, 0), std::out_of_range);
}

TEST_F(RoutingLayerStorageTest, InterpolatesImplicitDensityAxesAndRejectsTruncatedTables)
{
  using namespace TechRoutingCurrentDensityRuleFlag;
  const auto ac = storage.addCurrentDensityRule(layer, {.flags = kHasWidths, .frequencies = {10, 20}, .table_entries = {1, 5}});
  EXPECT_EQ(storage.rule(ac).flags, kHasFrequencies | kHasTableEntries);
  EXPECT_EQ(storage.rule(ac).tableEntryCount(), 2u);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(ac, 10, 15), 1.0);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(ac, 15, 15), 3.0);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(ac, 20, 15), 5.0);
  EXPECT_THROW((void) storage.currentDensityAt(ac, 9, 15), std::out_of_range);
  EXPECT_THROW((void) storage.currentDensityAt(ac, 21, 15), std::out_of_range);
  EXPECT_THROW((void) storage.currentDensityTableEntry(ac, 2, 0), std::out_of_range);
  EXPECT_THROW((void) storage.currentDensityTableEntry(ac, 0, 1), std::out_of_range);
  storage.rule(ac).table_entries.pop_back();
  EXPECT_THROW((void) storage.currentDensityAt(ac, 10, 15), std::logic_error);
  const auto dc = storage.addCurrentDensityRule(layer, {.signal = TechRoutingCurrentDensitySignal::kDc, .flags = kHasFrequencies,
                                                       .widths = {10, 20}, .table_entries = {1, 5}});
  EXPECT_EQ(storage.rule(dc).flags, kHasWidths | kHasTableEntries);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(dc, 0, 15), 3.0);
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(dc, 0, 20), 5.0);
  EXPECT_THROW((void) storage.currentDensityAt(dc, 0, 9), std::out_of_range);
  EXPECT_THROW((void) storage.currentDensityAt(dc, 0, 21), std::out_of_range);
  storage.rule(dc).table_entries.pop_back();
  EXPECT_THROW((void) storage.currentDensityAt(dc, 0, 10), std::logic_error);
  const auto single = storage.addCurrentDensityRule(layer, {.frequencies = {1}, .widths = {2}, .table_entries = {4}});
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(single, 1, 2), 4.0);
  const auto flat = storage.addCurrentDensityRule(layer, {.table_entries = {3.5}});
  EXPECT_DOUBLE_EQ(storage.currentDensityAt(flat, 0, 0), 3.5);
}

}  // namespace
}  // namespace eccdb
