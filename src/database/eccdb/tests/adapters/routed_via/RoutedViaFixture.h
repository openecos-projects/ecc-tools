// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <gtest/gtest.h>

#include "service/connectivity/ConnectivityService.h"
#include "service/context/DatabaseContext.h"
#include "service/routing/RoutingService.h"
#include "storage/design/DesignStore.h"
#include "storage/library/LibraryStore.h"
#include "storage/tech/TechStore.h"

namespace eccdb::test {

class RoutedViaFixture : public testing::Test
{
 protected:
  void addRoute(bool power, uint32_t rows, uint32_t columns)
  {
    using Layer = TechLayerId;
    const auto bottom = tech.createRoutingLayer({.name = "M1"}, {.direction = TechRoutingDirection::kHorizontal, .width = 40});
    const auto cut = tech.createCutLayer({.name = "V1"}, {.width = 10});
    const auto top = tech.createRoutingLayer({.name = "M2"}, {.direction = TechRoutingDirection::kVertical, .width = 40});
    design.globalStorage().setInfo({.name = "via_test", .database_units_per_micron = 1000});

    RoutingService routing(context);
    ConnectivityService connectivity(context);
    const auto via = routing.createVia({.name = "MULTICUT", .rectangles = {
        {Layer{bottom.entity()}, {-30, -8, 24, 15}},
        {Layer{cut.entity()}, {-20, -5, -10, 5}},
        {Layer{cut.entity()}, {10, -5, 20, 5}},
        {Layer{top.entity()}, {-25, -8, 24, 15}}}});
    const auto net = power ? connectivity.createNet({.name = "VDD", .use = DesignSignalUse::kPower}, true)
                           : connectivity.createNet({.name = "signal", .use = DesignSignalUse::kSignal});
    const auto wire = routing.createWire({.net = net});
    const auto attrs = power ? std::optional{DesignRouteShapeAttributes{.width = 40}} : std::nullopt;
    static_cast<void>(routing.createShape(wire, {.wire = wire, .layer = bottom,
        .flags = power ? DesignWirePathFlag::kHasWidth : 0, .geometry = DesignRouteVia{
        .origin = {.position = {100, 200}},
        .via = {.design_via = via, .orientation = DesignOrientation::kW, .flags = power ? DesignWireViaFlag::kHasArray : 0, .rows = rows, .columns = columns,
                .step_x = power ? 300 : 0, .step_y = power ? 400 : 0}}}, attrs));
  }

  DesignNetId addSpecialNetSourceGeometry()
  {
    auto& routing = design.routingStorage();
    const auto net = design.netlistStorage().findSpecialNet("VDD");
    const auto bottom = TechRoutingLayerId{tech.findLayer("M1").entity()};
    const auto top = TechRoutingLayerId{tech.findLayer("M2").entity()};
    static_cast<void>(routing.appendNetShape(net, DesignNetRectangle{
        .layer = bottom, .rectangle = {0, 0, 100, 20}, .route_status = DesignWireStatus::kFixed,
        .flags = DesignNetGeometryFlag::kHasMask, .mask = 1}));
    static_cast<void>(routing.appendNetShape(net, DesignNetPolygon{
        .layer = top, .points = {{2000, 0}, {2040, 0}, {2040, 20}, {2020, 20}, {2020, 60}, {2000, 60}}}));
    static_cast<void>(routing.appendNetShape(net, DesignNetVia{
        .design_via = routing.findVia("MULTICUT"), .origins = {{1000, 2000}, {1300, 2400}},
        .orientation = DesignOrientation::kW, .route_status = DesignWireStatus::kCover}));
    return net;
  }

  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  DesignStore design{tech.techRegistry(), library.libraryRegistry()};
  DatabaseContext context{tech, library, design};
};

}  // namespace eccdb::test
