#include <gtest/gtest.h>

#include <stdexcept>
#include <utility>
#include <vector>

#include "TechConstructionFailure.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

class ViaStorageTest : public testing::Test
{
 protected:
  TechStore database;
  TechViaMasterStorage& masters = database.viaMasterStorage();
  ViaRuleStorage& rules = database.viaRuleStorage();
  ViaRuleGenerateStorage& generators = database.viaRuleGenerateStorage();
  TechNonDefaultRuleStorage& defaults = database.nonDefaultRuleStorage();
  const TechMastersliceLayerId poly = database.createMastersliceLayer({.name = "POLY"});
  const TechRoutingLayerId bottom = database.createRoutingLayer({.name = "M1"});
  const TechCutLayerId cut = database.createCutLayer({.name = "V1"});
  const TechRoutingLayerId top = database.createRoutingLayer({.name = "M2"});
  const TechCutLayerId other_cut = database.createCutLayer({.name = "V2"});
  const TechRoutingLayerId other_metal = database.createRoutingLayer({.name = "M3"});
  const TechViaRuleLowerLayer lower{.layer = bottom, .direction = RoutingDirection::kHorizontal};
  const TechViaRuleUpperLayer upper{.layer = top, .direction = RoutingDirection::kVertical};
  const TechViaMasterShapeInput shapes{.bottom_layer = bottom,
                                       .bottom_geometry = {.rects = {{-5, -3, 5, 3}}},
                                       .cut_layer = cut,
                                       .cut_geometry = {.rects = {{-2, -2, 2, 2}}},
                                       .top_layer = top,
                                       .top_geometry = {.rects = {{-3, -5, 3, 5}}}};

  TechViaRuleGenerateId createGenerator()
  {
    return generators.createViaRuleGenerate({.name = "GEN"}, {.layer = bottom}, {.layer = cut}, {.layer = top});
  }

  TechEntity staleEntity()
  {
    auto& registry = database.techRegistry().registry();
    const auto entity = registry.create();
    registry.destroy(entity);
    return entity;
  }
};

TEST_F(ViaStorageTest, OrdinaryRulePreservesCandidateOrderAndFiltersByEitherMetal)
{
  const auto first = masters.createFixedViaMaster({.name = "VIA1"}, shapes);
  const auto second = masters.createFixedViaMaster({.name = "VIA2"}, shapes);
  const auto id = rules.createViaRule({.name = "VR"}, lower, upper, {first, second}, {{"TYPE", "dense"}});
  const auto& view = std::as_const(database).viaRuleStorage();
  EXPECT_EQ(&view.registry(), &rules.registry());
  EXPECT_TRUE(view.contains(id));
  EXPECT_EQ(view.findViaRuleById(id.packed()), id);
  EXPECT_EQ(view.findViaRule("VR"), id);
  EXPECT_FALSE(view.findViaRule("unknown"));
  EXPECT_EQ(view.viaRules(), std::vector{id});
  EXPECT_EQ(view.viaRulesForLayer(bottom), std::vector{id});
  EXPECT_EQ(view.viaRulesForLayer(top), std::vector{id});
  EXPECT_TRUE(view.viaRulesForLayer(other_metal).empty());
  ASSERT_EQ(view.candidates(id).size(), 2u);
  EXPECT_EQ(view.candidates(id)[0], first);
  EXPECT_EQ(view.candidates(id)[1], second);
  ASSERT_EQ(view.properties(id).size(), 1u);
  EXPECT_EQ(view.properties(id).front().value, "dense");
  EXPECT_EQ(&rules.viaRule(id), &view.viaRule(id));
  EXPECT_EQ(&rules.lowerLayer(id), &view.lowerLayer(id));
  EXPECT_EQ(&rules.upperLayer(id), &view.upperLayer(id));
  EXPECT_EQ(view.lowerLayer(id).layer, bottom);
  EXPECT_EQ(view.upperLayer(id).direction, RoutingDirection::kVertical);
  EXPECT_THROW((void) rules.createViaRule({.name = "VR"}, lower, upper, {first}), std::invalid_argument);
  for (auto invalid : {TechViaRuleId{}, TechViaRuleId{first.entity()}}) {
    EXPECT_FALSE(view.contains(invalid));
    EXPECT_FALSE(view.findViaRuleById(invalid.packed()));
    EXPECT_THROW((void) view.candidates(invalid), std::out_of_range);
  }
}

