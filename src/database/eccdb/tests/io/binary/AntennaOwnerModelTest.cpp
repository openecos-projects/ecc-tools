// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>

#include "antenna/AntennaService.h"
#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "tech/TechStore.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace eccdb {
namespace {

AntennaModel makeModel(std::string oxide, double value)
{
  AntennaModel model;
  model.oxide = std::move(oxide);
  model.flags = AntennaModelFlag::kHasValues;
  model.values.push_back(AntennaValue{.metric = AntennaMetric::kGateArea, .value = value});
  return model;
}

const AntennaValue* findValue(const AntennaModel& model, AntennaMetric metric)
{
  const auto found = std::find_if(model.values.begin(), model.values.end(), [metric](const AntennaValue& value) {
    return value.metric == metric;
  });
  return found == model.values.end() ? nullptr : &*found;
}

class AntennaServiceTest : public ::testing::Test
{
 protected:
  TechStore technology;
  LibraryStore library{technology.techRegistry()};
  DesignStore design{technology.techRegistry(), library.libraryRegistry()};
  DatabaseContext context{design, &technology, &library};
  AntennaService service{context};
  const TechLayerId layer{technology.createRoutingLayer({.name = "M1"}, {}).entity()};
  const LibraryCellMasterId master = library.cellMasterStorage().createCellMaster({.name = "CELL"});
  const LibraryMasterTermId pin = library.masterTermStorage().createMasterTerm(master, {.name = "A"});
  const DesignBlockTermId port = design.netlistStorage().createBlockTerm({.name = "IN"});
};

TEST_F(AntennaServiceTest, AbsentOwnersAndMismatchedEntityKindsCannotCreateComponentsOrNotify)
{
  const auto revision = context.revision();
  AntennaService design_only{design};
  AntennaService tech_only{technology};
  EXPECT_EQ(design_only.masterTermAntenna(pin), nullptr);
  EXPECT_EQ(design_only.layerAntenna(layer), nullptr);
  EXPECT_EQ(tech_only.blockTermAntenna(port), nullptr);
  EXPECT_THROW(design_only.setMasterTermAntenna(pin, {}), std::invalid_argument);
  EXPECT_THROW(design_only.setLayerAntenna(layer, {}), std::invalid_argument);
  EXPECT_THROW(tech_only.setBlockTermAntenna(port, {}), std::invalid_argument);

  const LibraryMasterTermId wrong_pin{master.entity()};
  const DesignBlockTermId wrong_port{design.netlistStorage().createNet({.name = "wire"}).entity()};
  EXPECT_EQ(service.masterTermAntennaModel(wrong_pin, ""), nullptr);
  EXPECT_EQ(service.layerAntennaModel({}, ""), nullptr);
  EXPECT_EQ(service.blockTermAntennaModel(wrong_port, ""), nullptr);
  EXPECT_THROW(service.setMasterTermAntennaModel(wrong_pin, {}), std::invalid_argument);
  EXPECT_THROW(service.setLayerAntennaModel({}, {}), std::invalid_argument);
  EXPECT_THROW(service.setBlockTermAntennaModel(wrong_port, {}), std::invalid_argument);
  EXPECT_FALSE(service.clearMasterTermAntennaModel(wrong_pin, ""));
  EXPECT_FALSE(service.clearLayerAntennaModel({}, ""));
  EXPECT_FALSE(service.clearBlockTermAntennaModel(wrong_port, ""));
  service.clearMasterTermAntenna(wrong_pin);
  service.clearLayerAntenna({});
  service.clearBlockTermAntenna(wrong_port);
  EXPECT_EQ(context.revision(), revision);
}

TEST_F(AntennaServiceTest, ReadOnlyViewsCanInspectButCannotReplaceOrClearLiveModels)
{
  service.setLayerAntennaModel(layer, makeModel("", 1.0));
  service.setMasterTermAntennaModel(pin, makeModel("", 2.0));
  service.setBlockTermAntennaModel(port, makeModel("", 3.0));
  AntennaService tech_reader{std::as_const(technology)};
  AntennaService library_reader{std::as_const(library)};
  AntennaService design_reader{std::as_const(design)};
  EXPECT_THROW(tech_reader.setLayerAntenna(layer, {}), std::invalid_argument);
  EXPECT_THROW(library_reader.setMasterTermAntenna(pin, {}), std::invalid_argument);
  EXPECT_THROW(design_reader.setBlockTermAntenna(port, {}), std::invalid_argument);
  EXPECT_FALSE(tech_reader.clearLayerAntennaModel(layer, "OXIDE1"));
  EXPECT_FALSE(library_reader.clearMasterTermAntennaModel(pin, "OXIDE1"));
  EXPECT_FALSE(design_reader.clearBlockTermAntennaModel(port, "OXIDE1"));
  tech_reader.clearLayerAntenna(layer);
  library_reader.clearMasterTermAntenna(pin);
  design_reader.clearBlockTermAntenna(port);
  const auto* routing_model = tech_reader.layerAntennaModel(layer, "OXIDE1");
  const auto* pin_model = library_reader.masterTermAntennaModel(pin, "OXIDE1");
  const auto* port_model = design_reader.blockTermAntennaModel(port, "OXIDE1");
  ASSERT_NE(routing_model, nullptr);
  ASSERT_NE(pin_model, nullptr);
  ASSERT_NE(port_model, nullptr);
  ASSERT_EQ(routing_model->values.size(), 1u);
  ASSERT_EQ(pin_model->values.size(), 1u);
  ASSERT_EQ(port_model->values.size(), 1u);
  EXPECT_DOUBLE_EQ(routing_model->values.front().value, 1.0);
  EXPECT_DOUBLE_EQ(pin_model->values.front().value, 2.0);
  EXPECT_DOUBLE_EQ(port_model->values.front().value, 3.0);
}

TEST_F(AntennaServiceTest, ClearingOxidesAndOwnersPublishesOnlySuccessfulRemovals)
{
  struct Observer final : DatabaseObserver {
    unsigned changes = 0;
    bool only_antenna = true;
    void afterChange(const DatabaseChange& change) noexcept override
    {
      ++changes;
      only_antenna &= change.domains == DatabaseChangeDomain::kAntenna;
    }
  } observer;
  context.addObserver(observer);
  const auto revision = context.revision();
  EXPECT_FALSE(service.clearLayerAntennaModel(layer, ""));
  EXPECT_FALSE(service.clearMasterTermAntennaModel(pin, ""));
  EXPECT_FALSE(service.clearBlockTermAntennaModel(port, ""));
  EXPECT_EQ(context.revision(), revision);
  service.setLayerAntenna(layer, {.models = {makeModel("OXIDE1", 1.0)}});
  service.setMasterTermAntennaModel(pin, makeModel("OXIDE1", 2.0));
  service.setBlockTermAntennaModel(port, makeModel("OXIDE1", 3.0));
  EXPECT_FALSE(service.clearLayerAntennaModel(layer, "OXIDE2"));
  EXPECT_FALSE(service.clearMasterTermAntennaModel(pin, "OXIDE2"));
  EXPECT_FALSE(service.clearBlockTermAntennaModel(port, "OXIDE2"));
  EXPECT_EQ(context.revision(), revision + 3);
  EXPECT_TRUE(service.clearLayerAntennaModel(layer, ""));
  EXPECT_TRUE(service.clearMasterTermAntennaModel(pin, ""));
  EXPECT_TRUE(service.clearBlockTermAntennaModel(port, ""));
  ASSERT_NE(service.layerAntenna(layer), nullptr);
  ASSERT_NE(service.masterTermAntenna(pin), nullptr);
  ASSERT_NE(service.blockTermAntenna(port), nullptr);
  EXPECT_EQ(service.layerAntenna(layer)->flags, 0u);
  EXPECT_EQ(service.masterTermAntenna(pin)->flags, 0u);
  EXPECT_EQ(service.blockTermAntenna(port)->flags, 0u);
  service.clearLayerAntenna(layer);
  service.clearMasterTermAntenna(pin);
  service.clearBlockTermAntenna(port);
  EXPECT_EQ(service.layerAntenna(layer), nullptr);
  EXPECT_EQ(service.masterTermAntenna(pin), nullptr);
  EXPECT_EQ(service.blockTermAntenna(port), nullptr);
  EXPECT_EQ(context.revision(), revision + 9);
  EXPECT_EQ(observer.changes, 9u);
  EXPECT_TRUE(observer.only_antenna);
  context.removeObserver(observer);
}

TEST_F(AntennaServiceTest, OwnerMetricsKeepDifferentLayersAndSurviveRemovalOfTheLastOxide)
{
  const AntennaValue gate{.metric = AntennaMetric::kGateArea, .value = 1.0};
  const AntennaValue diff{.metric = AntennaMetric::kDiffArea, .value = 2.0};
  const AntennaValue update{.metric = AntennaMetric::kGateArea, .value = 3.0};
  const AntennaLayerValue lower{.metric = AntennaMetric::kGateArea, .layer = "M1", .value = 4.0};
  const AntennaLayerValue upper{.metric = AntennaMetric::kGateArea, .layer = "M2", .value = 5.0};
  const AntennaLayerValue other{.metric = AntennaMetric::kDiffArea, .layer = "M1", .value = 6.0};
  const AntennaLayerValue replacement{.metric = AntennaMetric::kGateArea, .layer = "M1", .value = 7.0};
  DesignBlockTermAntenna payload;
  payload.values = {gate, diff, update};
  payload.layer_values = {lower, upper, other, replacement};
  payload.models = {makeModel("", 8.0)};
  service.setBlockTermAntenna(port, payload);
  EXPECT_TRUE(service.clearBlockTermAntennaModel(port, "OXIDE1"));
  const auto* stored = service.blockTermAntenna(port);
  ASSERT_NE(stored, nullptr);
  EXPECT_EQ(stored->flags, DesignBlockTermAntennaFlag::kHasValues | DesignBlockTermAntennaFlag::kHasLayerValues);
  ASSERT_EQ(stored->values.size(), 2u);
  EXPECT_DOUBLE_EQ(stored->values.front().value, 3.0);
  EXPECT_DOUBLE_EQ(stored->values.back().value, 2.0);
  ASSERT_EQ(stored->layer_values.size(), 3u);
  EXPECT_DOUBLE_EQ(stored->layer_values[0].value, 7.0);
  EXPECT_DOUBLE_EQ(stored->layer_values[1].value, 5.0);
  EXPECT_DOUBLE_EQ(stored->layer_values[2].value, 6.0);
  LibraryMasterTermAntenna master_value;
  master_value.values = payload.values;
  master_value.layer_values = payload.layer_values;
  service.setMasterTermAntenna(pin, master_value);
  const auto* term = service.masterTermAntenna(pin);
  ASSERT_NE(term, nullptr);
  EXPECT_EQ(term->flags, LibraryMasterTermAntennaFlag::kHasValues | LibraryMasterTermAntennaFlag::kHasLayerValues);
  EXPECT_EQ(term->values.size(), 2u);
  EXPECT_EQ(term->layer_values.size(), 3u);
}

TEST_F(AntennaServiceTest, MergedOxideNormalizesLayerAndCurveKeysAndRecomputesBooleanFlag)
{
  auto first = makeModel("", 1.0);
  first.layer_values = {{.metric = AntennaMetric::kMaxAreaCar, .layer = "M1", .value = 2.0}};
  first.pwls = {{.metric = AntennaMetric::kDiffAreaRatioPwl, .points = {{0, 1}, {1, 2}}}};
  AntennaModel fragment{.oxide = "OXIDE1"};
  fragment.values = {{.metric = AntennaMetric::kCumRoutingPlusCut, .flags = AntennaValueFlag::kBoolean, .value = 1.0}};
  fragment.layer_values = {{.metric = AntennaMetric::kMaxAreaCar, .layer = "M2", .value = 3.0},
                           {.metric = AntennaMetric::kMaxAreaCar, .layer = "M1", .value = 4.0}};
  fragment.pwls = {{.metric = AntennaMetric::kCumDiffAreaRatioPwl, .points = {{0, 2}, {1, 3}}},
                   {.metric = AntennaMetric::kDiffAreaRatioPwl, .points = {{0, 4}, {1, 5}}}};
  service.setBlockTermAntenna(port, {.models = {first, fragment}});
  const auto* model = service.blockTermAntennaModel(port, "");
  ASSERT_NE(model, nullptr);
  EXPECT_EQ(model->flags, AntennaModelFlag::kHasValues | AntennaModelFlag::kHasLayerValues | AntennaModelFlag::kHasPwls
                              | AntennaModelFlag::kHasBooleanValues);
  ASSERT_EQ(model->layer_values.size(), 2u);
  EXPECT_DOUBLE_EQ(model->layer_values[0].value, 4.0);
  EXPECT_DOUBLE_EQ(model->layer_values[1].value, 3.0);
  ASSERT_EQ(model->pwls.size(), 2u);
  ASSERT_EQ(model->pwls[0].points.size(), 2u);
  EXPECT_DOUBLE_EQ(model->pwls[0].points.back().y, 5.0);
  EXPECT_EQ(model->pwls[1].metric, AntennaMetric::kCumDiffAreaRatioPwl);
  first.flags = model->flags;
  first.values.push_back({.metric = AntennaMetric::kGateArea, .value = 7.0});
  first.layer_values.push_back(fragment.layer_values.back());
  first.pwls.push_back(fragment.pwls.back());
  service.setBlockTermAntennaModel(port, first);
  const auto* replaced = service.blockTermAntennaModel(port, "OXIDE1");
  ASSERT_NE(replaced, nullptr);
  EXPECT_EQ(replaced->flags & AntennaModelFlag::kHasBooleanValues, 0u);
  ASSERT_EQ(replaced->values.size(), 1u);
  EXPECT_DOUBLE_EQ(replaced->values.front().value, 7.0);
  EXPECT_EQ(replaced->layer_values.size(), 1u);
  EXPECT_EQ(replaced->pwls.size(), 1u);
}

TEST(AntennaOwnerModelTest, ReplacesOneMasterTermOxideSlotAndKeepsOtherOxides)
{
  TechStore technology;
  LibraryStore library(technology.techRegistry());
  const auto master = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "CELL"});
  const auto term = library.masterTermStorage().createMasterTerm(master, LibraryMasterTerm{.name = "A"});
  AntennaService service(library);

  service.setMasterTermAntennaModel(term, makeModel("", 1.0));
  ASSERT_NE(service.masterTermAntennaModel(term, "OXIDE1"), nullptr);
  EXPECT_DOUBLE_EQ(service.masterTermAntennaModel(term, "OXIDE1")->values.front().value, 1.0);

  // The explicit and implicit default spellings address the same OpenDB-style slot.
  service.setMasterTermAntennaModel(term, makeModel("OXIDE1", 2.0));
  const auto* antenna = service.masterTermAntenna(term);
  ASSERT_NE(antenna, nullptr);
  ASSERT_EQ(antenna->models.size(), 1u);
  EXPECT_DOUBLE_EQ(service.masterTermAntennaModel(term, "")->values.front().value, 2.0);

  service.setMasterTermAntennaModel(term, makeModel("OXIDE2", 3.0));
  ASSERT_EQ(service.masterTermAntenna(term)->models.size(), 2u);
  EXPECT_DOUBLE_EQ(service.masterTermAntennaModel(term, "OXIDE2")->values.front().value, 3.0);

  EXPECT_TRUE(service.clearMasterTermAntennaModel(term, ""));
  EXPECT_EQ(service.masterTermAntennaModel(term, "OXIDE1"), nullptr);
  ASSERT_NE(service.masterTermAntennaModel(term, "OXIDE2"), nullptr);
  EXPECT_FALSE(service.clearMasterTermAntennaModel(term, "OXIDE1"));
}

