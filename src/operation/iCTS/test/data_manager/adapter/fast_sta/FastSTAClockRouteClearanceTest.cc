// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "FastSTAClockWire.hh"
#include "Point.hh"
#include "data_manager/PhysicalFixture.hh"
#include "gtest/gtest.h"
#include "io/Wrapper.hh"
#include "routing/route_geometry/ClockRouteObstacles.hh"
#include "state/FastSTAClockState.hh"

namespace icts {
namespace {

using Direction = eccdb::LibraryMasterTermDirection;
using LayerDirection = eccdb::TechRoutingDirection;

auto makeBypassStack(test::PhysicalFixture& database, bool low_resistance_bypass) -> std::array<eccdb::TechRoutingLayerId, 3>
{
  std::array<eccdb::TechRoutingLayerId, 3> layers;
  const std::array names{"base", "cross", "bypass"};
  for (std::size_t i = 0; i < layers.size(); ++i) {
    eccdb::TechCutLayerId cut;
    if (i > 0) {
      cut = database.technology().createCutLayer({.name = "cut" + std::to_string(i)});
    }
    layers[i] = database.layer(names[i], {.direction = i == 1 ? LayerDirection::kHorizontal : LayerDirection::kVertical,
                                          .width = 4,
                                          .pitch_x = 10,
                                          .pitch_y = 10,
                                          .resistance = low_resistance_bypass ? (i == 2 ? 0.1 : 1.0) : 0.5,
                                          .capacitance = 0.01,
                                          .edge_capacitance = 0.01});
    EXPECT_TRUE(layers[i]);
    if (i > 0) {
      database.via(names[i], layers[i - 1], cut, layers[i], {-2, -2, 2, 2}, {-2, -2, 2, 2});
    }
  }
  return layers;
}

TEST(ClockRouteClearance, FixedRoutingMetalPreservesLazyPgPinsAndPortBoxes)
{
  test::PhysicalFixture db(100);
  const auto layer = db.layer("metal");
  ASSERT_TRUE(layer);
  const auto master = db.master("block", 40, 20, eccdb::LibraryCellMasterType::kBlock);
  using Use = eccdb::LibraryMasterTermUse;
  for (const auto& [name, use] : {std::pair{"supply", Use::kPower}, {"signal", Use::kSignal}, {"ground", Use::kGround}}) {
    ASSERT_TRUE(db.pin(master, name, Direction::kInput, layer, {1, 2, 9, 12}, use));
  }
  db.obs(master, layer, {{10, 4, 20, 8}});
  const auto fixed = db.place("fixed", master, 300, 400, eccdb::DesignPlacementStatus::kFixed, eccdb::DesignOrientation::kS);
  const auto signal_pin = db.nets().findInstanceTerm(fixed, "signal");
  const auto ground_pin = db.nets().findInstanceTerm(fixed, "ground");
  ASSERT_TRUE(signal_pin);
  ASSERT_TRUE(ground_pin);
  const auto signal_net = db.nets().createNet({.name = "signal_net", .use = eccdb::DesignSignalUse::kSignal});
  const auto ground_net = db.nets().createSpecialNet({.name = "ground_net", .use = eccdb::DesignSignalUse::kGround});
  db.nets().connect(signal_pin, signal_net);
  db.nets().connect(ground_pin, ground_net);
  // EccDB eagerly owns every terminal. A geometry query must neither
  // materialize a PG connection nor mutate the local port/OBS rectangles.
  const auto check_inputs = [&] {
    ASSERT_EQ(db.nets().instanceTerms(fixed).size(), 3U);
    const auto supply = db.nets().findInstanceTerm(fixed, "supply");
    ASSERT_TRUE(supply);
    EXPECT_FALSE(db.nets().instanceTerm(supply).net);
    EXPECT_FALSE(db.nets().specialNetForInstanceTerm(supply));
    EXPECT_EQ(db.nets().instanceTerm(signal_pin).net, signal_net);
    EXPECT_EQ(db.nets().specialNetForInstanceTerm(ground_pin), ground_net);
    for (const auto term : db.library().cellMasterStorage().cellMaster(master).terms) {
      const auto ports = db.library().masterPortStorage().masterPorts(term);
      ASSERT_EQ(ports.size(), 1U);
      EXPECT_EQ(db.library().masterPortStorage().boundingBox(ports.front()), (eccdb::Rect{1, 2, 9, 12}));
    }
    const auto& obs = db.library().cellMasterStorage().obs(master);
    ASSERT_EQ(obs.layer_clauses.size(), 1U);
    ASSERT_EQ(obs.layer_clauses.front().geometry.rects.size(), 1U);
    EXPECT_EQ(obs.layer_clauses.front().geometry.rects.front(), (eccdb::Rect{10, 4, 20, 8}));
  };
  ASSERT_NO_FATAL_FAILURE(check_inputs());
  Wrapper wrapper;
  wrapper.init(db.source());
  const auto metal = wrapper.queryPlacedPinRoutingMetal();
  if (!metal.has_value()) {
    FAIL() << "Placed routing metal unavailable";
  }
  const auto& pieces = *metal;
  ASSERT_EQ(pieces.size(), 4U);
  ASSERT_NO_FATAL_FAILURE(check_inputs());
  EXPECT_EQ(pieces[0].pin_name, "fixed/supply");
  EXPECT_TRUE(pieces[0].net_name.empty());
  EXPECT_EQ(pieces[1].pin_name, "fixed/signal");
  EXPECT_EQ(pieces[1].net_name, "signal_net");
  EXPECT_EQ(pieces[2].pin_name, "fixed/ground");
  EXPECT_EQ(pieces[2].net_name, "ground_net");
  EXPECT_TRUE(pieces[3].pin_name.empty());
  EXPECT_EQ(pieces[3].metal.rect, (ClockWireRect{320, 412, 330, 416}));

  for (std::size_t i = 0; i < 3; ++i) {
    const auto& piece = pieces[i];
    // S = R180 about the 40 x 20 master followed by the (300, 400) placement.
    EXPECT_EQ(piece.metal.rect, (ClockWireRect{331, 408, 339, 418}));
    EXPECT_EQ(piece.metal.layer_id, 0);
    EXPECT_EQ(piece.inst_name, "fixed");
    EXPECT_TRUE(piece.hard_obstacle);
  }
}

TEST(ClockRouteClearance, SharedLayeredTrunkIsLegalizedOnceAfterBranchMerge)
{
  ClockWireTechnology technology;
  technology.dbu_per_um = 100;
  technology.horizontal_layer = 0;
  technology.vertical_layer = 1;
  technology.layers.resize(2);
  for (std::size_t i = 0; i < technology.layers.size(); ++i) {
    auto& layer = technology.layers[i];
    layer.id = static_cast<int>(i);
    layer.horizontal = i == technology.horizontal_layer;
    layer.width_dbu = 4;
    layer.sheet_resistance_ohm = 1.0;
    layer.tracks.push_back({!layer.horizontal, 0, 10, {}});
  }
  technology.vias = {ClockWireVia{"joint", 1.0, {{-2, -2, 2, 2}}, {{-2, -2, 2, 2}}}};
  const auto fixed = ClockWirePhysicalIndex::create({});
  if (!fixed) {
    FAIL() << "Fixed metal index unavailable";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}},
                                   {"fork", {50, 0}, {}, {}, {}},
                                   {"sink_a", {50, 50}, {}, {{1, 1, {50, 50}}}, {}},
                                   {"sink_b", {50, -50}, {}, {{2, 1, {50, -50}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 0, false, {}, {}}, {1, 2, 1, false, {}, {}}, {1, 0, 0, false, {}, {}}, {1, 3, 1, false, {}, {}}};
  const auto failure = FastStaClockWire::assignPhysicalLayers(technology, *fixed, "clock", sites, wires, {});
  ASSERT_FALSE(failure) << failure.value_or("");
  ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));
  ASSERT_EQ(sites.size(), 4U);
  ASSERT_EQ(wires.size(), 3U);
  EXPECT_EQ(wires.front().from, 0U);
  EXPECT_EQ(wires.front().to, 1U);
  EXPECT_EQ(wires.front().layer, technology.horizontal_layer);
  EXPECT_EQ(sites[2].terminals.front().node, 1U);
  EXPECT_EQ(sites[3].terminals.front().node, 2U);
}