TEST_F(ViaStorageTest, OrdinaryRuleRejectsMissingOutOfOrderOrUnsequencedRoutingLayers)
{
  const auto via = masters.createFixedViaMaster({.name = "VIA1"}, shapes);
  const auto reject = [&](TechViaRuleLowerLayer low, TechViaRuleUpperLayer high) {
    EXPECT_THROW((void) rules.createViaRule({.name = "VR"}, low, high, {via}), std::invalid_argument);
    EXPECT_TRUE(rules.viaRules().empty());
  };
  for (auto invalid : {TechRoutingLayerId{}, TechRoutingLayerId{cut.entity()}}) {
    reject({.layer = invalid, .direction = lower.direction}, upper);
    reject(lower, {.layer = invalid, .direction = upper.direction});
  }
  reject({.layer = bottom}, upper);
  reject(lower, {.layer = top});
  reject({.layer = top, .direction = lower.direction}, upper);
  reject({.layer = top, .direction = lower.direction}, {.layer = bottom, .direction = upper.direction});
  const auto outside = database.routingLayerStorage().createLayer({.name = "OUTSIDE"}, {});
  reject({.layer = outside, .direction = lower.direction}, upper);
  reject(lower, {.layer = outside, .direction = upper.direction});
  auto narrow = lower;
  auto wide = upper;
  narrow.flags = wide.flags = TechViaRuleLayerFlag::kHasWidth;
  narrow.min_width = wide.min_width = 4;
  reject(narrow, upper);
  reject(lower, wide);
  narrow.max_width = wide.max_width = 4;
  rules.rebindRoot({});
  EXPECT_THROW((void) rules.createViaRule({.name = "VR"}, narrow, wide, {via}), std::logic_error);
  rules.rebindRoot(TechRootId{bottom.entity()});
  EXPECT_THROW((void) rules.createViaRule({.name = "VR"}, narrow, wide, {via}), std::logic_error);
  rules.rebindRoot(database.techRootId());
  const auto id = rules.createViaRule({.name = "VR"}, narrow, wide, {via});
  EXPECT_EQ(rules.lowerLayer(id).max_width, 4);
  EXPECT_EQ(rules.upperLayer(id).min_width, 4);
}

TEST_F(ViaStorageTest, OrdinaryRuleRequiresNamedPropertiesAndOnlyFixedCandidates)
{
  const auto via = masters.createFixedViaMaster({.name = "VIA1"}, shapes);
  const auto generated = masters.createGeneratedViaMaster({.name = "VIA2"}, {}, shapes);
  EXPECT_THROW((void) rules.createViaRule({}, lower, upper, {via}), std::invalid_argument);
  EXPECT_THROW((void) rules.createViaRule({.name = "VR"}, lower, upper, {}), std::invalid_argument);
  for (auto invalid : {TechViaMasterId{}, TechViaMasterId{bottom.entity()}, generated}) {
    EXPECT_THROW((void) rules.createViaRule({.name = "VR"}, lower, upper, {via, invalid}), std::invalid_argument);
  }
  EXPECT_THROW((void) rules.createViaRule({.name = "VR"}, lower, upper, {via}, {{"", "missing"}}), std::invalid_argument);
  test::expectTechRollback<TechViaRuleProperties>(rules.registry(), [&] { return rules.createViaRule({.name = "VR"}, lower, upper, {via}); });
  EXPECT_TRUE(rules.viaRules().empty());
  EXPECT_TRUE(rules.createViaRule({.name = "VR"}, lower, upper, {via}));
}

