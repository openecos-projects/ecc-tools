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
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayerShape.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbObs.h"
#include "IdbPins.h"
#include "IdbSpecialNet.h"
#include "IdbSpecialWire.h"
#include "IdbTerm.h"
#include "IdbUnits.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "Point.hh"
#include "gtest/gtest.h"
#include "io/Wrapper.hh"
#include "routing/route_geometry/ClockRouteObstacles.hh"
#include "state/FastSTAClockState.hh"

namespace icts {
namespace {

TEST(ClockRouteClearance, FixedRoutingMetalPreservesLazyPgPinsAndPortBoxes)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster master;
  idb::IdbDesign design(&layout);
  auto* layer = layout.get_layers()->set_layer("metal", "ROUTING");
  ASSERT_NE(layer, nullptr);
  master.set_type(idb::CellMasterType::kBlock);
  master.set_width(40);
  master.set_height(20);
  auto* supply = master.add_term("supply");
  supply->set_type(idb::IdbConnectType::kPower);
  auto* signal = master.add_term("signal");
  auto* ground = master.add_term("ground");
  ground->set_type(idb::IdbConnectType::kGround);
  for (auto* term : {supply, signal, ground}) {
    auto* shape = term->add_port()->add_layer_shape();
    shape->set_layer(layer);
    shape->add_rect(1, 2, 9, 12);
  }
  auto* obstruction = master.add_obs()->add_obs_layer()->get_shape();
  obstruction->set_layer(layer);
  obstruction->add_rect(10, 4, 20, 8);

  auto* fixed = design.get_instance_list()->add_instance("fixed");
  fixed->set_cell_master(&master);
  fixed->set_status_fixed();
  fixed->set_orient(idb::IdbOrient::kS_R180, false);
  fixed->set_coodinate(300, 400);
  auto* signal_pin = fixed->find_existing_pin("signal");
  auto* ground_pin = fixed->get_pin_by_term("ground");
  ASSERT_NE(signal_pin, nullptr);
  ASSERT_NE(ground_pin, nullptr);
  signal_pin->set_net_name("signal_net");
  idb::IdbSpecialNet ground_net;
  ground_net.set_net_name("ground_net");
  ground_pin->set_special_net(&ground_net);
  ASSERT_EQ(fixed->get_existing_pin_list()->get_pin_num(), 2);

  Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  const auto metal = wrapper.queryPlacedPinRoutingMetal();
  if (!metal.has_value()) {
    FAIL() << "Placed routing metal unavailable";
  }
  const auto& pieces = *metal;
  ASSERT_EQ(pieces.size(), 4U);
  EXPECT_EQ(fixed->get_existing_pin_list()->get_pin_num(), 2);
  EXPECT_TRUE(signal_pin->cached_port_boxes().empty());
  EXPECT_TRUE(ground_pin->cached_port_boxes().empty());
  EXPECT_TRUE(fixed->cached_obs_boxes().empty());
  EXPECT_EQ(pieces[0].pin_name, "fixed/supply");
  EXPECT_TRUE(pieces[0].net_name.empty());
  EXPECT_EQ(pieces[1].pin_name, "fixed/signal");
  EXPECT_EQ(pieces[1].net_name, "signal_net");
  EXPECT_EQ(pieces[2].pin_name, "fixed/ground");
  EXPECT_EQ(pieces[2].net_name, "ground_net");
  EXPECT_TRUE(pieces[3].pin_name.empty());
  EXPECT_EQ(pieces[3].metal.rect, (ClockWireRect{320, 412, 330, 416}));

