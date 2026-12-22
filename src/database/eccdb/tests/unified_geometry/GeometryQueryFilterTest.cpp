// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "DesignTestFixture.h"
#include "DesignGeometrySpatialIndex.h"

namespace eccdb {
namespace {

TEST_F(DesignStorageTest, QueryRefsFiltersPlacedViaByItsExpandedPhysicalLayers)
{
  const auto m2_entity = tech.registry().create();
  tech.registry().emplace<TechLayerInfo>(m2_entity, TechLayerInfo{.name = "M2"});
  tech.registry().emplace<TechRoutingLayer>(m2_entity, TechRoutingLayer{});
  const TechRoutingLayerId m2{m2_entity};

  const auto net = design.netlistStorage().createNet(DesignNet{.name = "signal"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto definition = design.routingStorage().createVia(DesignVia{
      .name = "VIA1",
      .rectangles = {{.layer = layer, .rectangle = {-4, -4, 4, 4}}},
  });
  const auto placed = design.routingStorage().createShape(wire, DesignRouteShape{.layer = routing_layer,
      .geometry = DesignRouteVia{.origin = {.position = {100, 100}}, .via = {.design_via = definition}}});

  const DesignGeometrySpatialIndex index{design};
  std::size_t candidates = 0;
  GeometryQueryFilter filter;
  filter.layers = {m2.packed()};
  const auto unmatched = index.queryMatchingLayers({90, 90, 110, 110}, filter, candidates);
  EXPECT_EQ(candidates, 1u);
  EXPECT_TRUE(unmatched.empty());

  filter.layers = {routing_layer.packed()};
  const auto refs = index.queryMatchingLayers({90, 90, 110, 110}, filter, candidates);
  EXPECT_EQ(candidates, 1u);
  ASSERT_EQ(refs.size(), 1u);
  EXPECT_EQ(refs.front().packed(), placed.packed());
}

TEST_F(DesignStorageTest, QueryRefsKeepsLocalViaDefinitionValuesOutOfShapeIds)
{
  const auto definition = design.routingStorage().createVia(DesignVia{
      .name = "LOCAL",
      .rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}},
  });
  EXPECT_EQ(design.routingStorage().via(definition).rectangles.front().rectangle, (Rect{0, 0, 10, 10}));

  const DesignGeometrySpatialIndex index{design};
  std::size_t candidates = 0;
  GeometryQueryFilter broad;
  broad.kind_owner_masks = {{UINT32_MAX, UINT32_MAX}};
  EXPECT_TRUE(index.queryMatchingLayers({0, 0, 10, 10}, broad, candidates).empty());

  GeometryQueryFilter explicit_local;
  explicit_local.kind_owner_masks = {{
      uint32_t{1} << static_cast<uint32_t>(GeometryShapeKind::kRectangle),
      uint32_t{1} << static_cast<uint32_t>(GeometryOwnerDomain::kDesignVia),
  }};
  const auto refs = index.queryMatchingLayers({0, 0, 10, 10}, explicit_local, candidates);
  EXPECT_TRUE(refs.empty());
}

TEST_F(DesignStorageTest, HasShapesMatchesQueryRefsForPhysicalViaLayersAndLocalViaVisibility)
{
  const auto m2_entity = tech.registry().create();
  tech.registry().emplace<TechLayerInfo>(m2_entity, TechLayerInfo{.name = "M2"});
  tech.registry().emplace<TechRoutingLayer>(m2_entity, TechRoutingLayer{});
  const TechRoutingLayerId m2{m2_entity};

  const auto m3_entity = tech.registry().create();
  tech.registry().emplace<TechLayerInfo>(m3_entity, TechLayerInfo{.name = "M3"});
  tech.registry().emplace<TechRoutingLayer>(m3_entity, TechRoutingLayer{});
  const TechRoutingLayerId m3{m3_entity};

  const auto net = design.netlistStorage().createNet(DesignNet{.name = "signal"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  const auto definition = design.routingStorage().createVia(DesignVia{
      .name = "VIA12",
      .rectangles = {{.layer = layer, .rectangle = {-4, -4, 4, 4}},
                     {.layer = TechLayerId{m2.entity()}, .rectangle = {-60, -6, 6, 6}}},
  });
  static_cast<void>(design.routingStorage().createShape(
      wire, DesignRouteShape{.layer = routing_layer,
                             .geometry = DesignRouteVia{.origin = {.position = {100, 100}},
                                                        .via = {.design_via = definition},
                                                        .exit_layer = m2}}));

  const auto local_definition = design.routingStorage().createVia(DesignVia{
      .name = "LOCAL",
      .rectangles = {{.layer = layer, .rectangle = {0, 0, 10, 10}}},
  });

  const DesignGeometrySpatialIndex index{design};
  std::size_t candidates = 0;
  const auto expect_equivalent = [&](Rect box, const GeometryQueryFilter& filter) {
    EXPECT_EQ(index.anyMatchingLayers(box, filter), !index.queryMatchingLayers(box, filter, candidates).empty());
  };

  GeometryQueryFilter m1_filter;
  m1_filter.layer = routing_layer.packed();
  expect_equivalent({300, 300, 320, 320}, m1_filter);
  EXPECT_FALSE(index.anyMatchingLayers({300, 300, 320, 320}, m1_filter));
  expect_equivalent({90, 90, 110, 110}, m1_filter);
  EXPECT_TRUE(index.anyMatchingLayers({90, 90, 110, 110}, m1_filter));

  GeometryQueryFilter m2_filter;
  m2_filter.layer = m2.packed();
  expect_equivalent({90, 90, 110, 110}, m2_filter);
  EXPECT_TRUE(index.anyMatchingLayers({90, 90, 110, 110}, m2_filter));
  // Layer membership filters references. It does not clip their canonical
  // geometry bounds to the selected layer.
  const auto m1_union_bounds = index.queryMatchingLayers({40, 95, 50, 105}, m1_filter, candidates);
  ASSERT_EQ(m1_union_bounds.size(), 1u);
  EXPECT_EQ(index.bounds(m1_union_bounds.front())->ll_x, 40);
  EXPECT_TRUE(index.anyMatchingLayers({40, 95, 50, 105}, m1_filter));

  GeometryQueryFilter m3_filter;
  m3_filter.layer = m3.packed();
  expect_equivalent({90, 90, 110, 110}, m3_filter);
  EXPECT_FALSE(index.anyMatchingLayers({90, 90, 110, 110}, m3_filter));

  GeometryQueryFilter broad;
  broad.kind_owner_masks = {{UINT32_MAX, UINT32_MAX}};
  expect_equivalent({0, 0, 10, 10}, broad);
  EXPECT_FALSE(index.anyMatchingLayers({0, 0, 10, 10}, broad));

  GeometryQueryFilter explicit_local;
  explicit_local.owner = local_definition.packed();
  explicit_local.kind_owner_masks = {{
      uint32_t{1} << static_cast<uint32_t>(GeometryShapeKind::kRectangle),
      uint32_t{1} << static_cast<uint32_t>(GeometryOwnerDomain::kDesignVia),
  }};
  expect_equivalent({0, 0, 10, 10}, explicit_local);
  EXPECT_FALSE(index.anyMatchingLayers({0, 0, 10, 10}, explicit_local));
  const auto local_refs = index.queryMatchingLayers({0, 0, 10, 10}, explicit_local, candidates);
  EXPECT_TRUE(local_refs.empty());
}

TEST_F(DesignStorageTest, SpatialIndexQueryFirstStopsAfterOneAcceptedPredicate)
{
  const auto net = design.netlistStorage().createNet(DesignNet{.name = "signal"});
  const auto wire = design.routingStorage().createWire(DesignWire{.net = net});
  for (int index = 0; index < 16; ++index) {
    static_cast<void>(design.routingStorage().createShape(
        wire, DesignRouteShape{.layer = routing_layer,
                               .geometry = DesignRoutePatch{.anchor = {.position = {0, 0}}, .rectangle = {0, 0, 10, 10}}}));
  }

  std::size_t predicate_calls = 0;
  const auto first = DesignGeometrySpatialIndex{design}.queryFirst(
      {0, 0, 10, 10}, {}, [&](DesignRouteShapeId) {
        ++predicate_calls;
        return true;
      });
  EXPECT_TRUE(first.has_value());
  EXPECT_EQ(predicate_calls, 1u);
}

}  // namespace
}  // namespace eccdb