TEST_F(ViaStorageTest, GenerateRuleIndexesDefaultsPerCutLayerAndAllThreeLayerRoles)
{
  const TechViaRuleGenerate rule{.name = "DEFAULT_1", .flags = TechViaRuleGenerateFlag::kDefault, .properties = {{"TYPE", "dense"}}};
  const auto id = generators.createViaRuleGenerate(rule, {.layer = bottom}, {.layer = cut}, {.layer = top});
  const auto& view = std::as_const(database).viaRuleGenerateStorage();
  EXPECT_EQ(&view.registry(), &generators.registry());
  EXPECT_TRUE(view.contains(id));
  EXPECT_EQ(view.findViaRuleGenerateById(id.packed()), id);
  EXPECT_EQ(view.findViaRuleGenerate(rule.name), id);
  EXPECT_FALSE(view.findViaRuleGenerate("unknown"));
  EXPECT_EQ(view.viaRuleGenerates(), std::vector{id});
  for (auto entity : {bottom.entity(), cut.entity(), top.entity()}) {
    EXPECT_EQ(view.viaRuleGeneratesForLayer(TechLayerId{entity}), std::vector{id});
  }
  EXPECT_TRUE(view.viaRuleGeneratesForLayer(TechLayerId{poly.entity()}).empty());
  EXPECT_EQ(view.viaRuleGeneratesForCutLayer(cut), std::vector{id});
  EXPECT_TRUE(view.viaRuleGeneratesForCutLayer(other_cut).empty());
  EXPECT_EQ(&generators.viaRuleGenerate(id), &view.viaRuleGenerate(id));
  EXPECT_EQ(&generators.bottomLayer(id), &view.bottomLayer(id));
  EXPECT_EQ(&generators.cutLayer(id), &view.cutLayer(id));
  EXPECT_EQ(&generators.topLayer(id), &view.topLayer(id));
  EXPECT_EQ(view.bottomLayer(id).layer, TechConductorLayerRef{bottom});
  EXPECT_EQ(view.cutLayer(id).layer, cut);
  EXPECT_EQ(view.topLayer(id).layer, TechConductorLayerRef{top});
  EXPECT_THROW((void) generators.createViaRuleGenerate(rule, {.layer = bottom}, {.layer = cut}, {.layer = top}), std::invalid_argument);
  EXPECT_TRUE(createGenerator());
  EXPECT_EQ(view.defaultViaRuleGenerates(), std::vector{id});
  EXPECT_EQ(view.defaultViaRuleGenerateForCutLayer(cut), id);
  EXPECT_FALSE(view.defaultViaRuleGenerateForCutLayer(other_cut));
  const TechViaRuleGenerate another{.name = "DEFAULT_2", .flags = TechViaRuleGenerateFlag::kDefault};
  EXPECT_THROW((void) generators.createViaRuleGenerate(another, {.layer = bottom}, {.layer = cut}, {.layer = top}), std::invalid_argument);
  const auto second = generators.createViaRuleGenerate(another, {.layer = top}, {.layer = other_cut}, {.layer = other_metal});
  EXPECT_EQ(view.defaultViaRuleGenerateForCutLayer(other_cut), second);
  EXPECT_EQ(view.defaultViaRuleGenerates().size(), 2u);
  for (auto invalid : {TechViaRuleGenerateId{}, TechViaRuleGenerateId{bottom.entity()}}) {
    EXPECT_FALSE(view.contains(invalid));
    EXPECT_FALSE(view.findViaRuleGenerateById(invalid.packed()));
    EXPECT_THROW((void) view.bottomLayer(invalid), std::out_of_range);
  }
}

TEST_F(ViaStorageTest, GenerateRuleValidatesBothConductorClausesIndependently)
{
  using namespace TechViaRuleGenerateRoutingLayerFlag;
  const auto check_conductor = [&](auto valid, auto create) {
    const auto reject = [&](auto clause) {
      EXPECT_THROW((void) create(clause), std::invalid_argument);
      EXPECT_TRUE(generators.viaRuleGenerates().empty());
    };
    auto invalid = valid;
    invalid.layer = TechConductorLayerRef{};
    reject(invalid);
    invalid.layer = TechRoutingLayerId{staleEntity()};
    reject(invalid);
    invalid.layer = TechRoutingLayerId{cut.entity()};
    reject(invalid);
    invalid.layer = TechMastersliceLayerId{cut.entity()};
    reject(invalid);
    invalid.layer.kind = TechConductorLayerKind::kNone;
    reject(invalid);
    invalid = valid;
    invalid.flags = kHasWidth;
    invalid.min_width = 1;
    reject(invalid);
    invalid = valid;
    invalid.flags = kHasEnclosure;
    invalid.enclosure_overhang1 = -1;
    reject(invalid);
    invalid.enclosure_overhang1 = 0;
    invalid.enclosure_overhang2 = -1;
    reject(invalid);
    invalid = valid;
    invalid.flags = kHasOverhang;
    invalid.overhang = -1;
    reject(invalid);
    invalid = valid;
    invalid.flags = kHasMetalOverhang;
    invalid.metal_overhang = -1;
    reject(invalid);
  };
  check_conductor(TechViaRuleGenerateBottomLayer{.layer = bottom}, [&](auto clause) {
    return generators.createViaRuleGenerate({.name = "GEN"}, clause, {.layer = cut}, {.layer = top});
  });
  check_conductor(TechViaRuleGenerateTopLayer{.layer = top}, [&](auto clause) {
    return generators.createViaRuleGenerate({.name = "GEN"}, {.layer = bottom}, {.layer = cut}, clause);
  });
  constexpr auto flags = kHasWidth | kHasEnclosure | kHasOverhang | kHasMetalOverhang;
  const auto upper_poly = database.createMastersliceLayer({.name = "POLY2"});
  const auto id = generators.createViaRuleGenerate({.name = "GEN"}, {.layer = poly, .flags = flags}, {.layer = cut},
                                                   {.layer = upper_poly, .flags = flags});
  EXPECT_EQ(generators.bottomLayer(id).layer, TechConductorLayerRef{poly});
  EXPECT_EQ(generators.topLayer(id).layer, TechConductorLayerRef{upper_poly});
}