  const auto& pins = fixed->get_pin_list()->get_pin_list();
  ASSERT_EQ(pins.size(), 3U);
  for (std::size_t i = 0; i < pins.size(); ++i) {
    const auto& boxes = pins[i]->get_port_box_list();
    ASSERT_EQ(boxes.size(), 1U);
    auto* rect = boxes.front()->get_rect(0);
    const auto& piece = pieces[i];
    EXPECT_EQ(piece.metal.rect, (ClockWireRect{rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()}));
    EXPECT_EQ(piece.metal.layer_id, static_cast<unsigned char>(layer->get_id()));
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
  idb::IdbLayout layout;
  idb::IdbCellMaster macro;
  idb::IdbDesign design(&layout);
  layout.get_units()->set_microns_dbu(100);
  std::array<idb::IdbLayerRouting*, 2> layers{};
  for (std::size_t i = 0; i < layers.size(); ++i) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(i == 0U ? "vertical" : "horizontal", "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(i == 0U ? idb::IdbLayerDirection::kVertical : idb::IdbLayerDirection::kHorizontal);
    layer->set_width(4);
    layer->set_pitch({idb::IdbLayerOrientType::kBothXY, 10, 10});
    layer->set_offset({idb::IdbLayerOrientType::kBothXY, 0, 0});
    layer->set_resistance(1.0);
    layer->set_capacitance(0.01);
    layer->set_edge_capacitance(0.01);
    auto spacing = std::make_unique<idb::IdbLayerSpacing>();
    spacing->set_spacing_type(idb::IdbLayerSpacingType::kSpacingDefault);
    spacing->set_min_spacing(4);
    layer->get_spacing_list()->add_spacing(spacing.release());
    layout.get_layers()->add_routing_layer(layer);
    layers[i] = layer;
  }
  auto* via = layout.get_via_list()->add_via("joint")->get_instance();
  via->set_resistance(1.0);
  via->get_bottom_layer_shape()->set_layer(layers[0]);
  via->get_top_layer_shape()->set_layer(layers[1]);
  via->get_bottom_layer_shape()->add_rect(-12, -4, 12, 4);
  via->get_top_layer_shape()->add_rect(-2, -2, 2, 2);

  macro.set_type(idb::CellMasterType::kBlock);
  macro.set_width(40);
  macro.set_height(100);
  auto* obs = macro.add_obs()->add_obs_layer()->get_shape();
  obs->set_layer(layers[0]);
  obs->add_rect(0, 0, 40, 100);
  for (const auto& [name, x] : {std::pair{"left", 100}, std::pair{"right", 150}}) {
    auto* inst = design.get_instance_list()->add_instance(name);
    inst->set_cell_master(&macro);
    inst->set_orient(idb::IdbOrient::kN_R0, false);
    inst->set_status_placed();
    inst->set_coodinate(x, 100);
  }

  Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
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
  auto* left = design.get_instance_list()->find_instance("left");
  auto* right = design.get_instance_list()->find_instance("right");
  auto* left_halo = left->set_halo();
  auto* right_halo = right->set_halo();
  left_halo->set_extend_right(20);
  right_halo->set_extend_lef(20);
  right->set_coodinate(180, 100);
  for (const bool soft : {false, true}) {
    left_halo->set_soft(soft);
    right_halo->set_soft(soft);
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
  idb::IdbLayout layout;
  idb::IdbCellMaster master;
  idb::IdbDesign design(&layout);
  layout.get_units()->set_microns_dbu(100);
  std::array<idb::IdbLayerRouting*, 3> layers{};
  const std::array names{"base", "cross", "bypass"};
  for (std::size_t i = 0; i < layers.size(); ++i) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(names[i], "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(i == 1U ? idb::IdbLayerDirection::kHorizontal : idb::IdbLayerDirection::kVertical);
    layer->set_width(4);
    layer->set_pitch({idb::IdbLayerOrientType::kBothXY, 10, 10});
    layer->set_offset({idb::IdbLayerOrientType::kBothXY, 0, 0});
    layer->set_resistance(i == 2U ? 0.1 : 1.0);
    layer->set_capacitance(0.01);
    layer->set_edge_capacitance(0.01);
    layout.get_layers()->add_routing_layer(layer);
    layers[i] = layer;
    if (i > 0U) {
      auto* via = layout.get_via_list()->add_via(names[i])->get_instance();
      via->set_default(true);
      via->set_resistance(1.0);
      via->get_bottom_layer_shape()->set_layer(layers[i - 1U]);
      via->get_top_layer_shape()->set_layer(layer);
      via->get_bottom_layer_shape()->add_rect(-2, -2, 2, 2);
      via->get_top_layer_shape()->add_rect(-2, -2, 2, 2);
    }
  }
  master.set_type(idb::CellMasterType::kBlock);
  master.set_width(100);
  master.set_height(100);
  auto* obs = master.add_obs()->add_obs_layer()->get_shape();
  obs->set_layer(layers[0]);
  obs->add_rect(0, 0, 100, 100);
  for (const auto& [name, x] : {std::pair{"open", 100}, std::pair{"saturated", 300}}) {
    auto* inst = design.get_instance_list()->add_instance(name);
    inst->set_cell_master(&master);
    inst->set_orient(idb::IdbOrient::kN_R0, false);
    inst->set_status_placed();
    inst->set_coodinate(x, 100);
  }
  auto* power = design.get_special_net_list()->add_net("power")->get_wire_list()->add_wire();
  for (const auto& [low, high] : {std::pair{146, 154}, std::pair{320, 390}}) {
    auto* stripe = power->add_segment();
    stripe->set_layer(layers[2]);
    stripe->set_is_rect(true);
    stripe->set_delta_rect(low, 80, high, 220);
  }
  for (const int x : {300, 400}) {
    auto* terminal = design.get_instance_list()->add_instance(std::to_string(x));
    terminal->set_status_placed();
    terminal->set_coodinate(x, x == 300 ? 100 : 200, false);
  }
  // Three signal footprints demand 3 um, above the 2.6 um left by the wide stripe.
  for (const auto* name : {"first", "second", "third"}) {
    auto* net = design.get_net_list()->add_net(name, idb::IdbConnectType::kSignal);
    for (const auto* terminal : {"300", "400"}) {
      net->add_instance_pin(design.get_instance_list()->find_instance(terminal)->addPin(name));
    }
  }

  Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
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
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);
  layout.get_units()->set_microns_dbu(100);
  std::array<idb::IdbLayerRouting*, 3> layers{};
  const std::array names{"base", "cross", "bypass"};
  for (std::size_t i = 0; i < layers.size(); ++i) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(names[i], "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(i == 1U ? idb::IdbLayerDirection::kHorizontal : idb::IdbLayerDirection::kVertical);
    layer->set_width(4);
    layer->set_pitch({idb::IdbLayerOrientType::kBothXY, 10, 10});
    layer->set_offset({idb::IdbLayerOrientType::kBothXY, 0, 0});
    layer->set_resistance(0.5);
    layer->set_capacitance(0.01);
    layer->set_edge_capacitance(0.01);
    layout.get_layers()->add_routing_layer(layer);
    layers[i] = layer;
    if (i > 0U) {
      auto* via = layout.get_via_list()->add_via(names[i])->get_instance();
      via->set_default(true);
      via->set_resistance(1.0);
      via->get_bottom_layer_shape()->set_layer(layers[i - 1U]);
      via->get_top_layer_shape()->set_layer(layer);
      via->get_bottom_layer_shape()->add_rect(-2, -2, 2, 2);
      via->get_top_layer_shape()->add_rect(-2, -2, 2, 2);
    }
  }

  auto* buf_master = layout.get_cell_master_list()->set_cell_master("FIXED_CLK_BUF");
  ASSERT_NE(buf_master, nullptr);
  buf_master->set_type(idb::CellMasterType::kCore);
  buf_master->set_width(40);
  buf_master->set_height(40);
  auto* term_a = buf_master->add_term("A");
  ASSERT_NE(term_a, nullptr);
  term_a->set_direction(idb::IdbConnectDirection::kInput);
  auto* shape_a = term_a->add_port()->add_layer_shape();
  shape_a->set_layer(layers[2]);
  shape_a->add_rect(14, 10, 26, 30);
  auto* term_y = buf_master->add_term("Y");
  ASSERT_NE(term_y, nullptr);
  term_y->set_direction(idb::IdbConnectDirection::kOutput);
  auto* shape_y = term_y->add_port()->add_layer_shape();
  shape_y->set_layer(layers[2]);
  shape_y->add_rect(28, 10, 34, 30);

  auto* sink_master = layout.get_cell_master_list()->set_cell_master("FIXED_SINK");
  ASSERT_NE(sink_master, nullptr);
  sink_master->set_type(idb::CellMasterType::kCore);
  sink_master->set_width(20);
  sink_master->set_height(20);
  auto* term_clk = sink_master->add_term("CLK");
  ASSERT_NE(term_clk, nullptr);
  term_clk->set_direction(idb::IdbConnectDirection::kInput);
  auto* shape_clk = term_clk->add_port()->add_layer_shape();
  shape_clk->set_layer(layers[2]);
  shape_clk->add_rect(8, 8, 12, 12);

  auto* fixed_buf = design.get_instance_list()->add_instance("fixed_buf");
  ASSERT_NE(fixed_buf, nullptr);
  fixed_buf->set_cell_master(buf_master);
  ASSERT_TRUE(design.placeInstance("fixed_buf", 130, 130, idb::IdbOrient::kN_R0, idb::IdbPlacementStatus::kFixed));
  auto* sink_inst = design.get_instance_list()->add_instance("sink_inst");
  ASSERT_NE(sink_inst, nullptr);
  sink_inst->set_cell_master(sink_master);
  ASSERT_TRUE(design.placeInstance("sink_inst", 190, 140, idb::IdbOrient::kN_R0, idb::IdbPlacementStatus::kPlaced));
  auto* pin_a = fixed_buf->get_pin_list()->find_pin_by_term("A");
  auto* pin_y = fixed_buf->get_pin_list()->find_pin_by_term("Y");
  auto* pin_clk = sink_inst->get_pin_list()->find_pin_by_term("CLK");
  ASSERT_NE(pin_a, nullptr);
  ASSERT_NE(pin_y, nullptr);
  ASSERT_NE(pin_clk, nullptr);
  auto* buf_in_net = design.get_net_list()->add_net("buf_in_net", idb::IdbConnectType::kClock);
  auto* buf_out_net = design.get_net_list()->add_net("buf_out_net", idb::IdbConnectType::kClock);
  buf_in_net->add_instance_pin(pin_a);
  buf_out_net->add_instance_pin(pin_y);
  buf_out_net->add_instance_pin(pin_clk);

  Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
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
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);
  layout.get_units()->set_microns_dbu(1000);
  auto* die = layout.get_die();
  ASSERT_NE(die, nullptr);
  die->add_point(0, 0);
  die->add_point(10000, 10000);