TEST(ClockRouteClearance, CoarseMacroDetourKeepsPhysicalTracksAndViaClearance)
{
  test::PhysicalFixture db(100);
  const auto make_layer = [&](const std::string& name, LayerDirection direction) {
    return db.layer(name, {.direction = direction, .width = 4, .pitch_x = 10, .pitch_y = 10, .resistance = 1.0, .capacitance = 0.01, .edge_capacitance = 0.01},
                    4);
  };
  const auto lower = make_layer("vertical", LayerDirection::kVertical);
  const auto cut = db.technology().createCutLayer({.name = "cut"});
  const auto upper = make_layer("horizontal", LayerDirection::kHorizontal);
  ASSERT_TRUE(lower && upper);
  db.via("joint", lower, cut, upper, {-12, -4, 12, 4}, {-2, -2, 2, 2}, 1.0, false);
  const auto macro = db.master("macro", 40, 100, eccdb::LibraryCellMasterType::kBlock);
  db.obs(macro, lower, {{0, 0, 40, 100}});
  const auto left = db.place("left", macro, 100, 100);
  const auto right = db.place("right", macro, 150, 100);
  Wrapper wrapper;
  wrapper.init(db.source());
  const auto technology = wrapper.queryClockWireTechnology(1, {1U, 2U});
  if (!technology) {
    FAIL() << "Clock routing technology unavailable";
  }
  auto keepouts = wrapper.queryClockRouteObstructions({1U, 2U});
  const ClockRouteObstacles coarse(std::move(keepouts.vertical_blocked), std::move(keepouts.horizontal_blocked), std::move(keepouts.via_blocked));
  EXPECT_FALSE(coarse.direct({140, 50}, {140, 250}));
  const auto route = coarse.route({140, 50}, {140, 250}, true, true);
  ASSERT_EQ(route.size(), 4U);
  const auto column = route[1].get_x();
  EXPECT_EQ(column, route[2].get_x());
  EXPECT_TRUE(column <= 90 || column >= 200);
  EXPECT_TRUE(FastStaClockWire::nearestTrack(technology->layers[0], true, column, column, column).has_value());

  // This column clears the wire spacing, but a via enclosure at
  // the Steiner junction would still touch the macro.
  EXPECT_TRUE(coarse.direct({90, 50}, {90, 250}));
  ASSERT_TRUE(coarse.contains({90, 150}));
  EXPECT_EQ(coarse.projectOutside({90, 150}), Point<int>(80, 150));
  EXPECT_FALSE(coarse.direct({145, 150}, {190, 260}));

  const auto metal = wrapper.queryPlacedPinRoutingMetal();
  if (!metal) {
    FAIL() << "Placed routing metal unavailable";
  }
  const auto fixed = ClockWirePhysicalIndex::create(*metal);
  if (!fixed) {
    FAIL() << "Fixed metal index unavailable";
  }
  std::vector<ClockWireSite> sites;
  sites.reserve(route.size());
  for (const auto& point : route) {
    sites.push_back(ClockWireSite{"route", {point.get_x(), point.get_y()}, {}, {}, {}});
  }
  sites.front().terminals.push_back({0, technology->horizontal_layer, sites.front().point});
  sites.back().terminals.push_back({1, technology->horizontal_layer, sites.back().point});
  const auto expected_layer = technology->vertical_layer;
  const auto snapped = sites;
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}, {1, 2, 0, false, {}, {}}, {2, 3, 1, false, {}, {}}};
  const auto failure = FastStaClockWire::assignPhysicalLayers(*technology, *fixed, "clock", sites, wires, {});
  ASSERT_FALSE(failure) << failure.value_or("");
  ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));
  ASSERT_EQ(sites.size(), snapped.size());
  ASSERT_EQ(wires.size(), 3U);
  for (std::size_t i = 0; i < sites.size(); ++i) {
    EXPECT_EQ(sites[i].point.x_dbu, snapped[i].point.x_dbu);
    EXPECT_EQ(sites[i].point.y_dbu, snapped[i].point.y_dbu);
  }
  EXPECT_EQ(wires[1].layer, expected_layer);

  // The soft placement margin leaves a routing channel between the two
  // hard macro outlines. Test the clearance on a track that clears the spacing and via footprint.
  auto update_halo = [&](eccdb::DesignInstanceId id, bool soft) {
    auto instance = db.nets().instance(id);
    instance.flags |= eccdb::DesignInstanceFlag::kHasHalo;
    instance.flags &= ~eccdb::DesignInstanceFlag::kHaloSoft;
    if (soft) {
      instance.flags |= eccdb::DesignInstanceFlag::kHaloSoft;
    }
    if (id == left) {
      instance.halo.right = 20;
    } else {
      instance.origin.x = 180;
      instance.halo.left = 20;
    }
    db.nets().updateInstance(id, instance);
  };
  for (const bool soft : {false, true}) {
    update_halo(left, soft);
    update_halo(right, soft);
    auto channel = wrapper.queryClockRouteObstructions({1U, 2U});
    const ClockRouteObstacles obstructed(std::move(channel.vertical_blocked), std::move(channel.horizontal_blocked), std::move(channel.via_blocked));
    const auto channel_route = obstructed.route({160, 60}, {160, 240}, true, true);
    ASSERT_FALSE(channel_route.empty());
    if (!soft) {
      EXPECT_FALSE(obstructed.direct({160, 60}, {160, 240}));
    } else {
      EXPECT_FALSE(obstructed.contains({160, 120}));
    }
  }
}