TEST_F(ViaStorageTest, GenerateRulePreservesZeroMetalOverhangOnEitherConductor)
{
  constexpr auto flag = TechViaRuleGenerateRoutingLayerFlag::kHasMetalOverhang;
  const auto lower_id = generators.createViaRuleGenerate(
      {.name = "LOWER"}, {.layer = bottom, .flags = flag, .metal_overhang = 0}, {.layer = cut}, {.layer = top});
  EXPECT_EQ(generators.bottomLayer(lower_id).flags, flag);
  EXPECT_EQ(generators.bottomLayer(lower_id).metal_overhang, 0);
  const auto upper_id = generators.createViaRuleGenerate(
      {.name = "UPPER"}, {.layer = bottom}, {.layer = cut}, {.layer = top, .flags = flag, .metal_overhang = 0});
  EXPECT_EQ(generators.topLayer(upper_id).flags, flag);
  EXPECT_EQ(generators.topLayer(upper_id).metal_overhang, 0);
}

TEST_F(ViaStorageTest, GenerateRuleRejectsMalformedCutAndRollsBackOnConstructionFailure)
{
  using namespace TechViaRuleGenerateCutLayerFlag;
  const auto reject = [&](TechViaRuleGenerateCutLayer clause) {
    EXPECT_THROW((void) generators.createViaRuleGenerate({.name = "GEN"}, {.layer = bottom}, clause, {.layer = top}), std::invalid_argument);
  };
  EXPECT_THROW((void) generators.createViaRuleGenerate({}, {.layer = bottom}, {.layer = cut}, {.layer = top}), std::invalid_argument);
  EXPECT_THROW((void) generators.createViaRuleGenerate({.name = "GEN", .properties = {{"", "x"}}}, {.layer = bottom}, {.layer = cut},
                                                       {.layer = top}), std::invalid_argument);
  reject({});
  reject({.layer = TechCutLayerId{bottom.entity()}});
  reject({.layer = cut, .flags = kHasRect, .cut_rect = {0, 0, 0, 1}});
  reject({.layer = cut, .flags = kHasSpacing, .spacing_x = -1});
  reject({.layer = cut, .flags = kHasSpacing, .spacing_y = -1});
  reject({.layer = cut, .flags = kHasResistance, .resistance_per_cut = -0.1});
  test::expectTechRollback<TechViaRuleGenerateTopLayer>(generators.registry(), [&] { return createGenerator(); });
  EXPECT_TRUE(generators.viaRuleGenerates().empty());
  const auto id = generators.createViaRuleGenerate({.name = "GEN"}, {.layer = bottom},
      {.layer = cut, .flags = kHasRect | kHasSpacing | kHasResistance, .cut_rect = {-2, -2, 2, 2}}, {.layer = top});
  EXPECT_EQ(generators.cutLayer(id).cut_rect, (Rect{-2, -2, 2, 2}));
}