TEST(AntennaOwnerModelTest, NormalizesDuplicateModelsWhenReplacingWholeOwnerComponent)
{
  TechStore technology;
  LibraryStore library(technology.techRegistry());
  const auto master = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "CELL"});
  const auto term = library.masterTermStorage().createMasterTerm(master, LibraryMasterTerm{.name = "A"});

  auto first = makeModel("OXIDE1", 1.0);
  first.values.push_back(AntennaValue{.metric = AntennaMetric::kDiffArea, .value = 4.0});
  auto update = makeModel("", 9.0);
  LibraryMasterTermAntenna antenna;
  antenna.models = {std::move(first), std::move(update), makeModel("OXIDE2", 2.0)};
  AntennaService service(library);
  service.setMasterTermAntenna(term, std::move(antenna));

  const auto* stored = service.masterTermAntenna(term);
  ASSERT_NE(stored, nullptr);
  ASSERT_EQ(stored->models.size(), 2u);
  EXPECT_DOUBLE_EQ(service.masterTermAntennaModel(term, "OXIDE1")->values.front().value, 9.0);
  ASSERT_EQ(service.masterTermAntennaModel(term, "OXIDE1")->values.size(), 2u);
  EXPECT_DOUBLE_EQ(service.masterTermAntennaModel(term, "OXIDE1")->values[1].value, 4.0);
  EXPECT_DOUBLE_EQ(service.masterTermAntennaModel(term, "OXIDE2")->values.front().value, 2.0);
}