  std::array<idb::IdbLayerRouting*, 3> layers{};
  const std::array names{"MET1", "MET2", "MET3"};
  for (std::size_t i = 0; i < layers.size(); ++i) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(names[i], "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(i == 1U ? idb::IdbLayerDirection::kVertical : idb::IdbLayerDirection::kHorizontal);
    layer->set_width(i == 0U ? 90 : 100);
    layer->set_pitch({idb::IdbLayerOrientType::kBothXY, 200, 200});
    layer->set_offset({idb::IdbLayerOrientType::kBothXY, 100, 100});
    layer->set_resistance(0.1);
    layer->set_capacitance(0.0001);
    layer->set_edge_capacitance(0.00005);
    layout.get_layers()->add_routing_layer(layer);
    layers[i] = layer;
    if (i > 0U) {
      auto* via = layout.get_via_list()->add_via(std::string("VIA") + std::to_string(i))->get_instance();
      via->set_default(true);
      via->set_resistance(2.5);
      via->get_bottom_layer_shape()->set_layer(layers[i - 1U]);
      via->get_top_layer_shape()->set_layer(layer);
      if (i == 1U) {
        via->get_bottom_layer_shape()->add_rect(-85, -50, 85, 50);
        via->get_top_layer_shape()->add_rect(-50, -85, 50, 85);
      } else {
        via->get_bottom_layer_shape()->add_rect(-50, -85, 50, 85);
        via->get_top_layer_shape()->add_rect(-85, -50, 85, 50);
      }
    }
  }

