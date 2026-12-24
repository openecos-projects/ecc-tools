#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "../def/RoutedDefFixture.h"
#include "lef/detail/LefLibraryImportState.h"
#include "lef/detail/LefParserMutex.h"
#include "lef/detail/LefTechImportState.h"
#include "lef/detail/LefTechLayerProperties.h"
#include "lef/detail/parser/CutPropertyParser.h"
#include "lefrCallBacks.hpp"

namespace eccdb::lef_detail {
namespace {

using namespace LefDefParser;

constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
constexpr double kLargest = std::numeric_limits<double>::max();

void expectFailure(auto action, std::string_view diagnostic)
{
  try {
    action();
    FAIL() << "expected error: " << diagnostic;
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string_view(error.what()).find(diagnostic), std::string_view::npos) << error.what();
  }
}

TEST(LefRulePreparationTest, KeepsNotchSpacingWhenConcaveEndsOmitsWidth)
{
  const auto prepared = prepareRoutingLef58Properties({{"LEF58_SPACING", "SPACING 0.09 NOTCHLENGTH 0.18 CONCAVEENDS ;"},
                                                      {"LEF58_SPACING", "SPACING 0.09 NOTCHLENGTH 0.18 CONCAVEENDS 0.1 ;"}},
                                                     1000);
  const auto& rules = prepared.spacing_notch_length_rules;
  ASSERT_EQ(rules.size(), 2u);
  EXPECT_EQ(rules[0].min_spacing, 90);
  EXPECT_EQ(rules[0].min_notch_length, 180);
  EXPECT_EQ(rules[0].flags & TechRoutingLef58SpacingNotchLengthRuleFlag::kHasConcaveEndsSideOfNotchWidth, 0u);
  EXPECT_NE(rules[1].flags & TechRoutingLef58SpacingNotchLengthRuleFlag::kHasConcaveEndsSideOfNotchWidth, 0u);
  EXPECT_EQ(rules[1].concave_ends_side_of_notch_width, 100);
}

TEST(LefRulePreparationTest, RequiresExplicitTerminatorForTrimmedMetal)
{
  const auto rule = prepareMastersliceLef58Properties({{"LEF58_TRIMMEDMETAL", "TRIMMEDMETAL M1 ;"}});
  ASSERT_TRUE(rule);
  EXPECT_EQ(rule->routing_layer, "M1");
  expectFailure([] { (void) prepareMastersliceLef58Properties({{"LEF58_TRIMMEDMETAL", "TRIMMEDMETAL M1"}}); },
                "failed to parse LEF58_TRIMMEDMETAL property");
}

TEST(LefRulePreparationTest, ChecksLowerBoundOfSignedCutTablePrl)
{
  const auto prepare = [](const std::string& prl) {
    return prepareCutLef58Properties({{"LEF58_SPACINGTABLE", "SPACINGTABLE PRL " + prl + " CUTCLASS C1\nC2 0.1 0.2 ;"}}, 1000);
  };
  const auto prepared = prepare("-2147483.648");
  ASSERT_EQ(prepared.spacing_table_rules.size(), 1u);
  EXPECT_EQ(prepared.spacing_table_rules.front().prl, std::numeric_limits<int32_t>::min());
  expectFailure([&] { (void) prepare("-2147483.649"); }, "LEF58 CUT SPACINGTABLE PRL is outside int32 DBU range");
}

TEST(LefRulePreparationTest, RequiresCutSpacingTableParsersToConsumeEntireInput)
{
  const std::string orthogonal = "SPACINGTABLE ORTHOGONAL WITHIN 0.1 SPACING 0.2 ;";
  const std::string cutclass = "SPACINGTABLE CUTCLASS C1\nC2 0.1 0.2 ;";
  const auto parseOrthogonal = [](const std::string& text) {
    std::vector<grammar::cut::lef58_spacingtable_orthogonal_item> items;
    return grammar::cut::parse_lef58_spacingtable_orthogonal(text.cbegin(), text.cend(), items);
  };
  const auto parseCutClass = [](const std::string& text) {
    grammar::cut::lef58_spacingtable table;
    return grammar::cut::parse_lef58_spacingtable(text.cbegin(), text.cend(), table);
  };
  EXPECT_TRUE(parseOrthogonal(orthogonal));
  EXPECT_FALSE(parseOrthogonal(orthogonal + " EXTRA"));
  EXPECT_TRUE(parseCutClass(cutclass));
  EXPECT_FALSE(parseCutClass(cutclass + " EXTRA"));
}

TEST(LefRulePreparationTest, ChecksDistancesBeforeRoundingOrScalingToIntegerDbu)
{
  StagedRoutingRules routing;
  auto& spacing = routing.spacing_rules.emplace_back();
  EXPECT_THROW((void) prepareRoutingRules(routing, 0), std::invalid_argument);
  for (const auto invalid : {kNan, -0.01}) {
    spacing.min_spacing = invalid;
    expectFailure([&] { (void) prepareRoutingRules(routing, 2); }, "ROUTING SPACING must be non-negative");
  }
  for (const auto overflow : {kLargest, 1073741824.0}) {
    spacing.min_spacing = overflow;
    expectFailure([&] { (void) prepareRoutingRules(routing, 2); }, "ROUTING SPACING is outside int32 DBU range");
  }
  spacing.min_spacing = 1073741823.5;
  const auto prepared = prepareRoutingRules(routing, 2);
  ASSERT_EQ(prepared.spacing_rules.size(), 1u);
  EXPECT_EQ(prepared.spacing_rules.front().min_spacing, std::numeric_limits<int32_t>::max());
}

TEST(LefRulePreparationTest, ChecksSquaredUnitsAndRejectsOverflowOnBothKindsOfAreaRules)
{
  StagedRoutingRules routing;
  auto& enclosure = routing.min_enclose_area_rules.emplace_back();
  EXPECT_THROW((void) prepareRoutingRules(routing, -1), std::invalid_argument);
  for (const auto invalid : {kNan, -0.01}) {
    enclosure.area = invalid;
    expectFailure([&] { (void) prepareRoutingRules(routing, 2); }, "ROUTING MINENCLOSEDAREA must be non-negative");
  }
  enclosure.area = 0.625;
  const auto prepared = prepareRoutingRules(routing, 2);
  ASSERT_EQ(prepared.min_enclose_area_rules.size(), 1u);
  EXPECT_EQ(prepared.min_enclose_area_rules.front().area, 3);
  StagedCutRules cut;
  auto& spacing = cut.spacing_rules.emplace_back();
  for (const auto overflow : {0x1p61, kLargest}) {
    enclosure.area = overflow;
    spacing.cut_area = overflow;
    expectFailure([&] { (void) prepareRoutingRules(routing, 2); }, "ROUTING MINENCLOSEDAREA is outside int64 DBU area range");
    expectFailure([&] { (void) prepareCutRules(cut, 2); }, "CUT SPACING AREA is outside int64 DBU area range");
  }
  spacing.cut_area = 0.25;
  const auto result = prepareCutRules(cut, 1000);
  ASSERT_EQ(result.spacing_rules.size(), 1u);
  EXPECT_EQ(result.spacing_rules.front().cut_area, 250000);
}

TEST(LefRulePreparationTest, SeparatesSignedViaCoordinatesFromNonNegativeDimensions)
{
  StagedTechObjects objects;
  auto& layer = objects.vias.emplace_back().layers.emplace_back();
  layer.rects.push_back({-1073741824.0, 0.5, 1073741823.5, -0.5});
  EXPECT_THROW((void) prepareTechObjects(objects, 0), std::invalid_argument);
  const auto valid = prepareTechObjects(objects, 2);
  const auto& rect = valid.vias.at(0).layers.at(0).rects.at(0);
  EXPECT_EQ(rect, (Rect{std::numeric_limits<int32_t>::min(), -1, std::numeric_limits<int32_t>::max(), 1}));
  auto& polygon = layer.polygons.emplace_back();
  polygon.points = {{0, 0}, {1, 0}};
  expectFailure([&] { (void) prepareTechObjects(objects, 2); }, "VIA POLYGON requires at least three points");
  polygon.points.emplace_back(1, kNan);
  expectFailure([&] { (void) prepareTechObjects(objects, 2); }, "VIA POLYGON must be finite");
  polygon.points.back().second = kLargest;
  expectFailure([&] { (void) prepareTechObjects(objects, 2); }, "VIA POLYGON is outside int32 DBU range");
  polygon.points.back().second = 1;
  auto& ndr = objects.non_default_rules.emplace_back().routing_rules.emplace_back();
  expectFailure([&] { (void) prepareTechObjects(objects, 2); }, "NONDEFAULTRULE LAYER WIDTH is required");
  ndr.width = -0.5;
  expectFailure([&] { (void) prepareTechObjects(objects, 2); }, "NONDEFAULTRULE WIDTH must be non-negative");
  ndr.width = 0.25;
  const auto repaired = prepareTechObjects(objects, 2);
  EXPECT_EQ(repaired.non_default_rules.at(0).routing_rules.at(0).width, 1);
}

TEST(LefRulePreparationTest, ChecksViaRuleElectricalValuesAndRejectsOrdinaryEnclosures)
{
  StagedTechObjects objects;
  auto& rule = objects.via_rules.emplace_back();
  auto& layer = rule.layers.emplace_back();
  layer.enclosure = std::pair{0.125, 0.25};
  expectFailure([&] { (void) prepareTechObjects(objects, 1000); }, "ordinary VIARULE contains GENERATE-only layer fields");
  rule.generate = true;
  layer.enclosure.reset();
  for (const auto invalid : {kNan, -0.5}) {
    layer.resistance = invalid;
    expectFailure([&] { (void) prepareTechObjects(objects, 1000); }, "VIARULE RESISTANCE must be non-negative");
  }
  layer.resistance = 0.125;
  const auto prepared = prepareTechObjects(objects, 1000);
  EXPECT_EQ(prepared.via_rules.at(0).layers.at(0).resistance, 0.125);
}

TEST(LefRulePreparationTest, RequiresBothFixedViaConductorsInPhysicalStackBeforePublishing)
{
  PreparedTechObjects objects;
  auto& via = objects.vias.emplace_back();
  via.name = "V12";
  via.layers = {{.name = "M1", .rects = {{-10, -10, 10, 10}}}, {.name = "V1", .rects = {{-5, -5, 5, 5}}}};
  TechStore tech;
  const auto bottom = tech.createRoutingLayer({.name = "M1"});
  const auto cut = tech.createCutLayer({.name = "V1"});
  const auto top = tech.createRoutingLayer({.name = "M2"});
  expectFailure([&] { commitTechObjects(tech, objects); }, "fixed VIA requires two conductor layers and one CUT layer");
  via.layers.push_back({.name = "M2", .rects = {{-10, -10, 10, 10}}});
  auto& sequence = tech.techRegistry().registry().get<TechLayerSequence>(tech.techRootId().entity()).layers;
  const auto complete = sequence;
  for (const auto conductor : {bottom, top}) {
    sequence = {TechLayerId{conductor.entity()}, TechLayerId{cut.entity()}};
    expectFailure([&] { commitTechObjects(tech, objects); }, "conductor layers are absent from the physical layer sequence");
    EXPECT_TRUE(tech.viaMasterStorage().viaMasters().empty());
  }
  sequence = complete;
  commitTechObjects(tech, objects);
  EXPECT_TRUE(tech.viaMasterStorage().findViaMaster("V12"));
}

TEST(LefRulePreparationTest, FailedLayerConversionLeavesGlobalAndLayerStateEmptyUntilRetry)
{
  TechStore tech;
  TechImport importer(tech);
  auto& state = importer.state();
  state.units = TechGlobalUnits{.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000};
  state.layers.push_back({.info = {.name = "M1"}, .payload = tech_import::StagedRoutingLayer{}});
  auto& routing = std::get<tech_import::StagedRoutingLayer>(state.layers.front().payload);
  routing.width = kNan;
  expectFailure([&] { importer.commit(); }, "ROUTING WIDTH must be non-negative");
  routing.width = kLargest;
  expectFailure([&] { importer.commit(); }, "ROUTING WIDTH is outside int32 DBU range");
  routing.width = 0.25;
  routing.area = kNan;
  expectFailure([&] { importer.commit(); }, "ROUTING AREA must be non-negative");
  EXPECT_FALSE(tech.globalStorage().hasUnits());
  EXPECT_TRUE(tech.layerSequence().empty());
  routing.area = 0.5;
  importer.commit();
  const auto id = TechRoutingLayerId{tech.findLayer("M1").entity()};
  const auto& stored = tech.routingLayerStorage().routingLayer(id);
  EXPECT_EQ(stored.width, 250);
  EXPECT_EQ(stored.area, 500000);
}

TEST(LefRulePreparationTest, DeferredLibraryRejectsInvalidRestoredUnitsBeforeCreatingMasters)
{
  TechStore tech;
  LibraryStore library(tech.techRegistry());
  LefLibraryImportTiming timing;
  tech.techRegistry().registry().emplace<TechGlobalUnits>(
      tech.techRootId().entity(), TechGlobalUnits{.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 0});
  LibraryImport importer(tech, library, timing, false);
  importer.state().pending.emplace_back(library_import::StagedMaster{.master = {.name = "BUF"}});
  expectFailure([&] { (void) importer.finish(); }, "requires Tech DATABASE MICRONS units");
  EXPECT_TRUE(library.cellMasterStorage().cellMasters().empty());
  tech.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  EXPECT_TRUE(importer.finish().empty());
  EXPECT_TRUE(library.cellMasterStorage().findCellMaster("BUF"));
}

TEST(LefRulePreparationTest, DeferredMasterRollbackSeparatesSignedOriginsFromUnsignedDimensions)
{
  TechStore tech;
  tech.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 2});
  LibraryStore library(tech.techRegistry());
  LefLibraryImportTiming timing;
  const auto reject = [&](double origin, double width, std::string_view message) {
    {
      LibraryImport importer(tech, library, timing, false);
      auto& pending = importer.state().pending;
      pending.emplace_back(library_import::StagedMaster{.master = {.name = "GOOD"}});
      pending.emplace_back(library_import::StagedMaster{
          .master = {.name = "BAD"}, .origin = std::pair{origin, 0.0}, .size = std::pair{width, 1.0}});
      expectFailure([&] { (void) importer.finish(); }, message);
    }
    EXPECT_TRUE(library.cellMasterStorage().cellMasters().empty());
  };
  for (const auto origin : {kNan, -kLargest, kLargest}) {
    reject(origin, 1, "MACRO ORIGIN x is outside int64 DBU range");
  }
  reject(0, kNan, "MACRO width must be non-negative");
  reject(0, kLargest, "MACRO width is outside uint32 DBU range");
  LibraryImport retry(tech, library, timing, false);
  retry.state().pending.emplace_back(library_import::StagedMaster{
      .master = {.name = "GOOD"}, .origin = std::pair{-0x1p62, 0.0}, .size = std::pair{2147483647.5, 1.0}});
  EXPECT_TRUE(retry.finish().empty());
  const auto& masters = library.cellMasterStorage();
  const auto& master = masters.cellMaster(masters.findCellMaster("GOOD"));
  EXPECT_EQ(master.origin_x, std::numeric_limits<int64_t>::min());
  EXPECT_EQ(master.width, std::numeric_limits<uint32_t>::max());
}