TEST(ClockRouteClearance, UpperBypassSharesMacroCapacityAndClearsSpecialNetMetal)
{
  test::PhysicalFixture db(100);
  const auto layers = makeBypassStack(db, true);
  const auto master = db.master("macro", 100, 100, eccdb::LibraryCellMasterType::kBlock);
  db.obs(master, layers[0], {{0, 0, 100, 100}});
  ASSERT_TRUE(db.place("open", master, 100, 100));
  ASSERT_TRUE(db.place("saturated", master, 300, 100));
  const auto power = db.nets().createSpecialNet({.name = "power", .use = eccdb::DesignSignalUse::kPower});
  for (const auto& [low, high] : {std::pair{146, 154}, std::pair{320, 390}}) {
    static_cast<void>(db.design().routingStorage().appendNetShape(power, eccdb::DesignNetRectangle{.layer = layers[2], .rectangle = {low, 80, high, 220}}));
  }
  // Three signal footprints demand 3 um, above the 2.6 um left by the wide stripe.
  const auto pad = db.master("terminal", 1, 1);
  for (const auto* name : {"first", "second", "third"}) {
    ASSERT_TRUE(db.library().masterTermStorage().createMasterTerm(pad, {.name = name, .direction = Direction::kInput}));
  }
  const auto from = db.place("300", pad, 300, 100);
  const auto to = db.place("400", pad, 400, 200);
  for (const auto* name : {"first", "second", "third"}) {
    const auto net = db.nets().createNet({.name = name, .use = eccdb::DesignSignalUse::kSignal});
    for (auto instance : {from, to}) {
      db.nets().connect(db.nets().findInstanceTerm(instance, name), net);
    }
  }
  Wrapper wrapper;
  wrapper.init(db.source());
  const auto technology = wrapper.queryClockWireTechnology(1, {1U, 2U});
  if (!technology) {
    FAIL() << "Clock routing technology unavailable";
  }
  const auto keepouts = wrapper.queryClockRouteObstructions({1U, 2U});
  const ClockRouteObstacles coarse(keepouts.vertical_blocked, keepouts.horizontal_blocked, keepouts.via_blocked);
  EXPECT_TRUE(coarse.direct({150, 50}, {150, 250}));
  EXPECT_FALSE(coarse.direct({310, 50}, {310, 250}));

  FastStaContext context;
  context.wrapper = &wrapper;
  FastStaNet clock;
  clock.setName("clock");
  for (const auto x : {150, 310}) {
    const int macro_x = x == 150 ? 100 : 300;
    std::vector<ClockWireSite> sites{{"start", {x, 50}, {}, {}, {}}, {"end", {x, 250}, {}, {}, {}}};
    std::vector<ClockWireLeg> wires{{0, 1, technology->vertical_layer, false, {}, {}}};
    const auto failure = FastStaClockWire::assignPhysicalLayers(context, clock, *technology, sites, wires);
    if (x == 150) {
      ASSERT_FALSE(failure) << failure.value_or("");
    }
    if (failure) {
      continue;
    }
    ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));
    const auto is_bypass = [&](const ClockWireLeg& wire) -> bool {
      const auto a = sites[wire.from].point;
      const auto b = sites[wire.to].point;
      return wire.layer == 2U && a.x_dbu == b.x_dbu && macro_x < a.x_dbu && a.x_dbu < macro_x + 100 && std::min(a.y_dbu, b.y_dbu) < 200
             && std::max(a.y_dbu, b.y_dbu) > 100;
    };
    EXPECT_EQ(std::ranges::any_of(wires, is_bypass), x == 150);
    for (const auto& wire : wires) {
      if (is_bypass(wire)) {
        const auto track = sites[wire.from].point.x_dbu;
        EXPECT_TRUE(track < 144 || track > 156);
      }
    }
  }
}

