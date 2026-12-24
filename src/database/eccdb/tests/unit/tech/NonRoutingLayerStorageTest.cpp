// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "TechConstructionFailure.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

static_assert(std::is_same_v<decltype(TechLayerInfo::name), std::string>);
static_assert(std::is_same_v<decltype(TechImplantLayer::flags), uint32_t>);
static_assert(std::is_same_v<decltype(TechImplantLayer::min_width), int32_t>);
static_assert(std::is_same_v<decltype(TechImplantSpacingRule::flags), uint32_t>);
static_assert(std::is_same_v<decltype(TechImplantSpacingRule::other_layer), TechImplantLayerId>);
static_assert(std::is_same_v<decltype(TechTrimmedMetalRule::flags), uint32_t>);
static_assert(std::is_same_v<decltype(TechTrimmedMetalRule::mask), uint32_t>);

class NonRoutingLayerStorageTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    poly = database.createMastersliceLayer(TechLayerInfo{.name = "POLY"}, TechMastersliceLayer{.subtype = TechMastersliceType::kTrimMetal});
    n_implant = database.createImplantLayer(TechLayerInfo{.name = "NIMP"},
                                            TechImplantLayer{.flags = TechImplantLayerFlag::kHasMinWidth, .min_width = 40});
    m1 = database.createRoutingLayer(TechLayerInfo{.name = "M1", .mask_count = 2}, TechRoutingLayer{.width = 80});
    v1 = database.createCutLayer(TechLayerInfo{.name = "V1"}, TechCutLayer{});
    overlap = database.createOverlapLayer(TechLayerInfo{.name = "OVERLAP"});
  }

  TechStore database;
  TechMastersliceLayerId poly;
  TechImplantLayerId n_implant;
  TechRoutingLayerId m1;
  TechCutLayerId v1;
  TechOverlapLayerId overlap;
};

TEST_F(NonRoutingLayerStorageTest, SharesOneRegistryButExcludesOverlapFromProcessOrder)
{
  const auto& registry = database.techRegistry().registry();

  EXPECT_NE(poly.entity(), n_implant.entity());
  EXPECT_NE(n_implant.entity(), m1.entity());
  EXPECT_NE(m1.entity(), v1.entity());
  EXPECT_TRUE((registry.all_of<TechLayerInfo, TechMastersliceLayer>(poly.entity())));
  EXPECT_TRUE((registry.all_of<TechLayerInfo, TechImplantLayer>(n_implant.entity())));
  EXPECT_TRUE((registry.all_of<TechLayerInfo, TechRoutingLayer>(m1.entity())));
  EXPECT_TRUE((registry.all_of<TechLayerInfo, TechCutLayer>(v1.entity())));
  EXPECT_TRUE((registry.all_of<TechLayerInfo, TechOverlapLayer>(overlap.entity())));

  EXPECT_EQ(database.layerSequence().size(), 4u);
  EXPECT_TRUE(database.isBelow(TechLayerId{poly.entity()}, TechLayerId{m1.entity()}));
  EXPECT_EQ(database.routingLevel(m1), 1u);
  EXPECT_FALSE(database.layerPosition(TechLayerId{overlap.entity()}).has_value());
}

TEST_F(NonRoutingLayerStorageTest, StoresMastersliceSubtypeAndTrimmedMetalRule)
{
  auto& masterslice = database.mastersliceLayerStorage();
  masterslice.setTrimmedMetalRule(poly, TechTrimmedMetalRule{.flags = TechTrimmedMetalRuleFlag::kHasMask, .metal_layer = m1, .mask = 2});

  EXPECT_EQ(masterslice.mastersliceLayer(poly).subtype, TechMastersliceType::kTrimMetal);
  ASSERT_TRUE(masterslice.hasTrimmedMetalRule(poly));
  const auto& trim = masterslice.trimmedMetalRule(poly);
  EXPECT_EQ(trim.metal_layer, m1);
  EXPECT_NE((trim.flags & TechTrimmedMetalRuleFlag::kHasMask), 0u);
  EXPECT_EQ(trim.mask, 2u);

  const auto non_trim
      = database.createMastersliceLayer(TechLayerInfo{.name = "NWELL"}, TechMastersliceLayer{.subtype = TechMastersliceType::kNWell});
  EXPECT_THROW((void) masterslice.setTrimmedMetalRule(non_trim, TechTrimmedMetalRule{.metal_layer = m1}), std::invalid_argument);
}