TEST(LefRulePreparationTest, InvalidDeferredPortCoordinatesRollBackMastersPinsAndGeometry)
{
  TechStore tech;
  tech.globalStorage().setUnits({.flags = TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron, .database_units_per_micron = 1000});
  ASSERT_TRUE(tech.createRoutingLayer({.name = "M1"}, {.width = 100}));
  LibraryStore library(tech.techRegistry());
  LefLibraryImportTiming timing;
  for (const auto coordinate : {kNan, kLargest}) {
    {
      LibraryImport importer(tech, library, timing, false);
      auto& state = importer.state();
      auto& staged = state.pending.emplace_back(std::in_place_type<library_import::StagedMaster>);
      auto& master = std::get<library_import::StagedMaster>(staged);
      master.master.name = "INV";
      library_import::StagedTerm pin{.term = {.name = "A"}};
      auto& clause = pin.ports.emplace_back().layers.emplace_back();
      clause.layer = state.names.intern("M1");
      clause.rectangles.emplace_back(library_import::StagedPath{});
      clause.rectangles.emplace_back(library_import::StagedRect{coordinate, 0, 1, 1});
      master.children.emplace_back(std::move(pin));
      expectFailure([&] { (void) importer.finish(); }, "RECT X1 is outside int32 DBU range");
    }
    EXPECT_TRUE(library.cellMasterStorage().cellMasters().empty());
    EXPECT_TRUE(library.masterTermStorage().masterTerms().empty());
    EXPECT_TRUE(library.masterPortStorage().masterPorts().empty());
  }
}

class LefImportCallbackTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    ASSERT_EQ(lefrInit(), 0);
    TechImport::registerCallbacks();
    LibraryImport::registerCallbacks();
    ASSERT_NE(lefCallbacks, nullptr);
  }

  ~LefImportCallbackTest() override { static_cast<void>(lefrClear()); }

  void readEmptyTechnology()
  {
    std::unique_ptr<std::FILE, int (*)(std::FILE*)> input(std::tmpfile(), std::fclose);
    ASSERT_NE(input, nullptr);
    ASSERT_GE(std::fputs("VERSION 5.8 ;\nEND LIBRARY\n", input.get()), 0);
    std::rewind(input.get());
    ASSERT_EQ(lefrRead(input.get(), "empty.lef", &parser), 0);
    ASSERT_FALSE(parser.callback_failure);
  }

  void expectRejected(auto callback, lefrCallbackType_e type, auto input, std::string_view diagnostic)
  {
    ASSERT_NE(callback, nullptr);
    ParserState attempt{.tech = &technology.state(), .library = &cells.state()};
    EXPECT_EQ(callback(type, input, &attempt), PARSE_ERROR);
    ASSERT_TRUE(attempt.callback_failure);
    expectFailure([&] { std::rethrow_exception(attempt.callback_failure); }, diagnostic);
  }

  void checkObjectCallback(auto callback, lefrCallbackType_e type, const char* statement)
  {
    SCOPED_TRACE(statement);
    const auto diagnostic = std::string("invalid SI2 ") + statement + " callback";
    expectRejected(callback, lefrUnspecifiedCbkType, nullptr, diagnostic);
    expectRejected(callback, type, nullptr, diagnostic);
  }

  std::scoped_lock<std::mutex> lock{parserMutex()};
  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  TechImport technology{tech};
  LefLibraryImportTiming timing;
  LibraryImport cells{tech, library, timing, false};
  ParserState parser{.tech = &technology.state(), .library = &cells.state()};
};