TEST(ClockRouteClearance, FixedClockBufferPinMetalRemainsObstacleForOtherClockNets)
{
  test::PhysicalFixture db(100);
  const auto layers = makeBypassStack(db, false);
  const auto buf = db.master("FIXED_CLK_BUF", 40, 40);
  ASSERT_TRUE(buf);
  ASSERT_TRUE(db.pin(buf, "A", Direction::kInput, layers[2], {14, 10, 26, 30}));
  ASSERT_TRUE(db.pin(buf, "Y", Direction::kOutput, layers[2], {28, 10, 34, 30}));
  const auto sink = db.master("FIXED_SINK", 20, 20);
  ASSERT_TRUE(sink);
  ASSERT_TRUE(db.pin(sink, "CLK", Direction::kInput, layers[2], {8, 8, 12, 12}));
  const auto fixed_buf = db.place("fixed_buf", buf, 130, 130, eccdb::DesignPlacementStatus::kFixed);
  const auto sink_inst = db.place("sink_inst", sink, 190, 140);
  ASSERT_TRUE(fixed_buf && sink_inst);
  const auto pin_a = db.nets().findInstanceTerm(fixed_buf, "A");
  const auto pin_y = db.nets().findInstanceTerm(fixed_buf, "Y");
  const auto pin_clk = db.nets().findInstanceTerm(sink_inst, "CLK");
  ASSERT_TRUE(pin_a && pin_y && pin_clk);
  const auto buf_in_net = db.nets().createNet({.name = "buf_in_net", .use = eccdb::DesignSignalUse::kClock});
  const auto buf_out_net = db.nets().createNet({.name = "buf_out_net", .use = eccdb::DesignSignalUse::kClock});
  db.nets().connect(pin_a, buf_in_net);
  db.nets().connect(pin_y, buf_out_net);
  db.nets().connect(pin_clk, buf_out_net);
  Wrapper wrapper;
  wrapper.init(db.source());
  const auto technology = wrapper.queryClockWireTechnology(1, {1U, 2U});
  if (!technology.has_value()) {
    FAIL() << "Clock routing technology unavailable";
  }

  const auto make_node = [](FastStaNodeKind kind, std::string name, std::string inst_name, const std::string& pin_name, std::string cell_master,
                            FastStaPoint location, std::optional<CellOrientation> orientation) -> FastStaNode {
    FastStaNode node;
    node.kind = kind;
    node.setName(std::move(name));
    node.setInstName(std::move(inst_name));
    node.setPinName(pin_name);
    node.setCellMaster(std::move(cell_master));
    node.location = location;
    node.physical_orientation = orientation;
    return node;
  };
  const auto make_net = [](std::string name, FastStaNodeId driver_id, std::vector<FastStaNodeId> load_ids) -> FastStaNet {
    FastStaNet net;
    net.setName(std::move(name));
    net.setDriver(driver_id);
    net.mutableLoads() = std::move(load_ids);
    net.domain = FastStaNetDomain::kClock;
    return net;
  };

  FastStaContext context;
  context.wrapper = &wrapper;
  context.nodes = {
      make_node(FastStaNodeKind::kSource, "clk_src", "", "clk_src", "", {100, 150}, std::nullopt),
      make_node(FastStaNodeKind::kBufferInput, "fixed_buf/A", "fixed_buf", "A", "FIXED_CLK_BUF", {150, 150}, CellOrientation::kN),
      make_node(FastStaNodeKind::kBufferOutput, "fixed_buf/Y", "fixed_buf", "Y", "FIXED_CLK_BUF", {161, 150}, CellOrientation::kN),
      make_node(FastStaNodeKind::kSink, "sink_inst/CLK", "sink_inst", "CLK", "FIXED_SINK", {200, 150}, CellOrientation::kN),
  };
  context.nets = {
      make_net("buf_in_net", 0U, {1U}),
      make_net("buf_out_net", 2U, {3U}),
  };

  FastStaNet other_clock;
  other_clock.setName("other_clock");
  std::vector<ClockWireSite> sites{{"start", {150, 50}, {}, {}, {}}, {"end", {150, 250}, {}, {}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, technology->vertical_layer, false, {}, {}}};
  const auto failure = FastStaClockWire::assignPhysicalLayers(context, other_clock, *technology, sites, wires);
  ASSERT_FALSE(failure) << failure.value_or("");
  ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));

  // Any vertical bypass segment crossing fixed_buf/A Y-span [140, 160] on layer 2 must clear [144, 156].
  bool crossed_pin_metal = false;
  for (const auto& wire : wires) {
    if (wire.layer != 2U) {
      continue;
    }
    const auto a = sites[wire.from].point;
    const auto b = sites[wire.to].point;
    if (a.x_dbu == b.x_dbu && std::min(a.y_dbu, b.y_dbu) < 160 && std::max(a.y_dbu, b.y_dbu) > 140 && a.x_dbu >= 144 && a.x_dbu <= 156) {
      crossed_pin_metal = true;
    }
  }
  EXPECT_FALSE(crossed_pin_metal);
}