TEST_F(ViaStorageTest, AggregatesNormalizedGeometryAndSeparatesFixedAndGeneratedMasters)
{
  auto mixed = shapes;
  mixed.bottom_geometry.rects = {{5, 3, -5, -3}};
  mixed.top_geometry.polygons = {{.points = {{-8, 0}, {2, 0}, {2, 12}}}};
  const auto fixed = masters.createFixedViaMaster({.name = "VIA1"}, mixed);
  const auto generator = createGenerator();
  const auto generated = masters.createGeneratedViaMaster({.name = "VIA2"}, {.via_rule_generate = generator}, shapes);
  const auto& view = std::as_const(database).viaMasterStorage();
  EXPECT_EQ(&view.registry(), &masters.registry());
  EXPECT_EQ(view.findViaMaster("VIA1"), fixed);
  EXPECT_EQ(view.findViaMasterById(generated.packed()), generated);
  EXPECT_EQ(view.fixedViaMasters(), std::vector{fixed});
  EXPECT_EQ(view.generatedViaMasters(), std::vector{generated});
  EXPECT_EQ(view.viaMasters().size(), 2u);
  EXPECT_TRUE(view.hasFixedViaMaster(fixed));
  EXPECT_FALSE(view.hasGeneratedViaMaster(fixed));
  EXPECT_FALSE(view.hasFixedViaMaster(generated));
  EXPECT_TRUE(view.hasGeneratedViaMaster(generated));
  EXPECT_EQ(view.shapeCount(fixed), 4u);
  const auto& geometry = view.geometry(fixed);
  EXPECT_EQ(geometry.bottom_geometry.rects, shapes.bottom_geometry.rects);
  EXPECT_EQ(geometry.bounding_box, (Rect{-8, -5, 5, 12}));
  EXPECT_EQ(&masters.viaMaster(fixed), &view.viaMaster(fixed));
  EXPECT_EQ(&masters.generatedViaMaster(generated), &view.generatedViaMaster(generated));
  EXPECT_EQ(view.generatedViaMaster(generated).via_rule_generate, generator);
  EXPECT_THROW((void) view.generatedViaMaster(fixed), std::out_of_range);
  for (auto invalid : {TechViaMasterId{}, TechViaMasterId{generator.entity()}}) {
    EXPECT_FALSE(view.contains(invalid));
    EXPECT_FALSE(view.findViaMasterById(invalid.packed()));
    EXPECT_FALSE(view.hasFixedViaMaster(invalid));
    EXPECT_FALSE(view.hasGeneratedViaMaster(invalid));
    EXPECT_THROW((void) view.geometry(invalid), std::out_of_range);
  }
}

TEST_F(ViaStorageTest, ValidatesGeneratedViaDimensionsAndEveryLayerAgainstGenerator)
{
  const auto id = createGenerator();
  const auto reject = [&](TechGeneratedViaMaster formula) {
    EXPECT_THROW((void) masters.createGeneratedViaMaster({.name = "VIA"}, formula, shapes), std::invalid_argument);
  };
  reject({.via_rule_generate = TechViaRuleGenerateId{staleEntity()}});
  reject({.via_rule_generate = TechViaRuleGenerateId{cut.entity()}});
  reject({.row_count = 0});
  reject({.column_count = 0});
  reject({.cut_size_x = -1});
  reject({.cut_size_y = -1});
  reject({.cut_spacing_x = -1});
  reject({.cut_spacing_y = -1});
  const auto mismatch = [&](const TechViaMasterShapeInput& input) {
    EXPECT_THROW((void) masters.createGeneratedViaMaster({.name = "VIA"}, {.via_rule_generate = id}, input), std::invalid_argument);
  };
  auto changed = shapes;
  changed.bottom_layer = poly;
  mismatch(changed);
  changed.bottom_layer = other_metal;
  mismatch(changed);
  changed = shapes;
  changed.cut_layer = other_cut;
  mismatch(changed);
  changed = shapes;
  changed.top_layer = other_metal;
  mismatch(changed);
  EXPECT_TRUE(masters.viaMasters().empty());
  test::expectTechRollback<TechViaGeometry>(masters.registry(), [&] { return masters.createFixedViaMaster({.name = "VIA"}, shapes); });
  test::expectTechRollback<TechGeneratedViaMaster>(masters.registry(), [&] {
    return masters.createGeneratedViaMaster({.name = "VIA"}, {.via_rule_generate = id}, shapes);
  });
  EXPECT_FALSE(masters.findViaMaster("VIA"));
  EXPECT_TRUE(masters.createGeneratedViaMaster({.name = "VIA"}, {.via_rule_generate = id}, shapes));
}