TEST_F(LefImportCallbackTest, RejectsInvalidTechnologyEventsBeforeStagingAnyObjects)
{
  checkObjectCallback(lefCallbacks->LayerCbk, lefrLayerCbkType, "LAYER");
  checkObjectCallback(lefCallbacks->ViaCbk, lefrViaCbkType, "VIA");
  checkObjectCallback(lefCallbacks->ViaRuleCbk, lefrViaRuleCbkType, "VIARULE");
  checkObjectCallback(lefCallbacks->NonDefaultCbk, lefrNonDefaultCbkType, "NONDEFAULTRULE");
  checkObjectCallback(lefCallbacks->UseMinSpacingCbk, lefrUseMinSpacingCbkType, "USEMINSPACING");
  checkObjectCallback(lefCallbacks->MaxStackViaCbk, lefrMaxStackViaCbkType, "MAXVIASTACK");
  expectRejected(lefCallbacks->ManufacturingCbk, lefrLayerCbkType, 1.0, "invalid SI2 MANUFACTURINGGRID callback");
  expectRejected(lefCallbacks->SpacingCbk, lefrLayerCbkType, nullptr, "invalid SI2 SPACING callback");
  const auto& state = technology.state();
  EXPECT_TRUE(state.layers.empty());
  EXPECT_TRUE(state.objects.vias.empty());
  EXPECT_TRUE(state.objects.via_rules.empty());
  EXPECT_TRUE(state.objects.non_default_rules.empty());
  EXPECT_FALSE(state.use_min_spacing_obs);
  EXPECT_FALSE(state.max_via_stack);
  EXPECT_FALSE(state.manufacturing_grid);
}