TEST(AntennaOwnerModelTest, MergesDifferentMetricsAndUsesLastDuplicateMetricValue)
{
  TechStore technology;
  LibraryStore library(technology.techRegistry());
  const auto master = library.cellMasterStorage().createCellMaster(LibraryCellMaster{.name = "CELL"});
  const auto term = library.masterTermStorage().createMasterTerm(master, LibraryMasterTerm{.name = "A"});

  // A legacy importer can emit the default model as an empty oxide string,
  // followed by an explicit OXIDE1 fragment.  The fragments describe one
  // logical owner slot and must be merged rather than replacing the entire
  // model: unrelated metrics must survive, while a repeated metric is
  // last-value-wins.
  AntennaModel legacy = makeModel("OXIDE1", 1.0);
  legacy.values.front().metric = AntennaMetric::kAreaRatio;
  AntennaModel duplicate = makeModel("", 9.0);
  duplicate.values.front().metric = AntennaMetric::kAreaRatio;
  duplicate.values.push_back(AntennaValue{.metric = AntennaMetric::kCumAreaRatio, .value = 3.0});

  LibraryMasterTermAntenna antenna;
  antenna.models = {std::move(legacy), std::move(duplicate)};
  AntennaService service(library);
  service.setMasterTermAntenna(term, std::move(antenna));

  const auto* stored = service.masterTermAntennaModel(term, "OXIDE1");
  ASSERT_NE(stored, nullptr);
  ASSERT_EQ(service.masterTermAntenna(term)->models.size(), 1u);

  const auto* area_ratio = findValue(*stored, AntennaMetric::kAreaRatio);
  const auto* cum_area_ratio = findValue(*stored, AntennaMetric::kCumAreaRatio);
  ASSERT_NE(area_ratio, nullptr);
  ASSERT_NE(cum_area_ratio, nullptr);
  EXPECT_DOUBLE_EQ(area_ratio->value, 9.0);
  EXPECT_DOUBLE_EQ(cum_area_ratio->value, 3.0);
}