TEST_F(ViaStorageTest, ValidatesMasterMetadataAndGeometryForGlobalAndNdrVias)
{
  const auto owner = defaults.createNonDefaultRule({.name = "NDR"});
  const auto check = [&](auto create) {
    EXPECT_THROW((void) create({}, shapes), std::invalid_argument);
    EXPECT_THROW((void) create({.name = "BAD", .flags = TechViaMasterFlag::kHasResistance, .resistance = -0.1}, shapes),
                 std::invalid_argument);
    EXPECT_THROW((void) create({.name = "BAD", .properties = {{"", "value"}}}, shapes), std::invalid_argument);
    const auto reject = [&](const TechViaMasterShapeInput& input) {
      EXPECT_THROW((void) create({.name = "BAD"}, input), std::invalid_argument);
    };
    auto invalid = shapes;
    invalid.bottom_layer = TechConductorLayerRef{};
    reject(invalid);
    invalid.bottom_layer = TechRoutingLayerId{staleEntity()};
    reject(invalid);
    invalid.bottom_layer = TechRoutingLayerId{cut.entity()};
    reject(invalid);
    invalid.bottom_layer = TechMastersliceLayerId{cut.entity()};
    reject(invalid);
    invalid.bottom_layer.kind = TechConductorLayerKind::kNone;
    reject(invalid);
    invalid = shapes;
    invalid.top_layer = TechConductorLayerRef{};
    reject(invalid);
    invalid = shapes;
    invalid.cut_layer = {};
    reject(invalid);
    invalid.cut_layer = TechCutLayerId{top.entity()};
    reject(invalid);
    invalid = shapes;
    invalid.bottom_geometry = {};
    reject(invalid);
    invalid = shapes;
    invalid.top_geometry = {};
    reject(invalid);
    invalid = shapes;
    invalid.cut_geometry = {};
    reject(invalid);
    invalid.cut_geometry.rects = {{1, 1, 1, 2}};
    reject(invalid);
    invalid.cut_geometry = {.polygons = {{.points = {{0, 0}, {0, 1}}}}};
    reject(invalid);
  };
  check([&](TechViaMaster master, const TechViaMasterShapeInput& input) {
    return masters.createFixedViaMaster(std::move(master), input);
  });
  check([&](TechViaMaster master, const TechViaMasterShapeInput& input) {
    return defaults.addFixedViaDefinition(owner, std::move(master), input);
  });
  EXPECT_TRUE(masters.viaMasters().empty());
  EXPECT_TRUE(defaults.viaDefinitions(owner).empty());
  auto contact = shapes;
  contact.bottom_layer = poly;
  const TechViaMaster master{.name = "CONT", .flags = TechViaMasterFlag::kHasResistance, .properties = {{"TYPE", "poly"}}};
  const auto local = defaults.addFixedViaDefinition(owner, master, contact);
  EXPECT_EQ(defaults.viaDefinitionGeometry(local).bottom_layer, TechConductorLayerRef{poly});
  EXPECT_THROW((void) masters.createFixedViaMaster(master, contact), std::invalid_argument);
  const TechViaMaster global{.name = "GLOBAL", .flags = TechViaMasterFlag::kHasResistance, .properties = {{"TYPE", "metal"}}};
  EXPECT_TRUE(masters.createFixedViaMaster(global, shapes));
  EXPECT_THROW((void) defaults.addFixedViaDefinition(owner, global, shapes), std::invalid_argument);
}

TEST_F(ViaStorageTest, RenamesAndFiltersNonDefaultRulesAndUpdatesPerLayerValuesInPlace)
{
  const auto& view = std::as_const(database).nonDefaultRuleStorage();
  EXPECT_EQ(&view.registry(), &defaults.registry());
  EXPECT_THROW((void) defaults.createNonDefaultRule({}), std::invalid_argument);
  test::expectTechRollback<TechNdrProperties>(defaults.registry(), [&] { return defaults.createNonDefaultRule({.name = "NDR"}); });
  EXPECT_TRUE(view.nonDefaultRules().empty());
  const auto id = defaults.createNonDefaultRule({.name = "NDR"});
  const auto second = defaults.createNonDefaultRule({.name = "OTHER"});
  EXPECT_EQ(view.nonDefaultRules().size(), 2u);
  EXPECT_THROW((void) defaults.createNonDefaultRule({.name = "NDR"}), std::invalid_argument);
  EXPECT_THROW(defaults.renameNonDefaultRule(id, ""), std::invalid_argument);
  EXPECT_THROW(defaults.renameNonDefaultRule(id, "OTHER"), std::invalid_argument);
  EXPECT_EQ(view.findNonDefaultRule("NDR"), id);
  defaults.renameNonDefaultRule(id, "NDR");
  defaults.renameNonDefaultRule(id, "WIDE");
  EXPECT_FALSE(view.findNonDefaultRule("NDR"));
  EXPECT_EQ(view.findNonDefaultRule("WIDE"), id);
  EXPECT_EQ(view.findNonDefaultRuleById(id.packed()), id);
  EXPECT_FALSE(view.findNonDefaultRuleById(bottom.packed()));
  defaults.setHardSpacing(id, true);
  EXPECT_TRUE(view.nonDefaultRule(id).isHardSpacing());
  defaults.setHardSpacing(id, false);
  EXPECT_FALSE(view.nonDefaultRule(id).isHardSpacing());
  EXPECT_EQ(view.routingRule(id, bottom), nullptr);
  EXPECT_EQ(view.minCutsRule(id, cut), nullptr);
  defaults.setRoutingRule(id, {.layer = bottom, .width = 8});
  defaults.setRoutingRule(id, {.layer = top, .width = 10});
  defaults.setRoutingRule(id, {.layer = bottom, .width = 12});
  defaults.setMinCutsRule(id, {.layer = cut, .cut_count = 1});
  defaults.setMinCutsRule(id, {.layer = other_cut, .cut_count = 2});
  defaults.setMinCutsRule(id, {.layer = cut, .cut_count = 3});
  ASSERT_EQ(view.routingRules(id).size(), 2u);
  ASSERT_EQ(view.minCutsRules(id).size(), 2u);
  EXPECT_EQ(view.routingRule(id, bottom), &view.routingRules(id).front());
  EXPECT_EQ(view.minCutsRule(id, cut), &view.minCutsRules(id).front());
  EXPECT_EQ(view.routingRules(id).front().width, 12);
  EXPECT_EQ(view.minCutsRules(id).front().cut_count, 3u);
  EXPECT_EQ(view.nonDefaultRulesForRoutingLayer(top), std::vector{id});
  EXPECT_EQ(view.nonDefaultRulesForCutLayer(other_cut), std::vector{id});
  defaults.addProperty(id, {"CLASS", "CLOCK"});
  ASSERT_EQ(view.properties(id).size(), 1u);
  EXPECT_EQ(view.properties(id).front().value, "CLOCK");
  EXPECT_TRUE(defaults.destroyNonDefaultRule(second));
  EXPECT_FALSE(defaults.destroyNonDefaultRule(second));
  EXPECT_THROW((void) view.nonDefaultRule(second), std::out_of_range);
  EXPECT_EQ(view.nonDefaultRules(), std::vector{id});
}