TEST_F(LefImportCallbackTest, RejectsInvalidLibraryEventsWithoutBeginningAMacroOrRecordingDiagnostics)
{
  checkObjectCallback(lefCallbacks->SiteCbk, lefrSiteCbkType, "SITE");
  checkObjectCallback(lefCallbacks->MacroCbk, lefrMacroCbkType, "MACRO");
  checkObjectCallback(lefCallbacks->PinCbk, lefrPinCbkType, "PIN");
  checkObjectCallback(lefCallbacks->ObstructionCbk, lefrObstructionCbkType, "OBS");
  checkObjectCallback(lefCallbacks->DensityCbk, lefrDensityCbkType, "MACRO DENSITY");
  checkObjectCallback(lefCallbacks->TimingCbk, lefrTimingCbkType, "MACRO TIMING");
  expectRejected(lefCallbacks->MacroBeginCbk, lefrMacroEndCbkType, "INV", "invalid SI2 MACRO begin callback");
  expectRejected(lefCallbacks->MacroEndCbk, lefrMacroBeginCbkType, "INV", "invalid SI2 MACRO end callback");
  expectRejected(lefCallbacks->MacroBeginCbk, lefrMacroBeginCbkType, nullptr, "MACRO name is required");
  expectRejected(lefCallbacks->MacroBeginCbk, lefrMacroBeginCbkType, "", "MACRO name is required");
  lefiObstruction empty;
  expectRejected(lefCallbacks->ObstructionCbk, lefrObstructionCbkType, &empty, "invalid SI2 OBS callback");
  EXPECT_FALSE(cells.state().current_master);
  EXPECT_TRUE(cells.state().sites.empty());
  EXPECT_TRUE(cells.state().pending.empty());
  EXPECT_TRUE(cells.state().diagnostics.empty());
}

TEST_F(LefImportCallbackTest, RejectsNonFiniteSiteDimensionsBeforeStaging)
{
  struct CallbackSite : lefiSite
  {
    CallbackSite(char name, double width, double height)
    {
      name_[0] = name;
      name_[1] = '\0';
      symmetry_ = 0;
      setClass("CORE");
      setSize(width, height);
    }
  };

  CallbackSite invalid_width('W', kNan, 1.0);
  CallbackSite invalid_height('H', 1.0, kNan);
  expectRejected(lefCallbacks->SiteCbk, lefrSiteCbkType, &invalid_width, "SITE SIZE must be non-negative");
  expectRejected(lefCallbacks->SiteCbk, lefrSiteCbkType, &invalid_height, "SITE SIZE must be non-negative");
  EXPECT_TRUE(cells.state().sites.empty());
  EXPECT_TRUE(cells.state().pending.empty());
}

TEST_F(LefImportCallbackTest, StagesEmptyAntennaLayerNamesAsUnqualifiedPinAndModelValues)
{
  struct CallbackPin : lefiPin
  {
    CallbackPin()
    {
      name_[0] = 'A';
      name_[1] = '\0';
    }
  };

  ASSERT_NE(lefCallbacks->MacroBeginCbk, nullptr);
  ASSERT_NE(lefCallbacks->PinCbk, nullptr);
  ASSERT_EQ(lefCallbacks->MacroBeginCbk(lefrMacroBeginCbkType, "INV", &parser), PARSE_OK);
  CallbackPin pin;
  pin.addAntennaPartialMetalArea(1.0, "");
  pin.addAntennaPartialMetalArea(2.0, "M1");
  pin.addAntennaGateArea(3.0, "");
  pin.addAntennaGateArea(4.0, "M1");
  ASSERT_STREQ(pin.antennaPartialMetalAreaLayer(0), "");
  ASSERT_STREQ(pin.antennaModel(0)->antennaGateAreaLayer(0), "");
  ASSERT_EQ(lefCallbacks->PinCbk(lefrPinCbkType, &pin, &parser), PARSE_OK);
  ASSERT_TRUE(cells.state().current_master);
  const auto& children = cells.state().current_master->children;
  ASSERT_EQ(children.size(), 1u);
  const auto& term = std::get<library_import::StagedTerm>(children.front());
  EXPECT_EQ(term.term.name, "A");
  const auto& antenna = term.antenna;
  ASSERT_EQ(antenna.values.size(), 1u);
  EXPECT_EQ(antenna.values.front().metric, AntennaMetric::kPartialMetalArea);
  EXPECT_EQ(antenna.values.front().value, 1.0);
  ASSERT_EQ(antenna.layer_values.size(), 1u);
  EXPECT_EQ(antenna.layer_values.front().metric, AntennaMetric::kPartialMetalArea);
  EXPECT_EQ(antenna.layer_values.front().layer, "M1");
  EXPECT_EQ(antenna.layer_values.front().value, 2.0);
  ASSERT_EQ(antenna.models.size(), 1u);
  const auto& model = antenna.models.front();
  EXPECT_EQ(model.oxide, "OXIDE1");
  ASSERT_EQ(model.values.size(), 1u);
  EXPECT_EQ(model.values.front().metric, AntennaMetric::kGateArea);
  EXPECT_EQ(model.values.front().value, 3.0);
  ASSERT_EQ(model.layer_values.size(), 1u);
  EXPECT_EQ(model.layer_values.front().metric, AntennaMetric::kGateArea);
  EXPECT_EQ(model.layer_values.front().layer, "M1");
  EXPECT_EQ(model.layer_values.front().value, 4.0);
}