TEST(AntennaOwnerModelTest, ReplacesOneTechLayerOxideSlot)
{
  TechStore technology;
  const auto layer = technology.createRoutingLayer(TechLayerInfo{.name = "M1"}, TechRoutingLayer{});
  AntennaService service(technology);

  service.setLayerAntennaModel(TechLayerId{layer.entity()}, makeModel("OXIDE1", 10.0));
  service.setLayerAntennaModel(TechLayerId{layer.entity()}, makeModel("OXIDE1", 20.0));
  service.setLayerAntennaModel(TechLayerId{layer.entity()}, makeModel("OXIDE2", 30.0));

  const auto* antenna = service.layerAntenna(TechLayerId{layer.entity()});
  ASSERT_NE(antenna, nullptr);
  ASSERT_EQ(antenna->models.size(), 2u);
  EXPECT_DOUBLE_EQ(service.layerAntennaModel(TechLayerId{layer.entity()}, "OXIDE1")->values.front().value, 20.0);
  EXPECT_DOUBLE_EQ(service.layerAntennaModel(TechLayerId{layer.entity()}, "OXIDE2")->values.front().value, 30.0);
  EXPECT_TRUE(service.clearLayerAntennaModel(TechLayerId{layer.entity()}, "OXIDE2"));
  EXPECT_EQ(service.layerAntennaModel(TechLayerId{layer.entity()}, "OXIDE2"), nullptr);
}

}  // namespace
}  // namespace eccdb