  auto* macro_master = layout.get_cell_master_list()->set_cell_master("NARROW_SRAM");
  ASSERT_NE(macro_master, nullptr);
  macro_master->set_type(idb::CellMasterType::kBlock);
  macro_master->set_width(4000);
  macro_master->set_height(4000);
  auto* clk_term = macro_master->add_term("CLK");
  ASSERT_NE(clk_term, nullptr);
  clk_term->set_direction(idb::IdbConnectDirection::kInput);
  clk_term->set_average_position(2380, 205);
  auto* clk_port = clk_term->add_port();
  for (auto* layer : layers) {
    auto* shape = clk_port->add_layer_shape();
    shape->set_layer(layer);
    // Local width 180 DBU centered at x=2380 (global 3380: off V-track 3300/3500).
    shape->add_rect(2290, 0, 2470, 410);
    auto* obs = macro_master->add_obs()->add_obs_layer()->get_shape();
    obs->set_layer(layer);
    obs->add_rect(0, 0, 2240, 4000);
    obs->add_rect(2520, 0, 4000, 4000);
    obs->add_rect(2240, 460, 2520, 4000);
  }

  auto* drv_master = layout.get_cell_master_list()->set_cell_master("CLK_DRV");
  ASSERT_NE(drv_master, nullptr);
  drv_master->set_type(idb::CellMasterType::kCore);
  drv_master->set_width(400);
  drv_master->set_height(400);
  auto* drv_term = drv_master->add_term("Y");
  ASSERT_NE(drv_term, nullptr);
  drv_term->set_direction(idb::IdbConnectDirection::kOutput);
  drv_term->set_average_position(200, 200);
  auto* drv_shape = drv_term->add_port()->add_layer_shape();
  drv_shape->set_layer(layers[1]);
  drv_shape->add_rect(100, 100, 300, 300);

  auto* macro_inst = design.get_instance_list()->add_instance("u_sram");
  ASSERT_NE(macro_inst, nullptr);
  macro_inst->set_cell_master(macro_master);
  ASSERT_TRUE(design.placeInstance("u_sram", 1000, 3200, idb::IdbOrient::kN_R0, idb::IdbPlacementStatus::kFixed));

  auto* drv_inst = design.get_instance_list()->add_instance("u_drv");
  ASSERT_NE(drv_inst, nullptr);
  drv_inst->set_cell_master(drv_master);
  ASSERT_TRUE(design.placeInstance("u_drv", 3100, 1900, idb::IdbOrient::kN_R0, idb::IdbPlacementStatus::kPlaced));

  auto* clk_pin = macro_inst->get_pin_list()->find_pin_by_term("CLK");
  auto* drv_pin = drv_inst->get_pin_list()->find_pin_by_term("Y");
  ASSERT_NE(clk_pin, nullptr);
  ASSERT_NE(drv_pin, nullptr);
  auto* idb_net = design.get_net_list()->add_net("clk_leaf", idb::IdbConnectType::kClock);
  idb_net->add_instance_pin(drv_pin);
  idb_net->add_instance_pin(clk_pin);

  Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);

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