TEST_F(LefImportCallbackTest, PreservesFirstCallbackErrorAndStopsLaterLibraryAndTechnologyEvents)
{
  ASSERT_NE(lefCallbacks->ManufacturingCbk, nullptr);
  ASSERT_NE(lefCallbacks->MacroBeginCbk, nullptr);
  EXPECT_EQ(lefCallbacks->ManufacturingCbk(lefrManufacturingCbkType, 1, nullptr), PARSE_ERROR);
  ASSERT_EQ(lefCallbacks->ManufacturingCbk(lefrManufacturingCbkType, kNan, &parser), PARSE_ERROR);
  const auto first = parser.callback_failure;
  ASSERT_TRUE(first);
  EXPECT_EQ(lefCallbacks->MacroBeginCbk(lefrMacroBeginCbkType, "INV", &parser), PARSE_ERROR);
  EXPECT_EQ(lefCallbacks->ManufacturingCbk(lefrManufacturingCbkType, 0.01, &parser), PARSE_ERROR);
  EXPECT_EQ(parser.callback_failure, first);
  expectFailure([&] { std::rethrow_exception(first); }, "LEF MANUFACTURINGGRID must be positive");
  EXPECT_FALSE(cells.state().current_master);
  EXPECT_FALSE(technology.state().manufacturing_grid);
  ParserState retry{.tech = &technology.state(), .library = &cells.state()};
  EXPECT_EQ(lefCallbacks->ManufacturingCbk(lefrManufacturingCbkType, 0.01, &retry), PARSE_OK);
  EXPECT_EQ(technology.state().manufacturing_grid, 0.01);
  EXPECT_FALSE(retry.callback_failure);
}

TEST_F(LefImportCallbackTest, RejectsOutOfSequenceMacroEventsAndKeepsTheOriginalNameUntilMatchedEnd)
{
  ASSERT_NE(lefCallbacks->MacroBeginCbk, nullptr);
  ASSERT_NE(lefCallbacks->MacroEndCbk, nullptr);
  expectRejected(lefCallbacks->MacroEndCbk, lefrMacroEndCbkType, "INV", "outside MACRO");
  ASSERT_EQ(lefCallbacks->MacroBeginCbk(lefrMacroBeginCbkType, "INV", &parser), PARSE_OK);
  expectRejected(lefCallbacks->MacroBeginCbk, lefrMacroBeginCbkType, "BUF", "invalid SI2 MACRO begin callback");
  expectRejected(lefCallbacks->MacroEndCbk, lefrMacroEndCbkType, "BUF", "MACRO END name mismatch");
  expectFailure([&] { cells.finishFile(); }, "unterminated MACRO");
  ASSERT_TRUE(cells.state().current_master);
  EXPECT_EQ(cells.state().current_master->master.name, "INV");
  ASSERT_EQ(lefCallbacks->MacroEndCbk(lefrMacroEndCbkType, "INV", &parser), PARSE_OK);
  EXPECT_NO_THROW(cells.finishFile());
  EXPECT_FALSE(cells.state().current_master);
  ASSERT_EQ(cells.state().pending.size(), 1u);
  EXPECT_EQ(std::get<library_import::StagedMaster>(cells.state().pending.front()).master.name, "INV");
}

TEST_F(LefImportCallbackTest, RefusesUninitializedViaSpacingAndStackBeforeStaging)
{
  lefiVia via;
  expectRejected(lefCallbacks->ViaCbk, lefrViaCbkType, &via, "VIA name is required");
  lefiUseMinSpacing spacing;
  expectRejected(lefCallbacks->UseMinSpacingCbk, lefrUseMinSpacingCbkType, &spacing, "USEMINSPACING type is empty");
  lefiMaxStackVia stack;
  expectRejected(lefCallbacks->MaxStackViaCbk, lefrMaxStackViaCbkType, &stack, "MAXVIASTACK must be positive");
  EXPECT_TRUE(technology.state().objects.vias.empty());
  EXPECT_FALSE(technology.state().max_via_stack);
  stack.setMaxStackVia(3);
  ASSERT_NE(lefCallbacks->MaxStackViaCbk, nullptr);
  ASSERT_EQ(lefCallbacks->MaxStackViaCbk(lefrMaxStackViaCbkType, &stack, &parser), PARSE_OK);
  ASSERT_TRUE(technology.state().max_via_stack);
  EXPECT_EQ(technology.state().max_via_stack->max_stack_count, 3u);
}

