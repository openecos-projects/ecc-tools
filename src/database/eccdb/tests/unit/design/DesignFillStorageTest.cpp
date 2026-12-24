// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <cstdint>
#include <stdexcept>
#include <vector>

#include "DesignTestFixture.h"
#include "design/fill/model/FillComponents.h"

namespace eccdb {
namespace {

TEST_F(DesignStorageTest, ManagesRectangularLayerFills)
{
  tech.registry().get<TechLayerInfo>(layer.entity()).mask_count = 3;
  const auto id = design.fillStorage().createFill(DesignFill{.layer = layer,
                                                                  .flags = DesignFillFlag::kOpc | DesignFillFlag::kHasMask,
                                                                  .mask = 2,
                                                                  .geometry = {.rects = {Rect{0, 0, 10, 20}, Rect{30, 40, 50, 60}}}});

  ASSERT_TRUE(design.fillStorage().contains(id));
  EXPECT_EQ(design.fillStorage().fillCount(), 1u);
  EXPECT_EQ(design.fillStorage().fill(id).geometry.rects.size(), 2u);
  EXPECT_NE(design.fillStorage().fill(id).flags & DesignFillFlag::kOpc, 0u);

  design.fillStorage().updateFill(id, DesignFill{.layer = layer, .geometry = {.rects = {Rect{-10, -20, 10, 20}}}});
  EXPECT_EQ(design.fillStorage().fill(id).geometry.rects, (std::vector<Rect>{{-10, -20, 10, 20}}));

  EXPECT_THROW((void) design.fillStorage().createFill(
                   DesignFill{.layer = layer, .flags = DesignFillFlag::kHasMask, .mask = 4, .geometry = {.rects = {Rect{0, 0, 10, 10}}}}),
               std::invalid_argument);
  EXPECT_THROW((void) design.fillStorage().createFill(DesignFill{.layer = layer, .geometry = {.rects = {Rect{0, 0, 0, 10}}}}),
               std::invalid_argument);

  EXPECT_TRUE(design.fillStorage().destroyFill(id));
  EXPECT_FALSE(design.fillStorage().contains(id));
}

TEST_F(DesignStorageTest, LayerFillValidatesLayerMaskAndGeometryBeforeChangingTheExistingRecord)
{
  auto& fills = design.fillStorage();
  const PlanarGeometry geometry{.rects = {{0, 0, 4, 6}}};
  const auto id = fills.createFill({.layer = layer, .geometry = geometry});
  const auto epoch = design.designRegistry().geometryEpoch();
  const auto stale = tech.registry().create();
  tech.registry().destroy(stale);
  const auto reject = [&](DesignFill invalid) {
    EXPECT_THROW(fills.updateFill(id, invalid), std::invalid_argument);
    EXPECT_EQ(fills.fill(id).geometry.rects, geometry.rects);
    EXPECT_EQ(fills.fill(id).source_order, 0u);
    EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  };
  for (const auto bad : {TechLayerId{}, TechLayerId{stale}, TechLayerId{tech_via.entity()}}) {
    SCOPED_TRACE(bad.packed());
    reject({.layer = bad, .geometry = geometry});
  }
  reject({.layer = layer, .flags = 1u << 31, .geometry = geometry});
  reject({.layer = layer, .flags = DesignFillFlag::kHasMask, .geometry = geometry});
  reject({.layer = layer, .mask = 2, .geometry = geometry});
  reject({.layer = layer});
  reject({.layer = layer, .geometry = geometry, .origins = {{1, 1}}});
  reject({.layer = layer, .geometry = {.polygons = {{.points = {{0, 0}, {2, 0}}}}}});
  const auto net = design.netlistStorage().createNet({.name = "not_a_fill"});
  EXPECT_FALSE(fills.contains(DesignFillId{net.entity()}));
  EXPECT_THROW((void) fills.fill(DesignFillId{net.entity()}), std::out_of_range);
  ASSERT_TRUE(fills.destroyFill(id));
  EXPECT_FALSE(fills.destroyFill(id));
  EXPECT_THROW(fills.updateFill(id, {}), std::out_of_range);
}

TEST_F(DesignStorageTest, ViaFillRequiresExclusiveLiveReferenceOriginsAndThreeDigitMask)
{
  auto& fills = design.fillStorage();
  auto& routing = design.routingStorage();
  const auto local = routing.createVia({.name = "FILL", .rectangles = {{layer, {-3, -3, 3, 3}}}});
  const auto reject = [&](DesignFill invalid) {
    EXPECT_THROW((void) fills.createFill(invalid), std::invalid_argument);
    EXPECT_EQ(fills.fillCount(), 0u);
  };
  reject({.layer = layer, .tech_via = tech_via, .origins = {{1, 1}}});
  reject({.geometry = {.rects = {{0, 0, 4, 6}}}, .tech_via = tech_via, .origins = {{1, 1}}});
  reject({.design_via = local});
  reject({.flags = DesignFillFlag::kHasMask, .mask = 1000, .tech_via = tech_via, .origins = {{1, 1}}});
  reject({.tech_via = tech_via, .design_via = local, .origins = {{1, 1}}});
  reject({.tech_via = TechViaMasterId{layer.entity()}, .origins = {{1, 1}}});
  const auto id = fills.createFill({.flags = DesignFillFlag::kHasMask, .mask = 999, .design_via = local,
                                    .origins = {{10, 20}, {30, 40}}});
  EXPECT_EQ(fills.fill(id).mask, 999u);
  EXPECT_EQ(fills.fill(id).origins.size(), 2u);
  EXPECT_FALSE(routing.destroyVia(local));
  fills.updateFill(id, {.tech_via = tech_via, .origins = {{10, 20}}, .source_order = 9});
  EXPECT_EQ(fills.fill(id).source_order, 0u);
  EXPECT_TRUE(routing.destroyVia(local));
  EXPECT_THROW(fills.updateFill(id, {.design_via = local, .origins = {{1, 1}}}), std::invalid_argument);
  EXPECT_EQ(fills.fill(id).tech_via, tech_via);
}

void rejectFillCreation()
{
  throw std::runtime_error("injected fill construction failure");
}

TEST_F(DesignStorageTest, FillSourceOrderSurvivesFailedConstructionAndRejectsDuplicatesAndExhaustion)
{
  auto& registry = design.designRegistry().registry();
  auto& fills = design.fillStorage();
  const DesignFill value{.layer = layer, .geometry = {.rects = {{0, 0, 2, 3}}}};
  const auto first = fills.createFill(value);
  const auto epoch = design.designRegistry().geometryEpoch();
  const auto live = registry.storage<DesignEntity>().free_list();
  {
    entt::scoped_connection failure{registry.on_construct<DesignFill>().connect<&rejectFillCreation>()};
    EXPECT_THROW((void) fills.createFill(value), std::runtime_error);
  }
  EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  const auto second = fills.createFill(value);
  EXPECT_EQ(fills.fill(second).source_order, 1u);
  auto& order = registry.get<DesignFill>(first.entity()).source_order;
  order = 1;
  EXPECT_THROW(fills.validateRestoredState(), std::invalid_argument);
  order = UINT64_MAX;
  EXPECT_THROW(fills.validateRestoredState(), std::invalid_argument);
  EXPECT_THROW(fills.rebuildSourceOrder(), std::overflow_error);
  order = UINT64_MAX - 1;
  fills.validateRestoredState();
  fills.rebuildSourceOrder();
  EXPECT_THROW((void) fills.createFill(value), std::overflow_error);
  EXPECT_EQ(fills.fills(), (std::vector<DesignFillId>{second, first}));
  order = 12;
  fills.rebuildSourceOrder();
  const auto third = fills.createFill(value);
  EXPECT_EQ(fills.fill(third).source_order, 13u);
  EXPECT_EQ(fills.fills(), (std::vector<DesignFillId>{second, first, third}));
}

TEST_F(DesignStorageTest, StoresMustJoinComponentPinOnRegularNet)
{
  const auto first = design.netlistStorage().createInstance(createInstance("u1"));
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "__mustjoin_test", .flags = DesignNetFlag::kMustJoin});
  const auto pin = design.netlistStorage().findInstanceTerm(first, output_term);
  design.netlistStorage().connect(pin, net);
  ASSERT_EQ(design.netlistStorage().instanceTerms(net).size(), 1u);
  EXPECT_EQ(design.netlistStorage().instanceTerms(net).front(), pin);
  EXPECT_EQ(design.netlistStorage().instanceTerm(pin).net, net);

  EXPECT_THROW(
      (void) design.netlistStorage().createSpecialNet(DesignNet{.name = "invalid_special_mustjoin", .flags = DesignNetFlag::kMustJoin}),
      std::invalid_argument);
}

}  // namespace
}  // namespace eccdb