TEST_F(NonRoutingLayerStorageTest, ValidatesTrimmedMetalMaskFlags)
{
  auto& masterslice = database.mastersliceLayerStorage();

  masterslice.setTrimmedMetalRule(poly, TechTrimmedMetalRule{.metal_layer = m1});
  const auto& absent_mask = masterslice.trimmedMetalRule(poly);
  EXPECT_EQ(absent_mask.flags, 0u);
  EXPECT_EQ(absent_mask.mask, 0u);

  EXPECT_THROW((void) masterslice.setTrimmedMetalRule(poly, TechTrimmedMetalRule{.metal_layer = m1, .mask = 1}), std::invalid_argument);
  EXPECT_THROW(
      (void) masterslice.setTrimmedMetalRule(poly, TechTrimmedMetalRule{.flags = TechTrimmedMetalRuleFlag::kHasMask, .metal_layer = m1}),
      std::invalid_argument);
  EXPECT_THROW((void) masterslice.setTrimmedMetalRule(
                   poly, TechTrimmedMetalRule{.flags = TechTrimmedMetalRuleFlag::kHasMask, .metal_layer = m1, .mask = 3}),
               std::invalid_argument);
  EXPECT_THROW((void) masterslice.setTrimmedMetalRule(poly, TechTrimmedMetalRule{.flags = 1u << 31, .metal_layer = m1}),
               std::invalid_argument);
}

TEST_F(NonRoutingLayerStorageTest, StoresImplantSpacingAsTypedValuesOnTheLayerEntity)
{
  const auto p_implant = database.createImplantLayer(TechLayerInfo{.name = "PIMP"},
                                                     TechImplantLayer{.flags = TechImplantLayerFlag::kHasMinWidth, .min_width = 50});
  auto& implants = database.implantLayerStorage();
  const auto& registry = database.techRegistry().registry();
  const auto entity_count = registry.storage<TechEntity>()->size();
  implants.addSpacingRule(
      n_implant, TechImplantSpacingRule{.flags = TechImplantSpacingRuleFlag::kHasOtherLayer, .min_spacing = 30, .other_layer = p_implant});

  ASSERT_EQ(implants.spacingRules(n_implant).size(), 1u);
  const auto& rule = implants.spacingRules(n_implant).front();
  EXPECT_EQ(rule.min_spacing, 30);
  EXPECT_NE((rule.flags & TechImplantSpacingRuleFlag::kHasOtherLayer), 0u);
  EXPECT_EQ(rule.other_layer, p_implant);
  EXPECT_EQ(registry.storage<TechEntity>()->size(), entity_count);
  EXPECT_TRUE(registry.all_of<TechImplantSpacingRules>(n_implant.entity()));
}

TEST_F(NonRoutingLayerStorageTest, ValidatesImplantFlagControlledPayloads)
{
  auto& implants = database.implantLayerStorage();
  const auto p_implant = database.createImplantLayer(TechLayerInfo{.name = "PIMP"},
                                                     TechImplantLayer{.flags = TechImplantLayerFlag::kHasMinWidth, .min_width = 50});
  const auto absent_width = database.createImplantLayer(TechLayerInfo{.name = "AIMP"}, TechImplantLayer{});

  EXPECT_EQ(implants.implantLayer(absent_width).flags, 0u);
  EXPECT_EQ(implants.implantLayer(absent_width).min_width, 0);
  EXPECT_THROW((void) database.createImplantLayer(TechLayerInfo{.name = "BADWIDTH"}, TechImplantLayer{.min_width = 1}),
               std::invalid_argument);
  EXPECT_THROW(
      (void) database.createImplantLayer(TechLayerInfo{.name = "ZEROWIDTH"}, TechImplantLayer{.flags = TechImplantLayerFlag::kHasMinWidth}),
      std::invalid_argument);
  EXPECT_THROW((void) database.createImplantLayer(TechLayerInfo{.name = "UNKNOWNWIDTH"}, TechImplantLayer{.flags = 1u << 31}),
               std::invalid_argument);

  implants.addSpacingRule(n_implant, TechImplantSpacingRule{.min_spacing = 30});
  ASSERT_EQ(implants.spacingRules(n_implant).size(), 1u);
  EXPECT_EQ(implants.spacingRules(n_implant).front().flags, 0u);
  EXPECT_FALSE(static_cast<bool>(implants.spacingRules(n_implant).front().other_layer));
  EXPECT_THROW(implants.addSpacingRule(n_implant, TechImplantSpacingRule{.min_spacing = 30, .other_layer = p_implant}),
               std::invalid_argument);
  EXPECT_THROW(
      implants.addSpacingRule(n_implant, TechImplantSpacingRule{.flags = TechImplantSpacingRuleFlag::kHasOtherLayer, .min_spacing = 30}),
      std::invalid_argument);
  EXPECT_THROW(implants.addSpacingRule(n_implant, TechImplantSpacingRule{.flags = TechImplantSpacingRuleFlag::kHasOtherLayer,
                                                                         .min_spacing = 30,
                                                                         .other_layer = n_implant}),
               std::invalid_argument);
  EXPECT_THROW(implants.addSpacingRule(n_implant, TechImplantSpacingRule{.flags = TechImplantSpacingRuleFlag::kHasOtherLayer,
                                                                         .min_spacing = 30,
                                                                         .other_layer = TechImplantLayerId{m1.entity()}}),
               std::invalid_argument);
  EXPECT_THROW(implants.addSpacingRule(n_implant, TechImplantSpacingRule{.flags = 1u << 31, .min_spacing = 30}), std::invalid_argument);
}