TEST_F(LefImportCallbackTest, RequiresNamedOnOrOffUseMinSpacingBeforeStaging)
{
  ASSERT_NO_FATAL_FAILURE(readEmptyTechnology());
  ASSERT_NE(lefCallbacks->UseMinSpacingCbk, nullptr);
  lefiUseMinSpacing spacing;
  spacing.set("", 1);
  expectRejected(lefCallbacks->UseMinSpacingCbk, lefrUseMinSpacingCbkType, &spacing, "LEF USEMINSPACING type is empty");
  spacing.set("OBS", 2);
  expectRejected(lefCallbacks->UseMinSpacingCbk, lefrUseMinSpacingCbkType, &spacing, "LEF USEMINSPACING value must be ON or OFF");
  EXPECT_FALSE(technology.state().use_min_spacing_obs);
  EXPECT_FALSE(technology.state().use_min_spacing_pin);
  spacing.set("OBS", 0);
  ASSERT_EQ(lefCallbacks->UseMinSpacingCbk(lefrUseMinSpacingCbkType, &spacing, &parser), PARSE_OK);
  spacing.set("PIN", 1);
  ASSERT_EQ(lefCallbacks->UseMinSpacingCbk(lefrUseMinSpacingCbkType, &spacing, &parser), PARSE_OK);
  EXPECT_EQ(technology.state().use_min_spacing_obs, false);
  EXPECT_EQ(technology.state().use_min_spacing_pin, true);
}

TEST_F(LefImportCallbackTest, RequiresBothLayerNamesInMaxViaStackRange)
{
  ASSERT_NO_FATAL_FAILURE(readEmptyTechnology());
  ASSERT_NE(lefCallbacks->MaxStackViaCbk, nullptr);
  lefiMaxStackVia stack;
  stack.setMaxStackVia(2);
  stack.setMaxStackViaRange("", "M2");
  expectRejected(lefCallbacks->MaxStackViaCbk, lefrMaxStackViaCbkType, &stack, "LEF MAXVIASTACK RANGE requires two layer names");
  stack.setMaxStackViaRange("M1", "");
  expectRejected(lefCallbacks->MaxStackViaCbk, lefrMaxStackViaCbkType, &stack, "LEF MAXVIASTACK RANGE requires two layer names");
  EXPECT_FALSE(technology.state().max_via_stack);
  stack.setMaxStackViaRange("M1", "M2");
  ASSERT_EQ(lefCallbacks->MaxStackViaCbk(lefrMaxStackViaCbkType, &stack, &parser), PARSE_OK);
  ASSERT_TRUE(technology.state().max_via_stack);
  const auto& range = technology.state().max_via_stack->range;
  ASSERT_TRUE(range);
  EXPECT_EQ(range->first, "M1");
  EXPECT_EQ(range->second, "M2");
}

TEST_F(LefImportCallbackTest, RejectsMissingLayerTypeAndEmptyPropertyOrImplantPeerNames)
{
  ASSERT_NO_FATAL_FAILURE(readEmptyTechnology());
  lefiLayer layer;
  layer.setName("UNTYPED");
  expectRejected(lefCallbacks->LayerCbk, lefrLayerCbkType, &layer, "LEF LAYER has no TYPE: UNTYPED");
  layer.setName("V1");
  layer.setType("CUT");
  layer.addProp("", "value", 'S');
  expectRejected(lefCallbacks->LayerCbk, lefrLayerCbkType, &layer, "LEF LAYER property name is empty");
  layer.setName("PI");
  layer.setType("IMPLANT");
  layer.setSpacingMin(0.1);
  layer.setSpacingName("");
  expectRejected(lefCallbacks->LayerCbk, lefrLayerCbkType, &layer, "LEF IMPLANT SPACING peer layer name is empty");
  EXPECT_TRUE(technology.state().layers.empty());
}

TEST_F(LefImportCallbackTest, StagesLegacyAntennaAreaAloneOnTheDefaultModel)
{
  ASSERT_NO_FATAL_FAILURE(readEmptyTechnology());
  ASSERT_NE(lefCallbacks->LayerCbk, nullptr);
  lefiLayer layer;
  layer.setName("M1");
  layer.setType("ROUTING");
  layer.setDirection("HORIZONTAL");
  layer.setWidth(0.1);
  layer.setPitch(0.2);
  layer.setAntennaArea(1.5);
  ASSERT_EQ(lefCallbacks->LayerCbk(lefrLayerCbkType, &layer, &parser), PARSE_OK);
  ASSERT_EQ(technology.state().layers.size(), 1u);
  const auto& antenna = technology.state().layers.front().antenna;
  ASSERT_TRUE(antenna);
  ASSERT_EQ(antenna->models.size(), 1u);
  const auto& model = antenna->models.front();
  EXPECT_TRUE(model.oxide.empty());
  ASSERT_EQ(model.values.size(), 1u);
  EXPECT_EQ(model.values.front().metric, AntennaMetric::kAreaFactor);
  EXPECT_EQ(model.values.front().value, 1.5);
}