TEST_F(ViaStorageTest, RejectsInvalidNdrLayerRolesCountsAndSpacing)
{
  const auto id = defaults.createNonDefaultRule({.name = "NDR"});
  for (const auto invalid : {TechRoutingLayerId{}, TechRoutingLayerId{cut.entity()}}) {
    EXPECT_THROW(defaults.setRoutingRule(id, {.layer = invalid, .width = 10}), std::invalid_argument);
  }
  for (const auto invalid : {TechCutLayerId{}, TechCutLayerId{bottom.entity()}}) {
    EXPECT_THROW(defaults.setMinCutsRule(id, {.layer = invalid, .cut_count = 2}), std::invalid_argument);
  }
  EXPECT_THROW(defaults.setRoutingRule(id, {.layer = bottom, .width = 0}), std::invalid_argument);
  EXPECT_THROW(defaults.setMinCutsRule(id, {.layer = cut, .cut_count = 0}), std::invalid_argument);
  EXPECT_THROW(defaults.addProperty(id, {"", "value"}), std::invalid_argument);
  EXPECT_TRUE(defaults.routingRules(id).empty());
  EXPECT_TRUE(defaults.minCutsRules(id).empty());
  EXPECT_TRUE(defaults.properties(id).empty());
  const TechLayerId first{bottom.entity()};
  const TechLayerId second{top.entity()};
  for (const auto invalid : {TechLayerId{}, TechLayerId{id.entity()}}) {
    EXPECT_THROW(defaults.addSameNetSpacingRule(id, {.first_layer = invalid, .second_layer = second, .spacing = 1}), std::invalid_argument);
    EXPECT_THROW(defaults.addSameNetSpacingRule(id, {.first_layer = first, .second_layer = invalid, .spacing = 1}), std::invalid_argument);
  }
  EXPECT_THROW(defaults.addSameNetSpacingRule(id, {.first_layer = first, .second_layer = second, .spacing = 0}), std::invalid_argument);
  defaults.addSameNetSpacingRule(id, {.first_layer = first, .second_layer = second, .spacing = 1});
  ASSERT_EQ(defaults.sameNetSpacingRules(id).size(), 1u);
  EXPECT_EQ(defaults.sameNetSpacingRules(id).front().spacing, 1);
}