TEST_F(NonRoutingLayerStorageTest, AllowsFixedViaBetweenMastersliceAndRouting)
{
  const auto via = database.viaMasterStorage().createFixedViaMaster(
      TechViaMaster{.name = "CONT"}, TechViaMasterShapeInput{.bottom_layer = poly,
                                                             .bottom_geometry = {.rects = {{.ll_x = 0, .ll_y = 0, .ur_x = 20, .ur_y = 20}}},
                                                             .cut_layer = v1,
                                                             .cut_geometry = {.rects = {{.ll_x = 5, .ll_y = 5, .ur_x = 15, .ur_y = 15}}},
                                                             .top_layer = m1,
                                                             .top_geometry = {.rects = {{.ll_x = 0, .ll_y = 0, .ur_x = 20, .ur_y = 20}}}});

  const auto& geometry = database.viaMasterStorage().geometry(via);
  EXPECT_EQ(geometry.bottom_layer.kind, TechConductorLayerKind::kMasterslice);
  EXPECT_EQ(geometry.bottom_layer.layer(), TechLayerId{poly.entity()});
  EXPECT_EQ(geometry.top_layer.kind, TechConductorLayerKind::kRouting);
  EXPECT_EQ(geometry.top_layer.layer(), TechLayerId{m1.entity()});
}

TEST_F(NonRoutingLayerStorageTest, ValidatesSharedLayerNamespaceOrderAndProperties)
{
  const auto& view = std::as_const(database);
  const auto root = database.techRootId();
  const TechLayerId metal{m1.entity()};
  const TechLayerId cut{v1.entity()};
  const TechLayerId abstract{overlap.entity()};
  EXPECT_TRUE(view.contains(root));
  EXPECT_FALSE(view.contains(TechRootId{}));
  EXPECT_FALSE(view.contains(TechRootId{metal.entity()}));
  EXPECT_FALSE(view.contains(TechLayerId{root.entity()}));
  EXPECT_FALSE(view.layerPosition({}));
  EXPECT_FALSE(view.routingLevel({}));
  EXPECT_FALSE(view.routingLevel(TechRoutingLayerId{v1.entity()}));
  EXPECT_TRUE(view.isBelow(metal, cut));
  EXPECT_FALSE(view.isBelow({}, cut));
  EXPECT_FALSE(view.isBelow(metal, {}));
  EXPECT_FALSE(view.isBelow(cut, metal));
  EXPECT_FALSE(view.isBelow(metal, abstract));
  EXPECT_FALSE(view.isBelow(abstract, metal));
  EXPECT_THROW((void) database.createRoutingLayer({}), std::invalid_argument);
  EXPECT_THROW((void) database.createImplantLayer({.name = "BAD", .mask_count = 0}), std::invalid_argument);
  EXPECT_THROW((void) database.createCutLayer({.name = "M1"}), std::invalid_argument);
  EXPECT_THROW((void) database.createOverlapLayer({.name = "POLY"}), std::invalid_argument);
  EXPECT_EQ(view.layerSequence().size(), 4u);
  const auto detached = database.routingLayerStorage().createLayer({.name = "DETACHED"}, {});
  EXPECT_FALSE(view.routingLevel(detached));
  EXPECT_EQ(view.findLayer("M1"), metal);
  EXPECT_EQ(&database.layerInfo(metal), &view.layerInfo(metal));
  EXPECT_EQ(&view.routingLayerStorage().layerInfo(m1), &view.layerInfo(metal));
  EXPECT_EQ(&view.cutLayerStorage().layerInfo(v1), &view.layerInfo(cut));
  EXPECT_THROW((void) database.layerInfo({}), std::out_of_range);
  EXPECT_THROW(database.appendLayerProperty(metal, {"", "value"}), std::invalid_argument);
  EXPECT_TRUE(view.layerProperties(metal).empty());
  EXPECT_FALSE(view.techRegistry().registry().all_of<TechLayerProperties>(metal.entity()));
  database.appendLayerProperty(metal, {"P", "first"});
  database.layerProperties(metal).push_back({"P", "second"});
  ASSERT_EQ(view.layerProperties(metal).size(), 2u);
  EXPECT_EQ(view.layerProperties(metal).back().value, "second");
}