TEST_F(LefImportCallbackTest, RequiresAtLeastThreePointsInViaPolygon)
{
  ASSERT_NO_FATAL_FAILURE(readEmptyTechnology());
  ASSERT_NE(lefCallbacks->ViaCbk, nullptr);
  const auto addPolygon = [](lefiVia& via, bool triangle) {
    via.setName("V12", 0);
    via.addLayer("M1");
    lefiGeometries geometry;
    geometry.startList(0, 0);
    geometry.addToList(1, 0);
    if (triangle) {
      geometry.addToList(0, 1);
    }
    geometry.addPolygon();
    via.addPolyToLayer(0, &geometry);
    geometry.clearPolyItems();
    geometry.Init();
  };
  lefiVia invalid;
  addPolygon(invalid, false);
  expectRejected(lefCallbacks->ViaCbk, lefrViaCbkType, &invalid, "VIA POLYGON requires at least three points");
  const auto& vias = technology.state().objects.vias;
  EXPECT_TRUE(vias.empty());
  lefiVia valid;
  addPolygon(valid, true);
  ASSERT_EQ(lefCallbacks->ViaCbk(lefrViaCbkType, &valid, &parser), PARSE_OK);
  ASSERT_EQ(vias.size(), 1u);
  ASSERT_EQ(vias.front().layers.size(), 1u);
  const auto& polygons = vias.front().layers.front().polygons;
  ASSERT_EQ(polygons.size(), 1u);
  EXPECT_EQ(polygons.front().points, (std::vector<std::pair<double, double>>{{0, 0}, {1, 0}, {0, 1}}));
}

TEST(LefUnitsCallbackTest, RejectsMisdirectedAndMissingEventsBeforeMergingBothStores)
{
  test::TemporaryDirectory files;
  const std::array paths{files.write("units.lef", "VERSION 5.8 ;\nUNITS\n DATABASE MICRONS 1000 ;\nEND UNITS\nEND LIBRARY\n")};
  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  TechImport technology{tech};
  LefLibraryImportTiming timing;
  LibraryImport cells{tech, library, timing, false};
  static thread_local bool checked;
  checked = false;
  {
    std::scoped_lock lock(parserMutex());
    ASSERT_EQ(lefrInit(), 0);
    lefrSetVersionStrCbk([](lefrCallbackType_e, const char*, lefiUserData user_data) {
      auto& parser = *static_cast<ParserState*>(user_data);
      const auto callback = lefCallbacks->UnitsCbk;
      if (!callback || !parser.tech || !parser.library) return PARSE_ERROR;
      lefiUnits source;
      source.setDatabase("MICRONS", 2000);
      const auto reject = [&](lefrCallbackType_e type, lefiUnits* units) {
        ParserState attempt{.tech = parser.tech, .library = parser.library};
        EXPECT_EQ(callback(type, units, &attempt), PARSE_ERROR);
        ASSERT_TRUE(attempt.callback_failure);
        expectFailure([&] { std::rethrow_exception(attempt.callback_failure); }, "invalid SI2 UNITS callback");
        EXPECT_FALSE(parser.tech->units);
        EXPECT_FALSE(parser.library->declared_units);
      };
      reject(lefrUnspecifiedCbkType, &source);
      reject(lefrUnitsCbkType, nullptr);
      checked = true;
      return PARSE_OK;
    });
  }
  parseLefFiles(paths, &technology, &cells);
  EXPECT_TRUE(checked);
  ASSERT_TRUE(technology.state().units);
  EXPECT_EQ(technology.state().units->database_units_per_micron, 1000);
  EXPECT_EQ(cells.state().declared_units, 1000);
}

TEST_F(LefImportCallbackTest, RejectsInvalidUnitMagnitudesBeforeMergingEitherStore)
{
  lefiUnits source;
  for (const auto invalid : {kNan, -1.0, 0.5, 2147483648.0}) {
    expectFailure([&] { LibraryImport::readUnits(cells.state(), invalid); }, "LEF DATABASE MICRONS must be a positive integer");
    EXPECT_FALSE(cells.state().declared_units);
  }
  source.setTime(kNan);
  expectFailure([&] { TechImport::readUnits(technology.state(), source, 1000); }, "LEF TIME NANOSECONDS must be positive");
  EXPECT_FALSE(technology.state().units);
  source.setTime(10);
  TechImport::readUnits(technology.state(), source, 1000);
  LibraryImport::readUnits(cells.state(), 1000);
  ASSERT_TRUE(technology.state().units);
  EXPECT_EQ(technology.state().units->nanoseconds, 10);
  EXPECT_EQ(technology.state().units->database_units_per_micron, cells.state().declared_units);
}

TEST_F(LefImportCallbackTest, MapsUnknownRuleQualifiersToNoneAndRejectsUninitializedSpacingTable)
{
  lefiLayer layer;
  char unknown[] = "OTHER";
  layer.addMinstep(0.25);
  layer.addMinstepType(unknown);
  layer.addMinimumcut(2, 0.125);
  layer.addMinimumcutConnect(unknown);
  const auto staged = stageRoutingRules(layer);
  ASSERT_EQ(staged.min_step_rules.size(), 1u);
  EXPECT_EQ(staged.min_step_rules.front().type, TechRoutingMinStepType::kNone);
  ASSERT_EQ(staged.minimum_cut_rules.size(), 1u);
  EXPECT_EQ(staged.minimum_cut_rules.front().orient, TechRoutingMinimumCutOrient::kNone);
  layer.addSpacingTable();
  expectFailure([&] { (void) stageRoutingRules(layer); }, "unknown ROUTING SPACINGTABLE form");
}

}
}