TEST_F(ViaStorageTest, ValidatesNdrUsesAndRejectsInvalidOrIncompleteGenerators)
{
  const auto id = defaults.createNonDefaultRule({.name = "NDR"});
  const auto stale = staleEntity();
  for (auto invalid : {TechViaMasterId{}, TechViaMasterId{stale}, TechViaMasterId{top.entity()}}) {
    EXPECT_THROW(defaults.addUseVia(id, invalid), std::invalid_argument);
  }
  for (auto invalid : {TechViaRuleGenerateId{}, TechViaRuleGenerateId{stale}, TechViaRuleGenerateId{bottom.entity()}}) {
    EXPECT_THROW(defaults.addUseViaRule(id, invalid), std::invalid_argument);
    EXPECT_THROW((void) defaults.addGeneratedViaDefinition(id, {.name = "LOCAL"}, {.via_rule_generate = invalid}, shapes), std::invalid_argument);
  }
  const auto generator = createGenerator();
  const auto global = masters.createFixedViaMaster({.name = "GLOBAL"}, shapes);
  defaults.addUseVia(id, global);
  defaults.addUseViaRule(id, generator);
  EXPECT_EQ(defaults.useVias(id), std::vector{global});
  EXPECT_EQ(defaults.useViaRules(id), std::vector{generator});
  EXPECT_FALSE(defaults.containsViaDefinition(global));
  EXPECT_THROW((void) defaults.viaDefinition(global), std::out_of_range);
  test::expectTechRollback<TechGeneratedViaMaster>(defaults.registry(), [&] {
    return defaults.addGeneratedViaDefinition(id, {.name = "LOCAL"}, {.via_rule_generate = generator}, shapes);
  });
  EXPECT_TRUE(defaults.viaDefinitions(id).empty());
  EXPECT_FALSE(defaults.findViaDefinition("LOCAL"));
}

TEST_F(ViaStorageTest, PreventsPartialNdrDeletionWhileAnotherRuleUsesItsVia)
{
  const auto owner = defaults.createNonDefaultRule({.name = "OWNER"});
  const auto consumer = defaults.createNonDefaultRule({.name = "CONSUMER"});
  const auto generator = createGenerator();
  const auto fixed = defaults.addFixedViaDefinition(owner, {.name = "FIXED"}, shapes);
  const auto generated = defaults.addGeneratedViaDefinition(owner, {.name = "GENERATED"}, {.via_rule_generate = generator}, shapes);
  EXPECT_EQ(defaults.viaDefinitions(owner), (std::vector{fixed, generated}));
  EXPECT_EQ(defaults.findViaDefinitionById(fixed.packed()), fixed);
  EXPECT_EQ(defaults.findViaDefinition("FIXED"), fixed);
  EXPECT_EQ(defaults.viaDefinitionOwner(generated), owner);
  EXPECT_EQ(defaults.viaDefinition(generated).name, "GENERATED");
  EXPECT_EQ(defaults.generatedViaDefinition(fixed), nullptr);
  ASSERT_NE(defaults.generatedViaDefinition(generated), nullptr);
  EXPECT_EQ(defaults.generatedViaDefinition(generated)->via_rule_generate, generator);
  EXPECT_TRUE(masters.viaMasters().empty());
  EXPECT_TRUE(masters.fixedViaMasters().empty());
  EXPECT_TRUE(masters.generatedViaMasters().empty());
  EXPECT_FALSE(masters.findViaMaster("FIXED"));
  defaults.addUseVia(consumer, generated);
  EXPECT_THROW((void) defaults.destroyViaDefinition(generated), std::logic_error);
  EXPECT_THROW((void) defaults.destroyNonDefaultRule(owner), std::logic_error);
  EXPECT_TRUE(defaults.containsViaDefinition(fixed));
  EXPECT_TRUE(defaults.containsViaDefinition(generated));
  EXPECT_EQ(defaults.viaDefinitions(owner), (std::vector{fixed, generated}));
  EXPECT_TRUE(defaults.destroyNonDefaultRule(consumer));
  defaults.addUseVia(owner, fixed);
  EXPECT_THROW((void) defaults.destroyViaDefinition(fixed), std::logic_error);
  EXPECT_TRUE(defaults.destroyNonDefaultRule(owner));
  EXPECT_FALSE(defaults.findViaDefinitionById(fixed.packed()));
  EXPECT_FALSE(defaults.containsViaDefinition(generated));
  EXPECT_FALSE(defaults.findViaDefinition("GENERATED"));
}

TEST_F(ViaStorageTest, RefusesToDeleteAnUnlistedNdrViaUntilOwnerReferenceIsRestored)
{
  const auto owner = defaults.createNonDefaultRule({.name = "NDR"});
  const auto via = defaults.addFixedViaDefinition(owner, {.name = "LOCAL"}, shapes);
  auto& references = defaults.registry().get<TechNdrViaDefinitions>(owner.entity()).values;
  references.clear();
  EXPECT_THROW((void) defaults.destroyViaDefinition(via), std::logic_error);
  EXPECT_TRUE(defaults.containsViaDefinition(via));
  references.push_back(via);
  EXPECT_TRUE(defaults.destroyViaDefinition(via));
  EXPECT_FALSE(defaults.destroyViaDefinition(via));
  EXPECT_TRUE(defaults.viaDefinitions(owner).empty());
}

}
}