TEST_F(NonRoutingLayerStorageTest, RejectsMissingMetadataAndWrongKindAcrossNonRoutingFacades)
{
  const auto check = [&](auto& layers, auto id, const char* name) {
    using Id = decltype(id);
    const auto& view = std::as_const(layers);
    EXPECT_THROW((void) layers.createLayer({}), std::invalid_argument);
    EXPECT_THROW((void) layers.createLayer({.name = "BAD", .mask_count = 0}), std::invalid_argument);
    EXPECT_EQ(view.findLayerById(id.packed()), id);
    EXPECT_EQ(view.layerInfo(id).name, name);
    EXPECT_EQ(&view.layerInfo(id), &layers.layerInfo(id));
    for (auto invalid : {Id{}, Id{m1.entity()}}) {
      EXPECT_FALSE(view.contains(invalid));
      EXPECT_FALSE(view.findLayerById(invalid.packed()));
      EXPECT_THROW((void) layers.layerInfo(invalid), std::out_of_range);
    }
  };
  check(database.implantLayerStorage(), n_implant, "NIMP");
  check(database.mastersliceLayerStorage(), poly, "POLY");
  check(database.overlapLayerStorage(), overlap, "OVERLAP");
  const auto& view = std::as_const(database);
  EXPECT_EQ(view.implantLayerStorage().implantLayer(n_implant).min_width, 40);
  EXPECT_EQ(view.mastersliceLayerStorage().mastersliceLayer(poly).subtype, TechMastersliceType::kTrimMetal);
  EXPECT_EQ(view.overlapLayerStorage().layerInfo(overlap).name, "OVERLAP");
  EXPECT_THROW(database.implantLayerStorage().addSpacingRule(n_implant, {.min_spacing = 0}), std::invalid_argument);
  EXPECT_TRUE(view.implantLayerStorage().spacingRules(n_implant).empty());
}

TEST_F(NonRoutingLayerStorageTest, RejectsInvalidTrimTargetsAndClearsTrimIndependentlyOfLayer)
{
  auto& layers = database.mastersliceLayerStorage();
  EXPECT_FALSE(layers.hasTrimmedMetalRule({}));
  EXPECT_FALSE(layers.hasTrimmedMetalRule(poly));
  EXPECT_THROW(layers.setTrimmedMetalRule(poly, {}), std::invalid_argument);
  EXPECT_THROW(layers.setTrimmedMetalRule(poly, {.metal_layer = TechRoutingLayerId{v1.entity()}}), std::invalid_argument);
  layers.setTrimmedMetalRule(poly, {.metal_layer = m1});
  EXPECT_TRUE(layers.hasTrimmedMetalRule(poly));
  layers.clearTrimmedMetalRule(poly);
  EXPECT_FALSE(layers.hasTrimmedMetalRule(poly));
  EXPECT_THROW((void) layers.trimmedMetalRule(poly), std::out_of_range);
  EXPECT_TRUE(layers.contains(poly));
}