TEST(ClockRouteClearance, NarrowOffTrackMacroPinExpandBuildsLayeredRcAndCapacitance)
{
  test::PhysicalFixture db(1000);
  db.design().globalStorage().setDieArea({.boundary = {{0, 0}, {10000, 10000}}});
  ASSERT_FALSE(db.design().globalStorage().dieArea().boundary.empty());
  std::array<eccdb::TechRoutingLayerId, 3> layers;
  const std::array names{"MET1", "MET2", "MET3"};
  for (std::size_t i = 0; i < layers.size(); ++i) {
    eccdb::TechCutLayerId cut;
    if (i > 0) {
      cut = db.technology().createCutLayer({.name = "cut" + std::to_string(i)});
    }
    layers[i] = db.layer(names[i], {.direction = i == 1 ? LayerDirection::kVertical : LayerDirection::kHorizontal,
                                    .width = i == 0 ? 90 : 100,
                                    .pitch_x = 200,
                                    .pitch_y = 200,
                                    .offset_x = 100,
                                    .offset_y = 100,
                                    .resistance = 0.1,
                                    .capacitance = 0.0001,
                                    .edge_capacitance = 0.00005});
    ASSERT_TRUE(layers[i]);
    if (i > 0) {
      const eccdb::Rect h{-85, -50, 85, 50};
      const eccdb::Rect v{-50, -85, 50, 85};
      db.via("VIA" + std::to_string(i), layers[i - 1], cut, layers[i], i == 1 ? h : v, i == 1 ? v : h, 2.5);
    }
  }

  const auto macro = db.master("NARROW_SRAM", 4000, 4000, eccdb::LibraryCellMasterType::kBlock);
  ASSERT_TRUE(macro);
  const auto clk_term = db.library().masterTermStorage().createMasterTerm(macro, {.name = "CLK", .direction = Direction::kInput});
  ASSERT_TRUE(clk_term);
  eccdb::LibraryMasterPort port;
  for (auto layer : layers) {
    // Local width 180 DBU centered at x=2380 (global 3380: off V-track 3300/3500).
    port.layer_clauses.push_back({.layer = eccdb::TechLayerId{layer.entity()}, .geometry = {.rects = {{2290, 0, 2470, 410}}}});
    db.obs(macro, layer, {{0, 0, 2240, 4000}, {2520, 0, 4000, 4000}, {2240, 460, 2520, 4000}});
  }
  ASSERT_TRUE(db.library().masterPortStorage().createMasterPort(clk_term, port));
  const auto driver = db.master("CLK_DRV", 400, 400);
  ASSERT_TRUE(driver);
  ASSERT_TRUE(db.pin(driver, "Y", Direction::kOutput, layers[1], {100, 100, 300, 300}));
  const auto macro_inst = db.place("u_sram", macro, 1000, 3200, eccdb::DesignPlacementStatus::kFixed);
  const auto drv_inst = db.place("u_drv", driver, 3100, 1900);
  ASSERT_TRUE(macro_inst && drv_inst);
  const auto clk_pin = db.nets().findInstanceTerm(macro_inst, "CLK");
  const auto drv_pin = db.nets().findInstanceTerm(drv_inst, "Y");
  ASSERT_TRUE(clk_pin && drv_pin);
  const auto clk_net = db.nets().createNet({.name = "clk_leaf", .use = eccdb::DesignSignalUse::kClock});
  db.nets().connect(drv_pin, clk_net);
  db.nets().connect(clk_pin, clk_net);
  Wrapper wrapper;
  wrapper.init(db.source());

  FastStaContext context;
  context.wrapper = &wrapper;
  context.dbu_per_um = 1000;
  context.routing_layer = 2;
  context.clock_layers = {2U, 3U};
  FastStaNode drv_node;
  drv_node.kind = FastStaNodeKind::kBufferOutput;
  drv_node.setName("u_drv/Y");
  drv_node.setInstName("u_drv");
  drv_node.setPinName("Y");
  drv_node.setCellMaster("CLK_DRV");
  drv_node.location = {3300, 2100};

  FastStaNode sram_node;
  sram_node.kind = FastStaNodeKind::kSink;
  sram_node.setName("u_sram/CLK");
  sram_node.setInstName("u_sram");
  sram_node.setPinName("CLK");
  sram_node.setCellMaster("NARROW_SRAM");
  sram_node.location = {3380, 3405};

  context.nodes = {drv_node, sram_node};

  FastStaNet net;
  net.setName("clk_leaf");
  net.domain = FastStaNetDomain::kClock;
  net.setDriver(0U);
  net.mutableLoads() = {1U};
  auto& parasitic = net.editParasitic();
  FastStaRcNode rc_drv;
  rc_drv.location = {3300, 2100};
  rc_drv.terminal_node_id = 0U;
  rc_drv.editDetails().terminals = {0U};
  FastStaRcNode rc_sram;
  rc_sram.location = {3380, 3405};
  rc_sram.terminal_node_id = 1U;
  rc_sram.editDetails().terminals = {1U};
  parasitic.rc_nodes = {rc_drv, rc_sram};
  parasitic.rc_edges = {{.from = 0U, .to = 1U, .resistance_ohm = 1.0}};
  parasitic.setRootRcNodeId(0U);
  context.nets.push_back(std::move(net));

  const auto failure = FastStaClockWire::expand(context, context.nets.front());
  ASSERT_FALSE(failure) << failure.value_or("");

  const auto& rc = context.nets.front().parasitic();
  ASSERT_FALSE(rc.rc_nodes.empty());
  EXPECT_EQ(rc.rc_edges.size(), rc.rc_nodes.size() - 1U);
  double total_r = 0.0;
  double total_edge_c = 0.0;
  bool found_off_track_vertical_stub = false;
  for (const auto& edge : rc.rc_edges) {
    total_r += edge.resistance_ohm;
    total_edge_c += edge.capacitance_pf;
    const auto& from = rc.rc_nodes.at(edge.from);
    const auto& to = rc.rc_nodes.at(edge.to);
    if (from.location.x_dbu == 3380 && to.location.x_dbu == 3380 && from.location.y_dbu != to.location.y_dbu) {
      found_off_track_vertical_stub = true;
      EXPECT_EQ(from.details().routing_layer, 1);
      EXPECT_EQ(to.details().routing_layer, 1);
      // 400 DBU vertical stub on MET2 (sheet R 0.1 ohm/sq, width 100 DBU) => 0.4 ohm.
      EXPECT_NEAR(edge.resistance_ohm, 0.4, 1e-12);
    }
  }
  EXPECT_TRUE(found_off_track_vertical_stub);
  // Total wire length = 400 (off-track stub) + 80 (horiz jog) + 1000 (vertical trunk) = 1480 DBU => 1.48 ohm, plus VIA1 (2.5 ohm).
  EXPECT_NEAR(total_r, 3.98, 1e-9);
  EXPECT_GT(total_edge_c, 0.0);
  double total_node_c = 0.0;
  for (const auto& node : rc.rc_nodes) {
    total_node_c += node.wire_cap_pf;
  }
  EXPECT_NEAR(total_node_c, total_edge_c, 1e-12);
}

}  // namespace
}  // namespace icts