TEST_F(NonRoutingLayerStorageTest, RollsBackEntitiesWhenComponentConstructionFails)
{
  auto& registry = database.techRegistry().registry();
  const auto before = database.layerSequence();
  test::expectTechRollback<TechImplantSpacingRules>(registry, [&] { return database.createImplantLayer({.name = "NEW"}); });
  test::expectTechRollback<TechMastersliceLayer>(registry, [&] { return database.createMastersliceLayer({.name = "NEW"}); });
  test::expectTechRollback<TechOverlapLayer>(registry, [&] { return database.createOverlapLayer({.name = "NEW"}); });
  EXPECT_EQ(database.layerSequence(), before);
  EXPECT_FALSE(database.findLayer("NEW"));
}

TEST_F(NonRoutingLayerStorageTest, RejectsDuplicateSequenceEntriesAndReleasesNewLayers)
{
  auto& registry = database.techRegistry().registry();
  auto& sequence = registry.get<TechLayerSequence>(database.techRootId().entity()).layers;
  const auto original = sequence;
  const auto duplicate = [&](TechRegistry::registry_type&, TechEntity entity) { sequence.emplace_back(entity); };
  entt::scoped_connection connection{registry.on_construct<TechLayerInfo>().connect<&decltype(duplicate)::operator()>(duplicate)};
  const auto check = [&](auto create) {
    EXPECT_THROW((void) create(), std::invalid_argument);
    ASSERT_EQ(sequence.size(), original.size() + 1);
    EXPECT_FALSE(registry.valid(sequence.back().entity()));
    EXPECT_FALSE(database.findLayer("DUPLICATE"));
    sequence.pop_back();
    EXPECT_EQ(database.layerSequence(), original);
  };
  check([&] { return database.createRoutingLayer({.name = "DUPLICATE"}); });
  check([&] { return database.createCutLayer({.name = "DUPLICATE"}); });
  check([&] { return database.createImplantLayer({.name = "DUPLICATE"}); });
  check([&] { return database.createMastersliceLayer({.name = "DUPLICATE"}); });
}

TEST_F(NonRoutingLayerStorageTest, DistinguishesAbsentAndExplicitlyDisabledGlobalStatements)
{
  auto& globals = database.globalStorage();
  const auto& view = std::as_const(database).globalStorage();
  EXPECT_EQ(view.rootId(), database.techRootId());
  EXPECT_EQ(&globals.registry(), &view.registry());
  EXPECT_TRUE(view.containsRoot());
  EXPECT_FALSE(view.hasUnits());
  EXPECT_FALSE(view.hasManufacturingGrid());
  EXPECT_FALSE(view.hasMaxViaStack());
  EXPECT_FALSE(view.hasUseMinSpacingObs());
  EXPECT_FALSE(view.hasUseMinSpacingPin());
  EXPECT_THROW((void) view.getUnits(), std::out_of_range);
  EXPECT_THROW((void) view.getManufacturingGrid(), std::out_of_range);
  EXPECT_THROW((void) view.getMaxViaStack(), std::out_of_range);
  EXPECT_THROW((void) view.getUseMinSpacingObs(), std::out_of_range);
  EXPECT_THROW((void) view.getUseMinSpacingPin(), std::out_of_range);
  globals.setUseMinSpacingObs(true);
  globals.setUseMinSpacingPin(false);
  EXPECT_TRUE(view.getUseMinSpacingObs());
  EXPECT_FALSE(view.getUseMinSpacingPin());
  globals.setUseMinSpacingObs(false);
  globals.setUseMinSpacingPin(true);
  EXPECT_FALSE(view.getUseMinSpacingObs());
  EXPECT_TRUE(view.getUseMinSpacingPin());
  globals.removeUseMinSpacingPin();
  globals.removeUseMinSpacingObs();
  EXPECT_FALSE(view.hasUseMinSpacingObs());
  EXPECT_FALSE(view.hasUseMinSpacingPin());
}

TEST_F(NonRoutingLayerStorageTest, PreservesExistingUnitsAndGridOnInvalidReplacement)
{
  using namespace TechGlobalUnitsFlag;
  auto& globals = database.globalStorage();
  globals.setUnits({.flags = kHasDatabaseUnitsPerMicron, .database_units_per_micron = 2000});
  globals.setManufacturingGrid(5);
  EXPECT_THROW(globals.setUnits({.flags = 1u << 31}), std::invalid_argument);
  EXPECT_THROW(globals.setUnits({.flags = kHasVolts, .volts = -1}), std::invalid_argument);
  EXPECT_THROW(globals.setUnits({.flags = kHasNanoseconds, .nanoseconds = 0}), std::invalid_argument);
  EXPECT_THROW(globals.setUnits({.megahertz = 1}), std::invalid_argument);
  EXPECT_THROW(globals.setManufacturingGrid(0), std::invalid_argument);
  ASSERT_TRUE(globals.hasUnits());
  ASSERT_TRUE(globals.hasManufacturingGrid());
  EXPECT_EQ(globals.getUnits().database_units_per_micron, 2000);
  EXPECT_EQ(globals.getManufacturingGrid().value, 5);
  globals.removeUnits();
  globals.removeManufacturingGrid();
  EXPECT_EQ(globals.tryGetUnits(), nullptr);
  EXPECT_EQ(globals.tryGetManufacturingGrid(), nullptr);
}

TEST_F(NonRoutingLayerStorageTest, ValidatesViaStackRangePresenceLayerKindsAndSequenceOrder)
{
  using namespace TechMaxViaStackFlag;
  auto& globals = database.globalStorage();
  const auto top = database.createRoutingLayer({.name = "M2"});
  const auto stale = globals.registry().create();
  globals.registry().destroy(stale);
  globals.setMaxViaStack({.flags = kNoSingle, .max_stack_count = 3});
  const auto reject = [&](TechMaxViaStack rule) {
    EXPECT_THROW(globals.setMaxViaStack(rule), std::invalid_argument);
    ASSERT_TRUE(globals.hasMaxViaStack());
    EXPECT_EQ(globals.getMaxViaStack().max_stack_count, 3u);
  };
  reject({});
  reject({.flags = 1u << 31, .max_stack_count = 1});
  reject({.max_stack_count = 1, .bottom_layer = m1});
  reject({.max_stack_count = 1, .top_layer = top});
  for (auto invalid : {TechRoutingLayerId{}, TechRoutingLayerId{stale}, TechRoutingLayerId{v1.entity()}}) {
    reject({.flags = kHasRange, .max_stack_count = 1, .bottom_layer = invalid, .top_layer = top});
    reject({.flags = kHasRange, .max_stack_count = 1, .bottom_layer = m1, .top_layer = invalid});
  }
  reject({.flags = kHasRange, .max_stack_count = 1, .bottom_layer = top, .top_layer = m1});
  reject({.flags = kHasRange, .max_stack_count = 1, .bottom_layer = m1, .top_layer = m1});
  globals.setMaxViaStack({.flags = kHasRange, .max_stack_count = 2, .bottom_layer = m1, .top_layer = top});
  EXPECT_EQ(globals.getMaxViaStack().top_layer, top);
  globals.removeMaxViaStack();
  EXPECT_FALSE(globals.hasMaxViaStack());
}

TEST_F(NonRoutingLayerStorageTest, RejectsDetachedGlobalWritesAndRootsWithoutLayerSequence)
{
  const auto top = database.createRoutingLayer({.name = "M2"});
  const TechMaxViaStack range{.flags = TechMaxViaStackFlag::kHasRange, .max_stack_count = 2, .bottom_layer = m1, .top_layer = top};
  for (auto invalid : {TechRootId{}, TechRootId{m1.entity()}}) {
    TechGlobalStorage detached{database.techRegistry(), invalid};
    EXPECT_FALSE(detached.containsRoot());
    EXPECT_FALSE(detached.hasUnits());
    EXPECT_FALSE(detached.hasManufacturingGrid());
    EXPECT_FALSE(detached.hasMaxViaStack());
    EXPECT_FALSE(detached.hasUseMinSpacingObs());
    EXPECT_FALSE(detached.hasUseMinSpacingPin());
    detached.removeUnits();
    detached.removeManufacturingGrid();
    detached.removeMaxViaStack();
    detached.removeUseMinSpacingObs();
    detached.removeUseMinSpacingPin();
    EXPECT_THROW(detached.setUseMinSpacingObs(true), std::logic_error);
    EXPECT_THROW(detached.setMaxViaStack(range), std::logic_error);
  }
  database.techRegistry().registry().remove<TechLayerSequence>(database.techRootId().entity());
  EXPECT_THROW(database.globalStorage().setMaxViaStack(range), std::logic_error);
  EXPECT_FALSE(database.globalStorage().hasMaxViaStack());
}

}  // namespace
}  // namespace eccdb
