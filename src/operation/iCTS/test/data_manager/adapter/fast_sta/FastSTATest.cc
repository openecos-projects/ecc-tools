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
/**
 * @file FastSTATest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Numerical timing, parasitic and power regression tests.
 */

#include <algorithm>
#include <array>
#include <bit>
#include <boost/polygon/polygon.hpp>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockWire.hh"
#include "FastSTADmpCeff.hh"
#include "FastSTAEvents.hh"
#include "FastSTALogicAnalysis.hh"
#include "FastSTAParasitics.hh"
#include "FastSTAPower.hh"
#include "FastSTATiming.hh"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayerShape.h"
#include "IdbLayout.h"
#include "IdbObs.h"
#include "IdbPins.h"
#include "Point.hh"
#include "builder/FastSTABuilder.hh"
#include "clock_tree/FastSTAClockTree.hh"
#include "data_manager/DataManager.hh"
#include "data_manager/config/Config.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "dm_config.h"
#include "fixture/FastSTATestModel.hh"
#include "gtest/gtest.h"
#include "idm.h"
#include "io/Wrapper.hh"
#include "liberty_model/FastSTACondition.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "session/FastSTAContextQueries.hh"
#include "state/FastSTAClockState.hh"
#include "state/FastSTAClockTiming.hh"
#include "timing/FastSTAClockPropagation.hh"
#include "timing/FastSTAConstraints.hh"

namespace icts_test {
namespace {
auto MakeReferenceBufferTable(icts::FastStaLibertyTableKind kind, double low_slew_low_cap, double low_slew_high_cap, double high_slew_low_cap,
                              double high_slew_high_cap, icts::FastStaTransition transition = icts::FastStaTransition::kRise) -> icts::FastStaLibertyTable
{
  return icts::FastStaLibertyTable{
      .kind = kind,
      .transition = transition,
      .axes = {MakeAxis(icts::FastStaLibertyAxisKind::kInputSlew, {0.1, 0.5}), MakeAxis(icts::FastStaLibertyAxisKind::kOutputLoad, {0.1, 1.0})},
      .values = {low_slew_low_cap, low_slew_high_cap, high_slew_low_cap, high_slew_high_cap},
  };
}

auto MakeReferenceBufferCell() -> icts::FastStaLibertyCell
{
  return icts::FastStaLibertyCell{
      .library_name = "test_lib",
      .cell_master = "BUF_X1",
      .input_port = "A",
      .output_port = "Y",
      .input_cap_pf = 0.2,
      .output_cap_limit_pf = 3.0,
      .input_threshold_rise = 0.5,
      .input_threshold_fall = 0.5,
      .output_threshold_rise = 0.5,
      .output_threshold_fall = 0.5,
      .slew_lower_threshold_rise = 0.3,
      .slew_lower_threshold_fall = 0.3,
      .slew_upper_threshold_rise = 0.7,
      .slew_upper_threshold_fall = 0.7,
      .slew_derate_from_library = 1.0,
      .area_um2 = 1.0,
      .voltage_v = 1.0,
      .leakage_power_w = 0.00001,
      .timing_arc = icts::FastStaLibertyArc{
          .library_name = {},
          .from_port = "A",
          .to_port = "Y",
          .delay_tables = {MakeReferenceBufferTable(icts::FastStaLibertyTableKind::kCellDelay, 0.110, 0.200, 0.150, 0.240),
                           MakeReferenceBufferTable(icts::FastStaLibertyTableKind::kCellDelay, 0.110, 0.200, 0.150, 0.240, icts::FastStaTransition::kFall)},
          .slew_tables = {MakeReferenceBufferTable(icts::FastStaLibertyTableKind::kOutputSlew, 0.210, 0.300, 0.250, 0.340),
                          MakeReferenceBufferTable(icts::FastStaLibertyTableKind::kOutputSlew, 0.210, 0.300, 0.250, 0.340, icts::FastStaTransition::kFall)},
          .internal_power_tables = {MakeReferenceBufferTable(icts::FastStaLibertyTableKind::kInternalPower, 0.510, 0.600, 0.550, 0.640)},
      },
      .timing_arcs = {},
  };
}

auto UpperLayerTechnology() -> icts::ClockWireTechnology
{
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 100;
  technology.vertical_layer = 0;
  technology.horizontal_layer = 1;
  technology.layers = {
      {.name = "lower",
       .id = 0,
       .order = 0,
       .width_dbu = 4,
       .sheet_resistance_ohm = 2.0,
       .spacing_dbu = {},
       .thickness_dbu = {},
       .height_dbu = {},
       .tracks = {{true, 0, 10, {}}, {false, 0, 10, {}}}},
      {.name = "cross",
       .id = 1,
       .order = 1,
       .horizontal = true,
       .width_dbu = 4,
       .sheet_resistance_ohm = 2.0,
       .area_capacitance_pf_per_um2 = 0.01,
       .spacing_dbu = {},
       .thickness_dbu = {},
       .height_dbu = {},
       .tracks = {{false, 0, 10, {}}}},
      {.name = "upper",
       .id = 2,
       .order = 2,
       .width_dbu = 12,
       .sheet_resistance_ohm = 0.3,
       .area_capacitance_pf_per_um2 = 0.02,
       .edge_capacitance_pf_per_um = 0.005,
       .spacing_dbu = 4,
       .thickness_dbu = {},
       .height_dbu = {},
       .tracks = {{true, 3, 16, {}}}},
  };
  technology.vias = {icts::ClockWireVia{"lower_cross", 40.0, {{-2, -2, 2, 2}}, {{-2, -2, 2, 2}}},
                     icts::ClockWireVia{"cross_upper", 30.0, {{-2, -2, 2, 2}}, {{-2, -2, 2, 2}}}};
  return technology;
}

TEST(FastSTATest, ExpandedMacroCrossingUsesUpperTracksViaStacksAndLayerRc)
{
  idb::IdbLayout layout;
  idb::IdbCellMaster master;
  idb::IdbDesign design(&layout);
  auto* lower = layout.get_layers()->set_layer("lower", "ROUTING");
  ASSERT_NE(lower, nullptr);
  master.set_type(idb::CellMasterType::kBlock);
  master.set_width(200);
  master.set_height(600);
  auto* obstruction = master.add_obs()->add_obs_layer()->get_shape();
  obstruction->set_layer(lower);
  obstruction->add_rect(0, 0, 200, 600);
  auto* macro = design.get_instance_list()->add_instance("macro");
  macro->set_cell_master(&master);
  macro->set_orient(idb::IdbOrient::kN_R0, false);
  macro->set_status_placed();
  macro->set_coodinate(-100, 200);
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  icts::FastStaContext context;
  context.wrapper = &wrapper;
  context.dbu_per_um = 100;
  context.wire_width_um = 0.04;
  context.clock_wire_technology = std::make_shared<icts::ClockWireTechnology>(UpperLayerTechnology());
  icts::FastStaNet net;
  net.setName("clock");
  net.driver_node_id = 0;
  for (int y : {0, 1000}) {
    const auto* name = y == 0 ? "source" : "sink";
    auto* pin = design.get_io_pin_list()->add_pin_list(name);
    pin->set_as_io();
    pin->set_net_name(net.name());
    pin->set_location(0, y);
    pin->set_orient();
    pin->set_average_coordinate(0, y);
    auto shape = std::make_unique<idb::IdbLayerShape>(idb::IdbLayerShapeType::kRect);
    shape->set_layer(lower);
    shape->add_rect(-5, y - 5, 5, y + 5);
    pin->get_port_box_list().push_back(shape.release());
    const auto id = context.nodes.size();
    icts::FastStaNode node;
    node.setName(name);
    node.setPinName(name);
    node.location = {0, y};
    context.nodes.push_back(std::move(node));
    auto& rc_node = net.editParasitic().rc_nodes.emplace_back(0.0, id);
    rc_node.editDetails().name = name;
    rc_node.location = {0, y};
  }
  net.editParasitic().rc_edges.push_back({.from = 0, .to = 1});
  const auto failure = icts::FastStaClockWire::expand(context, net);
  ASSERT_FALSE(failure) << failure.value_or("");
  std::vector<double> vias;
  double capacitance = 0.0;
  std::size_t upper_wires = 0;
  std::size_t side_jogs = 0;
  std::size_t base_runs = 0;
  for (const auto& edge : net.parasitic().rc_edges) {
    const auto& a = net.parasitic().rc_nodes[edge.from];
    const auto& b = net.parasitic().rc_nodes[edge.to];
    capacitance += edge.capacitance_pf;
    if (a.details().routing_layer != b.details().routing_layer) {
      EXPECT_EQ(std::abs(a.details().routing_layer - b.details().routing_layer), 1);
      EXPECT_EQ(a.location.x_dbu, b.location.x_dbu);
      EXPECT_EQ(a.location.y_dbu, b.location.y_dbu);
      vias.push_back(edge.resistance_ohm);
    } else if (a.details().routing_layer == 2) {
      ++upper_wires;
      EXPECT_EQ(a.location.x_dbu, 3);
      EXPECT_EQ(b.location.x_dbu, 3);
      EXPECT_EQ(std::min(a.location.y_dbu, b.location.y_dbu), 190);
      EXPECT_EQ(std::max(a.location.y_dbu, b.location.y_dbu), 810);
      EXPECT_DOUBLE_EQ(edge.resistance_ohm, 0.3 * 620 / 12);
    } else if (a.details().routing_layer == 0) {
      ++base_runs;
      EXPECT_EQ(a.location.x_dbu, 0);
      EXPECT_EQ(b.location.x_dbu, 0);
      EXPECT_EQ(std::abs(a.location.y_dbu - b.location.y_dbu), 190);
    } else {
      ++side_jogs;
      EXPECT_EQ(a.details().routing_layer, 1);
      EXPECT_EQ(a.location.y_dbu, b.location.y_dbu);
      EXPECT_EQ(std::abs(a.location.x_dbu - b.location.x_dbu), 3);
    }
  }
  std::ranges::sort(vias);
  EXPECT_EQ(vias, (std::vector<double>{30.0, 30.0, 40.0, 40.0}));
  EXPECT_EQ(upper_wires, 1U);
  EXPECT_EQ(side_jogs, 2U);
  EXPECT_EQ(base_runs, 2U);
  EXPECT_NEAR(capacitance, 0.02 * 0.12 * 6.32 + 0.005 * 2 * (0.12 + 6.32) + 0.01 * 2 * 0.04 * 0.07, 1e-12);
}

TEST(FastSTATest, UpperCrossingMovesViaOutsideTheMacroBoundary)
{
  auto technology = UpperLayerTechnology();
  technology.layers[0].spacing_dbu = 4;
  auto intermediate = technology.layers[1];
  intermediate.id = 2;
  intermediate.order = 2;
  intermediate.name = "intermediate";
  technology.layers.insert(technology.layers.begin() + 2, intermediate);
  technology.layers[3].id = 3;
  technology.layers[3].order = 3;
  technology.vias.push_back(technology.vias.back());

  // The pin's own metal is clear at the boundary. The intermediate
  // obstruction extends across its via enclosure, and the base obstruction
  // blocks inward access along the pin's track. The narrow access pocket
  // fits the base-wire metal but would intersect a spacing halo at the pin.
  const auto fixed = icts::ClockWirePhysicalIndex::create({{"", "", {0, {-300, 4, 300, 800}}, "macro"}, {"", "", {2, {-300, 0, 300, 800}}, "macro"}});
  if (!fixed) {
    FAIL() << "Fixed metal index unavailable";
  }
  std::vector<icts::ClockWireSite> sites{{"boundary_pin", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"load", {0, 1000}, {}, {{1, 0, {0, 1000}}}, {}}};
  std::vector<icts::ClockWireLeg> wires{{0, 1, 0, false, {}, {}}};
  const auto failure = icts::FastStaClockWire::assignPhysicalLayers(technology, *fixed, "clock", sites, wires, {});
  ASSERT_FALSE(failure) << failure.value_or("");
  ASSERT_FALSE(icts::FastStaClockWire::realizePhysicalPaths(sites, wires));
  const auto crossing = std::ranges::find(wires, 3U, &icts::ClockWireLeg::layer);
  ASSERT_NE(crossing, wires.end());
  const auto& a = sites[crossing->from];
  const auto& b = sites[crossing->to];
  EXPECT_EQ(a.point.x_dbu, b.point.x_dbu);
  EXPECT_EQ(a.point.x_dbu, 3);
  EXPECT_EQ(std::min(a.point.y_dbu, b.point.y_dbu), -10);
  EXPECT_EQ(std::max(a.point.y_dbu, b.point.y_dbu), 810);
  for (const auto* landing : {&a, &b}) {
    EXPECT_TRUE(landing->blocked_vias.empty());
    EXPECT_TRUE(landing->layers.contains(1U));
    EXPECT_TRUE(landing->layers.contains(3U));
  }
  // Wire capacitance follows the short access stubs and the upper trunk.
  double capacitance = 0.0;
  for (const auto& wire : wires) {
    const auto from = sites[wire.from].point;
    const auto to = sites[wire.to].point;
    const auto length_um = static_cast<double>(std::abs(from.x_dbu - to.x_dbu) + std::abs(from.y_dbu - to.y_dbu)) / technology.dbu_per_um;
    const auto& metal = technology.layers[wire.layer];
    const auto width_um = static_cast<double>(metal.width_dbu) / technology.dbu_per_um;
    capacitance += metal.area_capacitance_pf_per_um2 * width_um * length_um + 2 * metal.edge_capacitance_pf_per_um * (width_um + length_um);
  }
  EXPECT_NEAR(capacitance, 0.02 * 0.12 * 8.2 + 0.005 * 2 * (0.12 + 8.2) + 2 * 0.01 * 0.04 * 0.03, 1e-12);
}

TEST(FastSTATest, FullyObstructedRoutingStackKeepsThePreferredLayerDetour)
{
  auto technology = UpperLayerTechnology();
  technology.layers[2].tracks = {{true, -93, 16, 12}};
  const auto fixed = icts::ClockWirePhysicalIndex::create({{"", "", {0, {-100, 200, 100, 800}}, "macro"}, {"", "", {2, {-100, -10, 100, 1010}}, "macro"}});
  if (!fixed.has_value())
    FAIL() << "Fixed metal index unavailable";
  std::vector<icts::ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {0, 1000}, {}, {{1, 0, {0, 1000}}}, {}}};
  std::vector<icts::ClockWireLeg> wires{{0, 1, 0, false, {}, {}}};
  const auto failure = icts::FastStaClockWire::assignPhysicalLayers(technology, *fixed, "clock", sites, wires, {});
  ASSERT_FALSE(failure) << failure.value_or("");
  ASSERT_FALSE(icts::FastStaClockWire::realizePhysicalPaths(sites, wires));
  ASSERT_EQ(wires.size(), 3U);
  EXPECT_TRUE(std::ranges::none_of(wires, [](const auto& wire) -> bool { return wire.layer == 2; }));
  const auto trunk = std::ranges::find(wires, 0U, &icts::ClockWireLeg::layer);
  ASSERT_NE(trunk, wires.end());
  EXPECT_GT(std::abs(sites[trunk->from].point.x_dbu), 100);
  EXPECT_EQ(sites[trunk->from].point.x_dbu, sites[trunk->to].point.x_dbu);
}

TEST(FastSTATest, MacroCrossingAndEscapeRespectUpperLayerEligibility)
{
  auto technology = UpperLayerTechnology();
  technology.layers[2].width_dbu = technology.layers[0].width_dbu;
  technology.layers[2].tracks = technology.layers[0].tracks;
  const auto fixed = icts::ClockWirePhysicalIndex::create({{"", "", {0, {-100, 200, 100, 800}}, "macro"}});
  if (!fixed) {
    FAIL() << "Fixed metal index unavailable";
  }
  for (const bool eligible : {false, true}) {
    technology.layers[2].macro_bypass_eligible = eligible;
    std::vector<icts::ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {0, 1000}, {}, {{1, 0, {0, 1000}}}, {}}};
    std::vector<icts::ClockWireLeg> wires{{0, 1, 0, false, {}, {}}};
    const auto failure = icts::FastStaClockWire::assignPhysicalLayers(technology, *fixed, "clock", sites, wires, {});
    ASSERT_FALSE(failure) << failure.value_or("");
    ASSERT_FALSE(icts::FastStaClockWire::realizePhysicalPaths(sites, wires));
    EXPECT_EQ(std::ranges::any_of(wires, [](const auto& wire) -> bool { return wire.layer == 2; }), eligible);
    if (!eligible) {
      const auto trunk = std::ranges::find(wires, 0U, &icts::ClockWireLeg::layer);
      ASSERT_NE(trunk, wires.end());
      EXPECT_GT(std::abs(sites[trunk->from].point.x_dbu), 100);
    }
  }
}

TEST(FastSTATest, MacroPinEscapesOnLowerMetalBeforeCrossingObstructions)
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);
  auto technology = UpperLayerTechnology();
  technology.vertical_layer = 2U;
  technology.layers[0].tracks = {{true, 0, 10, 1}};
  technology.layers[2].tracks = {{true, 0, 10, {}}};
  auto* lower = layout.get_layers()->set_layer(technology.layers[0].name, "ROUTING");
  auto* horizontal = layout.get_layers()->set_layer(technology.layers[1].name, "ROUTING");
  auto* vertical = layout.get_layers()->set_layer(technology.layers[2].name, "ROUTING");
  ASSERT_NE(lower, nullptr);
  ASSERT_NE(horizontal, nullptr);
  ASSERT_NE(vertical, nullptr);

  auto* master = layout.get_cell_master_list()->set_cell_master("memory");
  ASSERT_NE(master, nullptr);
  master->set_type(idb::CellMasterType::kBlock);
  master->set_width(200);
  master->set_height(200);
  auto* term = master->add_term("CK");
  ASSERT_NE(term, nullptr);
  term->set_average_position(100, 100);
  auto* pin_shape = term->add_port()->add_layer_shape();
  pin_shape->set_layer(lower);
  pin_shape->add_rect(95, 95, 105, 105);
  for (auto* layer : {horizontal, vertical}) {
    auto* shape = master->add_obs()->add_obs_layer()->get_shape();
    shape->set_layer(layer);
    shape->add_rect(0, 0, 200, 200);
  }
  auto* macro = design.get_instance_list()->add_instance("receiver");
  ASSERT_NE(macro, nullptr);
  macro->set_cell_master(master);
  macro->set_orient(idb::IdbOrient::kN_R0, false);
  macro->set_status_placed();
  macro->set_coodinate(-100, -100);

  const auto fixed
      = icts::ClockWirePhysicalIndex::create({{"", "", {1, {-100, -100, 100, 100}}, "receiver"}, {"", "", {2, {-100, -100, 100, 100}}, "receiver"}});
  if (!fixed) {
    FAIL() << "Expected fixed metal";
  }
  std::vector<icts::ClockWireSite> sites{
      {"source", {250, 100}, {}, {{0, 2, {250, 100}}}, {}}, {"junction", {250, 0}, {}, {}, {}}, {"receiver/CK", {0, 0}, {}, {{1, 0, {0, 0}}}, {}}};
  std::vector<icts::ClockWireLeg> wires{{0, 1, 2, false, {}, {}}, {1, 2, 1, false, {}, {}}};
  const auto assigned = icts::FastStaClockWire::assignPhysicalLayers(technology, *fixed, "clock", sites, wires, {});
  ASSERT_FALSE(assigned) << assigned.value_or("");
  EXPECT_TRUE(std::ranges::any_of(wires, [](const auto& wire) -> bool { return wire.fixed_layer && wire.layer == 0U; }));

  auto* source = design.get_io_pin_list()->add_pin_list("source");
  ASSERT_NE(source, nullptr);
  source->set_as_io();
  source->set_net_name("clock");
  source->set_location(250, 100);
  source->set_orient();
  source->set_average_coordinate(250, 100);
  auto source_shape = std::make_unique<idb::IdbLayerShape>(idb::IdbLayerShapeType::kRect);
  source_shape->set_layer(vertical);
  source_shape->add_rect(240, 90, 260, 110);
  source->get_port_box_list().push_back(source_shape.release());

  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  icts::FastStaContext context;
  context.wrapper = &wrapper;
  context.dbu_per_um = technology.dbu_per_um;
  context.clock_wire_technology = std::make_shared<icts::ClockWireTechnology>(technology);
  context.nodes.resize(2);
  context.nodes[0].setName("source");
  context.nodes[0].setPinName("source");
  context.nodes[0].location = {250, 100};
  context.nodes[1].setName("receiver/CK");
  context.nodes[1].setInstName("receiver");
  context.nodes[1].setCellMaster("memory");
  context.nodes[1].setPinName("CK");
  context.nodes[1].location = {0, 0};
  context.nodes[1].physical_orientation = icts::CellOrientation::kN;
  icts::FastStaNet net;
  net.setName("clock");
  net.driver_node_id = 0;
  const auto add_node = [&](const char* name, icts::FastStaNodeId terminal, icts::FastStaPoint location) {
    auto& node = net.editParasitic().rc_nodes.emplace_back(0.0, terminal);
    node.editDetails().name = name;
    node.location = location;
  };
  add_node("source", 0U, {250, 100});
  add_node("junction", icts::kInvalidFastStaNodeId, {250, 0});
  add_node("receiver/CK", 1U, {0, 0});
  net.editParasitic().rc_edges = {{.from = 0, .to = 1}, {.from = 1, .to = 2}};
  net.mutableLoads() = {1U};
  context.nets.push_back(net);
  const auto expanded = icts::FastStaClockWire::expand(context, net);
  ASSERT_FALSE(expanded) << expanded.value_or("");
  std::size_t lower_escapes = 0U;
  std::size_t vias = 0U;
  for (const auto& edge : net.parasitic().rc_edges) {
    const auto& a = net.parasitic().rc_nodes[edge.from];
    const auto& b = net.parasitic().rc_nodes[edge.to];
    if (a.details().routing_layer != b.details().routing_layer) {
      ++vias;
      EXPECT_EQ(std::abs(a.details().routing_layer - b.details().routing_layer), 1);
      EXPECT_EQ(a.location.x_dbu, b.location.x_dbu);
      EXPECT_EQ(a.location.y_dbu, b.location.y_dbu);
      EXPECT_GT(std::max(std::abs(a.location.x_dbu), std::abs(a.location.y_dbu)), 102);
    } else if (a.details().routing_layer == 0 && a.location.y_dbu != b.location.y_dbu) {
      ++lower_escapes;
      EXPECT_EQ(a.location.x_dbu, 0);
      EXPECT_EQ(b.location.x_dbu, 0);
    } else if (a.details().routing_layer > 0) {
      const auto width = technology.layers.at(static_cast<std::size_t>(a.details().routing_layer)).width_dbu;
      const icts::ClockWireRect shape{2LL * std::min(a.location.x_dbu, b.location.x_dbu) - width, 2LL * std::min(a.location.y_dbu, b.location.y_dbu) - width,
                                      2LL * std::max(a.location.x_dbu, b.location.x_dbu) + width, 2LL * std::max(a.location.y_dbu, b.location.y_dbu) + width};
      EXPECT_FALSE(fixed->overlaps(a.details().routing_layer, shape, net.name()));
    }
  }
  EXPECT_EQ(lower_escapes, 1U);
  EXPECT_GE(vias, 2U);
}

TEST(FastSTATest, UpperTrackSearchChecksSpacingAndAsymmetricViaEnclosures)
{
  auto technology = UpperLayerTechnology();
  technology.layers[2].tracks = {{true, 0, 16, {}}};
  technology.vias[0] = icts::ClockWireVia{"lower_cross", 40.0, {{-2, -2, 2, 5}}, {{-2, -2, 2, 2}}};
  const auto fixed = icts::ClockWirePhysicalIndex::create({{"", "", {0, {-100, 200, 100, 800}}, "macro"}});
  const auto active = icts::ClockWirePhysicalIndex::create({{"stripe", "other", {2, {8, 490, 9, 510}}, {}}, {"pin", "other", {0, {-20, 194, -15, 195}}, {}}});
  if (!fixed.has_value() || !active.has_value())
    FAIL() << "Physical index unavailable";
  std::vector<icts::ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {0, 1000}, {}, {{1, 0, {0, 1000}}}, {}}};
  std::vector<icts::ClockWireLeg> wires{{0, 1, 0, false, {}, {}}};
  const auto failure = icts::FastStaClockWire::assignPhysicalLayers(technology, *fixed, "clock", sites, wires, {}, &active.value());
  ASSERT_FALSE(failure) << failure.value_or("");
  const auto upper = std::ranges::find(wires, 2U, &icts::ClockWireLeg::layer);
  ASSERT_NE(upper, wires.end());
  EXPECT_EQ(sites[upper->from].point.x_dbu, -32);
  EXPECT_EQ(sites[upper->to].point.x_dbu, -32);
}

TEST(FastSTATest, CheaperLocalSameLayerDetourDoesNotPromote)
{
  auto technology = UpperLayerTechnology();
  technology.layers[2].sheet_resistance_ohm = 5.4;
  const auto fixed = icts::ClockWirePhysicalIndex::create({{"pin", "other", {0, {-3, 490, 3, 510}}, {}}});
  if (!fixed.has_value())
    FAIL() << "Fixed metal index unavailable";
  std::vector<icts::ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {0, 1000}, {}, {{1, 0, {0, 1000}}}, {}}};
  std::vector<icts::ClockWireLeg> wires{{0, 1, 0, false, {}, {}}};
  const auto failure = icts::FastStaClockWire::assignPhysicalLayers(technology, *fixed, "clock", sites, wires, {});
  ASSERT_FALSE(failure) << failure.value_or("");
  ASSERT_FALSE(icts::FastStaClockWire::realizePhysicalPaths(sites, wires));
  ASSERT_EQ(wires.size(), 3U);
  EXPECT_TRUE(std::ranges::all_of(wires, [](const auto& wire) -> bool { return wire.layer == 0; }));
  EXPECT_EQ(std::abs(sites[wires[1].from].point.x_dbu), 10);
}

TEST(FastSTATest, InvalidEnvironmentFailsClosedBeforeContextBuild)
{
  const auto result = icts::FastStaBuilder::buildContext(icts::FastStaEnvironment{}, icts::FastStaBuildInput{});

  EXPECT_FALSE(result.context.has_value());
  EXPECT_EQ(result.failure_reason, "fast_sta_environment_wrapper_unavailable");
}

TEST(FastSTATest, ClockGateWithoutActivityModelHasUnknownActivity)
{
  icts::FastStaContext context;
  icts::FastStaClockGateModel gate;
  gate.clock_port = "CK";
  gate.output_port = "ECK";

  EXPECT_EQ(icts::FastStaConstraints::gateActive(context, "u_gate", gate), icts::FastStaLogicValue::kUnknown);
  gate.latch_based = true;
  EXPECT_EQ(icts::FastStaConstraints::gateActive(context, "u_gate", gate), icts::FastStaLogicValue::kUnknown);
  gate.output_expression = "CK & E";
  EXPECT_EQ(icts::FastStaConstraints::gateActive(context, "u_gate", gate), icts::FastStaLogicValue::kInvalid);
  gate.state = "IQ";
  gate.data_expression = "E";
  gate.latch_enable_expression = "!CK";
  EXPECT_EQ(icts::FastStaConstraints::gateActive(context, "u_gate", gate), icts::FastStaLogicValue::kUnknown);
  gate.output_expression = "CK & (";
  EXPECT_EQ(icts::FastStaConstraints::gateActive(context, "u_gate", gate), icts::FastStaLogicValue::kInvalid);
}

TEST(FastSTATest, ConditionalOneEdgeClockGateStopsOnlyTheDisabledBranch)
{
  for (const auto enable : std::array<std::optional<bool>, 3>{false, true, std::nullopt}) {
    auto context = MakeTinyContext();
    auto& cell = context.liberty_cell_by_master.at("BUF_X1");
    cell.clock_gate.emplace();
    cell.clock_gate->clock_port = "A";
    cell.clock_gate->output_port = "Y";
    auto active = cell.timing_arc;
    active.when = "E";
    auto disabled = cell.timing_arc;
    disabled.when = "!E";
    disabled.fall_only = true;
    cell.timing_arcs = {active, disabled};
    if (enable.has_value()) {
      context.case_values["buf/E"] = *enable;
    }
    context.clock_source_node_ids = {context.source_node_id};
    icts::fast_sta::SeedClockSources(context);
    std::queue<icts::FastStaNodeId> ready;
    ready.push(context.source_node_id);
    icts::fast_sta::PropagateReadyQueue(context, ready);
    const auto& sink = context.nodes.at(3U);
    EXPECT_EQ(sink.clock_inactive, enable == false);
    EXPECT_EQ(sink.clockTiming().valid, enable != false);
  }
}

class ScopedRootInputSlew
{
 public:
  explicit ScopedRootInputSlew(double root_input_slew_ns) : _original_root_input_slew_ns(CTSDM.getConfig().get_root_input_slew())
  {
    CTSDM.getConfig().set_root_input_slew(root_input_slew_ns);
  }

  ~ScopedRootInputSlew() { CTSDM.getConfig().set_root_input_slew(_original_root_input_slew_ns); }

  ScopedRootInputSlew(const ScopedRootInputSlew& rhs) = delete;
  ScopedRootInputSlew(ScopedRootInputSlew&& rhs) = delete;
  auto operator=(const ScopedRootInputSlew& rhs) -> ScopedRootInputSlew& = delete;
  auto operator=(ScopedRootInputSlew&& rhs) -> ScopedRootInputSlew& = delete;

 private:
  double _original_root_input_slew_ns = 0.0;
};

auto MakeTwoBufferReferenceContext() -> icts::FastStaContext
{
  icts::FastStaContext context;
  context.clock_name = "clk";
  context.clock_net_name = "clk";
  context.clock_period_ns = 10.0;
  context.liberty_cell_by_master["BUF_X1"] = MakeReferenceBufferCell();

  context.source_node_id = 0U;
  context.nodes = {
      MakeNode(icts::FastStaNodeKind::kSource, "clk", "", "clk", "", {}, 0.0, icts::kInvalidFastStaNetId, {0U}),
      MakeNode(icts::FastStaNodeKind::kBufferInput, "u_buf/A", "u_buf", "A", "BUF_X1", {}, 0.20, 0U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "u_buf/Y", "u_buf", "Y", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {1U}),
      MakeNode(icts::FastStaNodeKind::kBufferInput, "u_leaf/A", "u_leaf", "A", "BUF_X1", {}, 0.20, 1U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "u_leaf/Y", "u_leaf", "Y", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {2U}),
      MakeNode(icts::FastStaNodeKind::kSink, "sink", "", "sink", "", {}, 0.0, 2U, {}),
  };
  context.node_id_by_name = {{"clk", 0U}, {"u_buf/A", 1U}, {"u_buf/Y", 2U}, {"u_leaf/A", 3U}, {"u_leaf/Y", 4U}, {"sink", 5U}};
  context.buffer_input_node_id_by_inst = {{"u_buf", 1U}, {"u_leaf", 3U}};
  context.buffer_output_node_id_by_inst = {{"u_buf", 2U}, {"u_leaf", 4U}};
  context.nets = {
      MakeNet("clk", 0U, {1U}, 3.0),
      MakeNet("leaf", 2U, {3U}, 3.0,
              MakeParasitic({MakeRcNode("leaf@root", 0.80, 0.0, 0.80, 0.0, 2U), MakeRcNode("leaf@u_leaf/A", 0.0, 0.20, 0.20, 0.15, 3U)}, {}, 0U,
                            icts::FastStaPiModel{.near_cap_pf = 0.20, .resistance_ohm = 1000.0, .far_cap_pf = 0.80}, 1.0, true)),
      MakeNet("sink", 4U, {5U}, 3.0,
              MakeParasitic({MakeRcNode("sink@root", 0.50, 0.0, 0.50, 0.0, 4U), MakeRcNode("sink@load", 0.0, 0.0, 0.0, 0.08, 5U)}, {}, 0U,
                            icts::FastStaPiModel{.near_cap_pf = 0.10, .resistance_ohm = 1000.0, .far_cap_pf = 0.40}, 0.50, true)),
  };
  context.net_id_by_name = {{"clk", 0U}, {"leaf", 1U}, {"sink", 2U}};
  // This reference fixture has an ideal source wire; supply that RC fact
  // explicitly rather than asking production to turn absent geometry into zero.
  auto source_rc = MakeRcNode("clk@ideal", 0.0, 0.0, 0.0, 0.0, 0U);
  source_rc.editDetails().terminals = {1U};
  context.nets.front().editParasitic() = MakeParasitic({source_rc}, {}, 0U);
  return context;
}

TEST(FastSTATest, LibertyTableBilinearLookupInterpolates)
{
  const auto table = MakeTable(icts::FastStaLibertyTableKind::kCellDelay, 1.0);
  const auto value = table.lookup(0.5, 1.0);

  if (!value.has_value()) {
    ADD_FAILURE() << "Expected bilinear lookup result.";
    return;
  }
  EXPECT_NEAR(*value, 1.15, 1e-12);
}

TEST(FastSTATest, LibertyTableRejectsMalformedShape)
{
  auto table = MakeTable(icts::FastStaLibertyTableKind::kCellDelay, 1.0);
  table.values.pop_back();

  EXPECT_FALSE(table.valid());
  EXPECT_FALSE(table.lookup(0.5, 1.0).has_value());
}

TEST(FastSTATest, ClockContextBuildDoesNotRequireBufferModelForNonPropagationSink)
{
  icts::Clock clock("clk", "clk_net");
  clock.set_clock_period_ns(10.0);
  icts::Inst sink_inst("u_sink", "DFFQX1_9TLVT", icts::InstType::kFlipFlop, icts::Point<int>(100, 200));
  icts::Pin sink_pin("CK", icts::PinType::kClock, icts::Point<int>(100, 200), &sink_inst);
  sink_inst.add_pin(&sink_pin);
  clock.add_load(&sink_pin);

  const auto context = icts::FastStaClockTree::buildFromClock(clock);
  ASSERT_EQ(context.nodes.size(), 1U);
  EXPECT_EQ(context.nodes.front().kind, icts::FastStaNodeKind::kSink);
  EXPECT_EQ(context.nodes.front().cellMaster(), "DFFQX1_9TLVT");
  EXPECT_TRUE(context.liberty_cell_by_master.empty());
}

TEST(FastSTATest, PhysicalBufferBoundaryWithoutClockArcRemainsSinkNode)
{
  icts::Clock clock("clk", "clk_net");
  clock.set_clock_period_ns(10.0);
  icts::Inst boundary_inst("u_boundary", "BUF_X1", icts::InstType::kBuffer, icts::Point<int>(100, 200));
  icts::Pin boundary_input("A", icts::PinType::kIn, icts::Point<int>(100, 200), &boundary_inst);
  boundary_inst.add_pin(&boundary_input);
  clock.add_load(&boundary_input);

  const auto context = icts::FastStaClockTree::buildFromClock(clock);
  ASSERT_EQ(context.nodes.size(), 1U);
  EXPECT_EQ(context.nodes.front().kind, icts::FastStaNodeKind::kSink);
  EXPECT_TRUE(context.buffer_input_node_id_by_inst.empty());
  EXPECT_TRUE(context.buffer_output_node_id_by_inst.empty());
}

TEST(FastSTATest, DmpDriverTimingProducesCeffAndLoadSlew)
{
  const icts::FastStaPiModel pi{.near_cap_pf = 0.2, .resistance_ohm = 1000.0, .far_cap_pf = 0.8};
  const auto cell = MakeCell("BUF_X1", 0.20, 1.5, 0.01);

  const auto driver_timing = icts::FastStaDmpCeff::calcDriverTiming(cell, pi, icts::FastStaTransition::kRise, 0.2);

  ASSERT_TRUE(driver_timing.valid);
  EXPECT_GT(driver_timing.ceff_pf, 0.0);
  EXPECT_LE(driver_timing.ceff_pf, 1.0);
  EXPECT_GT(driver_timing.gate_delay_ns, 0.0);
  EXPECT_GT(driver_timing.driver_slew_ns, 0.0);

  const auto load_timing = icts::FastStaDmpCeff::calcLoadDelaySlew(driver_timing, 0.15, nullptr);
  EXPECT_TRUE(load_timing.valid);
  EXPECT_GT(load_timing.wire_delay_ns, 0.0);
  EXPECT_GE(load_timing.load_slew_ns, driver_timing.driver_slew_ns);
}

TEST(FastSTATest, IdenticalDriverWaveformsGiveBitIdenticalReceiverTiming)
{
  const icts::FastStaPiModel pi{.near_cap_pf = 0.2, .resistance_ohm = 1000.0, .far_cap_pf = 0.8};
  const auto cell = MakeCell("receiver", 0.20, 1.5, 0.01);
  for (const auto transition : {icts::FastStaTransition::kRise, icts::FastStaTransition::kFall}) {
    const auto early = icts::FastStaDmpCeff::calcDriverTiming(cell, pi, transition, 0.2);
    auto late = early;
    ASSERT_TRUE(early.valid);
    ASSERT_TRUE(icts::FastStaDmpCeff::sameLoadWaveform(early, late));
    for (const auto elmore : {0.0, 0.015, 0.15}) {
      const auto first = icts::FastStaDmpCeff::calcLoadDelaySlew(early, elmore, &cell);
      const auto second = icts::FastStaDmpCeff::calcLoadDelaySlew(late, elmore, &cell);
      ASSERT_TRUE(first.valid && second.valid);
      EXPECT_EQ(std::bit_cast<uint64_t>(first.wire_delay_ns), std::bit_cast<uint64_t>(second.wire_delay_ns));
      EXPECT_EQ(std::bit_cast<uint64_t>(first.load_slew_ns), std::bit_cast<uint64_t>(second.load_slew_ns));
    }
    late.output_threshold = std::nextafter(late.output_threshold, 1.0);
    EXPECT_FALSE(icts::FastStaDmpCeff::sameLoadWaveform(early, late));
  }
}

TEST(FastSTATest, DmpResistanceRecoversAnalyticStepDriver)
{
  for (const auto transition : {icts::FastStaTransition::kRise, icts::FastStaTransition::kFall}) {
    for (const double threshold : {0.2, 0.5, 0.8}) {
      for (const double resistance_ohm : {100.0, 1000.0, 10000.0}) {
        for (const double derate : {0.5, 1.0}) {
          for (const double load_pf : {0.001, 0.01}) {
            SCOPED_TRACE(::testing::Message() << threshold << ", R=" << resistance_ohm << ", derate=" << derate << ", C=" << load_pf);
            auto cell = MakeReferenceBufferCell();
            cell.output_threshold_rise = threshold;
            cell.output_threshold_fall = threshold;
            cell.slew_derate_from_library = derate;
            auto delay = icts::FastStaLibertyTable{
                .kind = icts::FastStaLibertyTableKind::kCellDelay,
                .transition = transition,
                .axes = {MakeAxis(icts::FastStaLibertyAxisKind::kOutputLoad, {0.0001, 0.01, 0.1})},
                .values = {},
            };
            auto slew = delay;
            slew.kind = icts::FastStaLibertyTableKind::kOutputSlew;
            for (const auto capacitance_pf : delay.axes.front().values) {
              const auto tau_ns = resistance_ohm * capacitance_pf * 1e-3;
              const auto threshold_time_ns = transition == icts::FastStaTransition::kRise ? -std::log1p(-threshold) * tau_ns : -std::log(threshold) * tau_ns;
              delay.values.push_back(threshold_time_ns);
              slew.values.push_back(std::log(0.7 / 0.3) * tau_ns / derate);
            }
            cell.timing_arc.delay_tables = {std::move(delay)};
            cell.timing_arc.slew_tables = {std::move(slew)};
            const icts::FastStaPiModel pi{.near_cap_pf = load_pf, .resistance_ohm = 0.0, .far_cap_pf = 0.0};
            const auto actual = icts::FastStaDmpCeff::calcDriverTiming(cell, pi, transition, 0.0);
            ASSERT_TRUE(actual.valid);
            EXPECT_NEAR(actual.rd_ns_per_pf * 1000.0, resistance_ohm, resistance_ohm * 1e-12);
          }
        }
      }
    }
  }
}

TEST(FastSTATest, DmpPiSlewApproachesLibertySlewAtSmallWireResistance)
{
  for (const auto transition : {icts::FastStaTransition::kRise, icts::FastStaTransition::kFall}) {
    for (const double derate : {0.5, 1.0}) {
      SCOPED_TRACE(::testing::Message() << "derate=" << derate << ", transition=" << static_cast<int>(transition));
      auto cell = MakeReferenceBufferCell();
      cell.slew_derate_from_library = derate;
      const icts::FastStaPiModel pi{.near_cap_pf = 0.2, .resistance_ohm = 0.2, .far_cap_pf = 0.8};
      const auto driver = icts::FastStaDmpCeff::calcDriverTiming(cell, pi, transition, 0.2);
      ASSERT_TRUE(driver.valid);
      ASSERT_TRUE(driver.driver_waveform_valid);
      ASSERT_EQ(driver.algorithm, icts::FastStaDmpAlgorithm::kPi);
      EXPECT_NEAR(driver.ceff_pf, 1.0, 0.002);
      // At 0.2 ns input slew the fixture's NLDM interpolates to 0.31 ns
      // at 1 pF, with a slew/load slope of 0.1 ns/pF.
      const auto table_slew_ns = 0.31 + 0.1 * (driver.ceff_pf - 1.0);
      EXPECT_NEAR(driver.driver_slew_ns, table_slew_ns, 2e-4);
      const auto load = icts::FastStaDmpCeff::calcLoadDelaySlew(driver, 0.0005, nullptr);
      ASSERT_TRUE(load.valid);
      EXPECT_NEAR(load.load_slew_ns, driver.driver_slew_ns, 2e-4);
    }
  }
}

TEST(FastSTATest, DmpDriverTimingMatchesReferenceValues)
{
  const auto cell = MakeReferenceBufferCell();
  const icts::FastStaPiModel pi{.near_cap_pf = 0.2, .resistance_ohm = 1000.0, .far_cap_pf = 0.8};

  const auto driver_timing = icts::FastStaDmpCeff::calcDriverTiming(cell, pi, icts::FastStaTransition::kRise, 0.2);

  ASSERT_TRUE(driver_timing.valid);
  // This table has delay/load slope 0.1 ns/pF, hence R=0.1/log(2)
  // ns/pF. Keep the waveform regression separate from its analytic R check.
  EXPECT_NEAR(driver_timing.rd_ns_per_pf, 0.1 / std::log(2.0), 1e-12);
  EXPECT_NEAR(driver_timing.ceff_pf, 0.419280459, 1e-6) << "actual=" << driver_timing.ceff_pf;
  EXPECT_NEAR(driver_timing.gate_delay_ns, 0.151928046, 1e-6) << "actual=" << driver_timing.gate_delay_ns;
  // ngspice ramp (0 to 1 V in 0.625364790 ns) through Rd into the pi
  // and Ceff circuits gives 274.587 ps and 251.148 ps respectively.
  EXPECT_NEAR(driver_timing.driver_waveform_slew_ns, 0.274587, 1e-4);
  EXPECT_NEAR(driver_timing.driver_slew_ns, 0.275367, 1e-4);

  const auto load_timing = icts::FastStaDmpCeff::calcLoadDelaySlew(driver_timing, 0.15, nullptr);
  ASSERT_TRUE(load_timing.valid);
  EXPECT_NEAR(load_timing.wire_delay_ns, 0.143402255, 1e-6) << "actual=" << load_timing.wire_delay_ns;
  // A 150 ps pole driven by the pi waveform adds 13.916 ps of slew.
  EXPECT_NEAR(load_timing.load_slew_ns - driver_timing.driver_slew_ns, 0.013916, 1e-4);
}

// The ideal source and first stage use the independent DMP reference above;
// the next stage consumes that explicit output wave and the supplied Pi/Elmore.
TEST(FastSTATest, TwoBufferPropagationMatchesReferenceValues)
{
  auto context = MakeTwoBufferReferenceContext();
  context.root_input_slew_ns = 0.2;
  ASSERT_TRUE(icts::FastStaTiming::update(context));

  ASSERT_TRUE(context.nodes.at(1U).clockTiming().valid);
  ASSERT_TRUE(context.nodes.at(2U).clockTiming().valid);
  ASSERT_TRUE(context.nodes.at(3U).clockTiming().valid);
  ASSERT_TRUE(context.nodes.at(4U).clockTiming().valid);
  ASSERT_TRUE(context.nodes.at(5U).clockTiming().valid);

  EXPECT_NEAR(context.nodes.at(1U).clockTiming().arrival_ns, 0.0, 1e-9);
  EXPECT_NEAR(context.nodes.at(1U).clockTiming().slew_ns, 0.199999988, 1e-6);
  EXPECT_NEAR(context.nodes.at(2U).clockTiming().arrival_ns, 0.151928046, 1e-6);
  EXPECT_NEAR(context.nodes.at(2U).clockTiming().slew_ns, 0.275377176, 1e-6);
  EXPECT_NEAR(context.nodes.at(3U).clockTiming().arrival_ns, 0.295330301, 1e-6);
  EXPECT_NEAR(context.nodes.at(3U).clockTiming().slew_ns, 0.289267144, 1e-6);
  EXPECT_NEAR(context.nodes.at(4U).clockTiming().arrival_ns, 0.442697766, 1e-6);
  EXPECT_NEAR(context.nodes.at(4U).clockTiming().slew_ns, 0.263790900, 1e-6);
  EXPECT_NEAR(context.nodes.at(5U).clockTiming().arrival_ns, 0.521786209, 1e-6);
  EXPECT_NEAR(context.nodes.at(5U).clockTiming().slew_ns, 0.266189638, 1e-6);
}

TEST(FastSTATest, SignedSlackReducesTransitionsOncePerEndpoint)
{
  auto context = MakeClockAndLogicContext();
  context.clock_period_ns = 0.35;
  for (auto& arc : context.liberty_cell_by_master.at("BUF_X1").timing_arcs) {
    for (auto& table : arc.delay_tables) {
      const auto delay = table.transition == icts::FastStaTransition::kRise ? 0.10 : 0.15;
      std::ranges::fill(table.values, delay);
    }
    for (auto& table : arc.slew_tables) {
      std::ranges::fill(table.values, 0.05);
    }
  }
  context.editLogicGraph().checks.back().requirement_override_ns = 0.40;

  ASSERT_TRUE(icts::FastStaTiming::update(context));
  ASSERT_EQ(context.timing_relations.size(), 4U);
  for (const auto& relation : context.timing_relations) {
    const auto rise = relation.data_transition == icts::FastStaTransition::kRise;
    const auto expected_setup = rise ? -0.05 : -0.15;
    const auto expected_hold = rise ? -0.20 : -0.10;
    const auto expected = relation.check == icts::FastStaTimingCheckKind::kSetup ? expected_setup : expected_hold;
    EXPECT_NEAR(relation.slack_ns, expected, 1e-12);
  }
  EXPECT_NEAR(context.timing_summary.setup_wns_ns, -0.15, 1e-12);
  EXPECT_NEAR(context.timing_summary.setup_tns_ns, -0.15, 1e-12);
  EXPECT_NEAR(context.timing_summary.hold_wns_ns, -0.20, 1e-12);
  EXPECT_NEAR(context.timing_summary.hold_tns_ns, -0.20, 1e-12);
  EXPECT_EQ(context.timing_summary.setup_violation_count, 1U);
  EXPECT_EQ(context.timing_summary.hold_violation_count, 1U);
}

TEST(FastSTATest, ClockPathLimitsProjectSetupAndHoldInOppositeDirections)
{
  auto context = MakeClockAndLogicContext();
  context.editLogicGraph().launches.front().clock_node_id = 1U;
  ASSERT_TRUE(icts::FastStaTiming::update(context));
  ASSERT_EQ(context.timing_relations.size(), 4U);
  auto other_clock = context.timing_relations.front();
  other_clock.capture_clock_name = "other";
  other_clock.slack_ns = -10.0;
  context.timing_relations.push_back(other_clock);
  const auto limits = icts::fast_sta::CollectClockPathLimits(context);
  if (!limits.has_value()) {
    FAIL() << "Clock path limits unavailable after timing update";
  }
  ASSERT_EQ(limits->pins.size(), 2U);
  ASSERT_EQ(limits->checks.size(), 2U);
  for (const auto& limit : limits->checks) {
    const bool setup = limits->pins[limit.late_pin] == "buf/A";
    EXPECT_EQ(limits->pins[limit.early_pin], setup ? "sink/CLK" : "buf/A");
    double expected = std::numeric_limits<double>::infinity();
    for (const auto& relation : context.timing_relations) {
      if (relation.capture_clock_name == "clk" && (relation.check == icts::FastStaTimingCheckKind::kSetup) == setup) {
        EXPECT_TRUE(setup ? relation.adverse_clock_skew_ns < 0.0 : relation.adverse_clock_skew_ns > 0.0);
        expected = std::min(expected, relation.slack_ns + relation.adverse_clock_skew_ns);
      }
    }
    EXPECT_NEAR(limit.slack_at_zero_skew_ns, expected, 1e-12);
  }
}

TEST(FastSTATest, DeferredLogicPublicationPreservesTimingAndRelationFacts)
{
  auto reference = MakeClockAndLogicContext();
  const auto driver = reference.nodes.size() - 1U;
  const auto receiver = reference.nodes.size();
  const auto net = reference.nets.size();
  reference.nodes[driver].output_net_ids.push_back(net);
  reference.nodes.push_back(MakeNode(icts::FastStaNodeKind::kSink, "data_load", "", "D", "", {}, 0.01, net, {}));
  reference.nodes.back().domain = icts::FastStaNodeDomain::kLogic;
  auto rc = MakeParasitic({MakeRcNode("data@0", 0.0, 0.0, 0.0, 0.0, driver), MakeRcNode("data@1", 0.0, 0.1, 0.01, 0.0, receiver)},
                          {{.from = 0U, .to = 1U, .resistance_ohm = 100.0}}, 0U);
  reference.nets.push_back(MakeNet("data_wire", driver, {receiver}, 1.0, std::move(rc)));
  reference.nets.back().domain = icts::FastStaNetDomain::kLogic;
  for (auto& check : reference.editLogicGraph().checks) {
    check.data_node_id = icts::FastStaPointIndexOf(receiver);
  }
  auto candidate = reference;
  ASSERT_TRUE(icts::FastStaTiming::update(reference));
  ASSERT_TRUE(icts::FastStaTiming::update(candidate, true));
  auto analysis = icts::fast_sta::AnalyzeLogic(candidate, {}, {}, true);
  ASSERT_TRUE(analysis.complete()) << analysis.diagnostic;
  ASSERT_TRUE(analysis.compact_publication);
  ASSERT_FALSE(analysis.path_timing->input_drivers.empty());
  auto publication = icts::fast_sta::PrepareLogicPublication(std::move(analysis));
  std::move(publication).apply(candidate);
  ASSERT_TRUE(candidate.compact_logic_timing);
  ASSERT_FALSE(candidate.stored_checks.empty());

  const auto timing = [](const auto& point) {
    const auto bits = [](double value) { return std::bit_cast<std::uint64_t>(value); };
    return std::tuple{bits(point.arrival_ns),
                      bits(point.slew_ns),
                      point.launch_node_id,
                      point.launch_clock_node_id,
                      bits(point.launch_clock_arrival_ns),
                      point.driver_model_index,
                      point.driver_arc_variant_index,
                      bits(point.driver_input_slew_ns),
                      point.slew_driver_model_index,
                      point.slew_driver_arc_variant_index,
                      bits(point.slew_driver_input_slew_ns),
                      point.stage_input_node_id,
                      point.launch_clock_transition,
                      point.driver_is_launch,
                      point.slew_driver_is_launch,
                      point.valid,
                      point.clockName()};
  };
  const auto compare_points = [&] {
    for (icts::FastStaNodeId id = 0U; id < reference.nodes.size(); ++id) {
      for (const bool early : {true, false}) {
        const auto before = reference.nodeTiming(id, early);
        const auto after = candidate.nodeTiming(id, early);
        for (std::size_t edge = 0U; edge < before.size(); ++edge) {
          EXPECT_EQ(timing(before[edge]), timing(after[edge])) << "node=" << id << ", edge=" << edge << ", early=" << early;
        }
      }
    }
  };
  compare_points();
  candidate.expandLogicTiming();
  compare_points();

  const auto relations = candidate.materializeTimingRelations();
  ASSERT_EQ(relations.size(), reference.timing_relations.size());
  for (std::size_t index = 0U; index < relations.size(); ++index) {
    const auto& actual = relations[index];
    const auto& expected = reference.timing_relations[index];
    EXPECT_EQ(actual.relation_id, expected.relation_id);
    EXPECT_EQ(actual.launch_pin_name, expected.launch_pin_name);
    EXPECT_EQ(actual.capture_pin_name, expected.capture_pin_name);
    EXPECT_EQ(actual.launch_clock_name, expected.launch_clock_name);
    EXPECT_EQ(actual.capture_clock_name, expected.capture_clock_name);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(actual.slack_ns), std::bit_cast<std::uint64_t>(expected.slack_ns));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(actual.adverse_clock_skew_ns), std::bit_cast<std::uint64_t>(expected.adverse_clock_skew_ns));
  }
}

TEST(FastSTATest, DeferredBoundarySkipsDisconnectedLogicAndPreservesDirectedClockLimits)
{
  auto context = MakeClockAndLogicContext();
  context.editLogicGraph().launches.front().clock_node_id = 1U;
  ASSERT_TRUE(icts::FastStaTiming::update(context, true));
  ASSERT_FALSE(context.logic_tags_valid);
  const std::array<icts::FastStaNodeId, 1> launch{1U}, capture{3U}, unrelated{0U};
  using icts::fast_sta::CollectDeferredClockPathLimits;
  // A full analysis would return the other pair's limits even for this query.
  EXPECT_FALSE(CollectDeferredClockPathLimits(context, unrelated, capture));
  const auto full = CollectDeferredClockPathLimits(context, {}, {});
  ASSERT_TRUE(full);
  ASSERT_FALSE(full->checks.empty());
  for (const auto& pair : {std::pair{launch, capture}, std::pair{capture, launch}}) {
    const auto filtered = CollectDeferredClockPathLimits(context, pair.first, pair.second);
    ASSERT_TRUE(filtered);
    EXPECT_EQ(filtered->pins, full->pins);
    ASSERT_EQ(filtered->checks.size(), full->checks.size());
    for (std::size_t i = 0; i < full->checks.size(); ++i) {
      const auto& a = filtered->checks[i];
      const auto& b = full->checks[i];
      EXPECT_EQ(a.kind, b.kind);
      EXPECT_EQ(a.late_pin, b.late_pin);
      EXPECT_EQ(a.early_pin, b.early_pin);
      EXPECT_EQ(a.late_edge, b.late_edge);
      EXPECT_EQ(a.early_edge, b.early_edge);
      EXPECT_EQ(a.slack_at_zero_skew_ns, b.slack_at_zero_skew_ns);
    }
  }
  auto& checks = context.editLogicGraph().checks;
  std::erase_if(checks, [](const auto& check) { return check.kind == icts::FastStaTimingCheckKind::kHold; });
  EXPECT_FALSE(CollectDeferredClockPathLimits(context, capture, launch));
  EXPECT_TRUE(CollectDeferredClockPathLimits(context, launch, capture));
  context.nodes[checks.front().data_node_id].case_value = false;
  EXPECT_FALSE(CollectDeferredClockPathLimits(context, launch, capture));
}

TEST(FastSTATest, DirectClockPathCaptureMatchesPublishedRelationProjection)
{
  auto context = MakeClockAndLogicContext();
  context.editLogicGraph().launches.front().clock_node_id = 1U;
  ASSERT_TRUE(icts::FastStaTiming::update(context));

  const auto published = icts::fast_sta::CollectClockPathLimits(context);
  ASSERT_TRUE(published.has_value());
  icts::FastStaClockPathLimits direct;
  icts::FastStaClockPathCapture capture{.clock_name = context.clock_name, .limits = {}};
  const auto analysis = icts::fast_sta::AnalyzeLogic(context, {}, std::span{&capture, 1U});
  direct = std::move(capture.limits);
  ASSERT_TRUE(analysis.complete()) << analysis.diagnostic;
  EXPECT_TRUE(analysis.relations.empty());
  EXPECT_EQ(published->pins, direct.pins);
  ASSERT_EQ(published->checks.size(), direct.checks.size());
  for (std::size_t index = 0; index < direct.checks.size(); ++index) {
    const auto& expected = published->checks[index];
    const auto& actual = direct.checks[index];
    EXPECT_EQ(expected.early_pin, actual.early_pin);
    EXPECT_EQ(expected.late_pin, actual.late_pin);
    EXPECT_EQ(expected.early_edge, actual.early_edge);
    EXPECT_EQ(expected.late_edge, actual.late_edge);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(expected.slack_at_zero_skew_ns), std::bit_cast<std::uint64_t>(actual.slack_at_zero_skew_ns));
  }
}

TEST(FastSTATest, PositiveWnsRemainsSigned)
{
  auto context = MakeClockAndLogicContext();
  context.editLogicGraph().checks.back().requirement_override_ns = 10.0;

  ASSERT_TRUE(icts::FastStaTiming::update(context));
  EXPECT_GT(context.timing_summary.setup_wns_ns, 0.0);
  // The same required time moves setup and hold in opposite directions:
  // setup is comfortably positive while hold remains a real negative check.
  EXPECT_LT(context.timing_summary.hold_wns_ns, 0.0);
  EXPECT_EQ(context.timing_summary.setup_violation_count, 0U);
  EXPECT_EQ(context.timing_summary.hold_violation_count, 1U);
}

TEST(FastSTATest, TimingUsesContextRootSlewWithoutConfigMutation)
{
  const ScopedRootInputSlew root_input_slew_guard(0.777);

  auto fast_context = MakeTwoBufferReferenceContext();
  fast_context.root_input_slew_ns = 0.12;
  ASSERT_TRUE(icts::FastStaTiming::update(fast_context));

  auto slow_context = MakeTwoBufferReferenceContext();
  slow_context.root_input_slew_ns = 0.48;
  ASSERT_TRUE(icts::FastStaTiming::update(slow_context));

  EXPECT_NEAR(fast_context.nodes.at(1U).clockTiming().slew_ns, 0.12, 1e-12);
  EXPECT_NEAR(slow_context.nodes.at(1U).clockTiming().slew_ns, 0.48, 1e-12);
  EXPECT_NEAR(CTSDM.getConfig().get_root_input_slew(), 0.777, 1e-12);
}

TEST(FastSTATest, TimingUpdateRejectsMissingDriverTimingTable)
{
  auto context = MakeTinyContext();
  context.liberty_cell_by_master.at("BUF_X1").timing_arc.delay_tables.clear();

  EXPECT_FALSE(icts::FastStaTiming::update(context));
  EXPECT_FALSE(context.timing_valid);
  EXPECT_FALSE(context.nodes.at(2U).clockTiming().valid);
  EXPECT_FALSE(context.nodes.at(3U).clockTiming().valid);
}

TEST(FastSTATest, DmpTablePreparationRevalidatesEverySolve)
{
  auto cell = MakeReferenceBufferCell();
  const icts::FastStaPiModel pi{.near_cap_pf = 0.1, .resistance_ohm = 100.0, .far_cap_pf = 0.2};
  const auto reference = icts::FastStaDmpCeff::calcDriverTiming(cell, pi, icts::FastStaTransition::kRise, 0.2);
  ASSERT_TRUE(reference.valid);
  auto& delay = cell.timing_arc.delay_tables.front();
  const auto original_values = delay.values;
  delay.values.front() = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(delay.lookup(0.2, 0.3).has_value());
  EXPECT_FALSE(icts::FastStaDmpCeff::calcDriverTiming(cell, pi, icts::FastStaTransition::kRise, 0.2).valid);
  delay.values = original_values;
  const auto restored = icts::FastStaDmpCeff::calcDriverTiming(cell, pi, icts::FastStaTransition::kRise, 0.2);
  ASSERT_TRUE(restored.valid);
  EXPECT_DOUBLE_EQ(restored.ceff_pf, reference.ceff_pf);
  EXPECT_DOUBLE_EQ(restored.gate_delay_ns, reference.gate_delay_ns);
  EXPECT_DOUBLE_EQ(restored.driver_slew_ns, reference.driver_slew_ns);
  EXPECT_DOUBLE_EQ(restored.driver_waveform_delay_ns, reference.driver_waveform_delay_ns);

  const auto original_axis = delay.axes.front().values;
  std::ranges::reverse(delay.axes.front().values);
  EXPECT_FALSE(delay.lookup(0.2, 0.3).has_value());
  EXPECT_FALSE(icts::FastStaDmpCeff::calcDriverTiming(cell, pi, icts::FastStaTransition::kRise, 0.2).valid);
  delay.axes.front().values = original_axis;
  cell.timing_arc.slew_tables.back().values.clear();
  EXPECT_FALSE(icts::FastStaDmpCeff::calcDriverTiming(cell, pi, icts::FastStaTransition::kFall, 0.2).valid);
  EXPECT_TRUE(icts::FastStaDmpCeff::calcDriverTiming(cell, pi, icts::FastStaTransition::kRise, 0.2).valid);
}

TEST(FastSTATest, SourceBoundaryNetUsesNormalNetLoadAndCapFields)
{
  auto context = MakeTinyContext();
  context.nets.at(0U).editClockState().max_cap_pf = 0.15;

  icts::FastStaParasitics::updateNetLoads(context);

  const auto& source_boundary_net = context.nets.at(0U);
  EXPECT_EQ(source_boundary_net.driver_node_id, context.source_node_id);
  EXPECT_NEAR(source_boundary_net.load_cap_pf, 0.20, 1e-12);
  EXPECT_NEAR(source_boundary_net.clockState().max_cap_pf, 0.15, 1e-12);
  EXPECT_GT(source_boundary_net.load_cap_pf, source_boundary_net.clockState().max_cap_pf);
}

TEST(FastSTATest, PiElmoreReductionPropagatesDownstreamCapAndElmore)
{
  auto context = MakeTinyContext();
  icts::FastStaParasitics::updateNetLoads(context);

  ASSERT_TRUE(icts::FastStaParasitics::reduceToPiElmore(context, 0U));

  const auto& parasitic = context.nets.at(0U).parasitic();
  EXPECT_TRUE(parasitic.valid);
  EXPECT_NEAR(parasitic.total_cap_pf, 0.20, 1e-12);
  EXPECT_NEAR(parasitic.rc_nodes.at(1U).details().downstream_cap_pf, 0.20, 1e-12);
  EXPECT_NEAR(parasitic.rc_nodes.at(1U).details().elmore_delay_ns, 0.02, 1e-12);
}

TEST(FastSTATest, CoupledLateralShareLoadsOnlyTheLateAnalysisAndLeavesTheNominalLoadFact)
{
  auto context = MakeTinyContext();
  // 0.06 pF of nominal wire on the far RC node, half of it lateral.
  auto& far = context.nets.at(0U).editParasitic().rc_nodes.at(1U);
  far.wire_cap_pf = 0.06;
  far.driver_wire_cap_pf = 0.06;
  far.lateral_cap_pf = 0.03;
  icts::FastStaParasitics::updateNetLoads(context);
  ASSERT_TRUE(icts::FastStaParasitics::reduceToPiElmore(context, 0U));

  const auto& parasitic = context.nets.at(0U).parasitic();
  const auto total = [](const icts::FastStaPiModel& pi) -> double { return pi.near_cap_pf + pi.far_cap_pf; };
  EXPECT_NEAR(parasitic.lateral_cap_pf, 0.03, 1e-12);
  EXPECT_NEAR(parasitic.total_cap_pf, 0.26, 1e-12);
  EXPECT_NEAR(context.nets.at(0U).load_cap_pf, 0.26, 1e-12);
  EXPECT_NEAR(total(parasitic.driverPiByTiming().at(0U).at(0U)), 0.26, 1e-12);
  EXPECT_NEAR(total(parasitic.driverPiByTiming().at(1U).at(0U)), 0.29, 1e-12);
  EXPECT_NEAR(parasitic.rc_nodes.at(1U).details().elmore_delay_ns_by_timing.at(0U).at(0U), 0.026, 1e-12);
  EXPECT_NEAR(parasitic.rc_nodes.at(1U).details().elmore_delay_ns_by_timing.at(1U).at(0U), 0.029, 1e-12);
}

TEST(FastSTATest, DirectionalRudyConservesOverlapAndNormalizesByAllPreferredPitches)
{
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 1;
  technology.layers.resize(3);
  technology.layers[0].horizontal = true;
  technology.layers[0].preferred_pitch_dbu = 2;
  technology.layers[1].preferred_pitch_dbu = 5;
  technology.layers[2].horizontal = true;
  technology.layers[2].preferred_pitch_dbu = 4;
  const icts::ClockWireRect die{0, 0, 320, 160};
  EXPECT_FALSE(icts::ClockWireOccupancyMap::build(die, {}, technology));
  const std::array bounds{icts::ClockWireRect{5, 0, 15, 10}, icts::ClockWireRect{10, 5, 20, 5}, icts::ClockWireRect{15, 10, 15, 30}};
  const auto map = icts::ClockWireOccupancyMap::build(die, bounds, technology);
  if (!map) {
    FAIL() << "Expected nonempty directional RUDY map";
  }
  const auto sparse = map->querySegmentOccupancy({0, 5, 10, 5});
  const auto dense = map->querySegmentOccupancy({10, 5, 20, 5});
  EXPECT_DOUBLE_EQ(sparse.horizontal, 5.0 / 75.0);
  EXPECT_DOUBLE_EQ(dense.horizontal, 15.0 / 75.0);
  EXPECT_GT(dense.horizontal, sparse.horizontal);
  EXPECT_DOUBLE_EQ(sparse.vertical, 5.0 / 20.0);
  EXPECT_DOUBLE_EQ(dense.vertical, sparse.vertical);
  const auto horizontal = map->querySegmentOccupancy({5, 5, 25, 5});
  EXPECT_DOUBLE_EQ(horizontal.horizontal, (5.0 + 2 * 15.0) / (4 * 75.0));
  EXPECT_DOUBLE_EQ(horizontal.vertical, 3 * 5.0 / (4 * 20.0));
  const auto vertical = map->querySegmentOccupancy({15, 5, 15, 35});
  EXPECT_DOUBLE_EQ(vertical.vertical, (5.0 / 2 + 20.0) / (3 * 20.0));
  EXPECT_DOUBLE_EQ(map->querySegmentOccupancy({10, 5, 10, 5}).horizontal, dense.horizontal);
}

TEST(FastSTATest, DirectionalRudyExcludesTrackCapacityBelowTheSignalAnchor)
{
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 1;
  technology.layers.resize(3);
  technology.layers[0].order = 1;
  technology.layers[0].horizontal = true;
  technology.layers[0].preferred_pitch_dbu = 2;
  technology.layers[1].order = 3;
  technology.layers[1].preferred_pitch_dbu = 5;
  technology.layers[2].order = 5;
  technology.layers[2].horizontal = true;
  technology.layers[2].preferred_pitch_dbu = 4;
  const icts::ClockWireRect die{0, 0, 320, 160};
  const std::array signals{icts::ClockWireRect{0, 0, 10, 10}};
  const auto all_layers = icts::ClockWireOccupancyMap::build(die, signals, technology);
  const auto signal_layers = icts::ClockWireOccupancyMap::build(die, signals, technology, technology.layers[1].order);
  if (!all_layers || !signal_layers) {
    FAIL() << "Expected occupancy maps with and without a signal anchor";
  }
  const icts::ClockWireRect sample{0, 5, 10, 5};
  const auto all = all_layers->querySegmentOccupancy(sample);
  const auto signal = signal_layers->querySegmentOccupancy(sample);
  EXPECT_DOUBLE_EQ(all.horizontal, 10.0 / 75.0);
  EXPECT_DOUBLE_EQ(signal.horizontal, 10.0 / 25.0);
  EXPECT_DOUBLE_EQ(signal.vertical, 10.0 / 20.0);
  EXPECT_DOUBLE_EQ(signal.vertical, all.vertical);
}

TEST(FastSTATest, DirectionalRudySubtractsTheUnionOfMacroObstructionsPerLayer)
{
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 1;
  technology.clock_stack_top_order = 3U;
  technology.layers.resize(4);
  for (std::size_t i = 0; i < technology.layers.size(); ++i) {
    auto& layer = technology.layers[i];
    layer.id = static_cast<int32_t>(i);
    layer.order = static_cast<uint32_t>(i + 1U);
    layer.horizontal = i != 2U;
    layer.preferred_pitch_dbu = 2;
    layer.macro_bypass_eligible = false;
  }
  const std::array signal{icts::ClockWireRect{0, 5, 30, 5}};
  const std::array obstructions{
      icts::ClockWirePinMetal{0, {8, 0, 14, 10}},  icts::ClockWirePinMetal{0, {12, 0, 16, 10}}, icts::ClockWirePinMetal{0, {20, 0, 40, 10}},
      icts::ClockWirePinMetal{1, {20, 0, 40, 10}}, icts::ClockWirePinMetal{2, {20, 0, 30, 10}},
  };
  const auto map = icts::ClockWireOccupancyMap::build({0, 0, 320, 160}, signal, technology, 1U, obstructions);
  if (!map) {
    FAIL() << "Expected occupancy with partial and full obstructions";
  }
  // The first tile loses 10 units of track length; the second loses 30.
  EXPECT_DOUBLE_EQ(map->querySegmentOccupancy({5, 5, 5, 5}).horizontal, 10.0 / 90.0);
  EXPECT_DOUBLE_EQ(map->querySegmentOccupancy({15, 5, 15, 5}).horizontal, 10.0 / 70.0);
  const auto full = map->querySegmentOccupancy({25, 5, 25, 5});
  EXPECT_DOUBLE_EQ(full.horizontal, 1.0);
  EXPECT_DOUBLE_EQ(full.vertical, 0.0);
  EXPECT_DOUBLE_EQ(map->querySegmentOccupancy({35, 5, 35, 5}).horizontal, 0.0);
}

TEST(FastSTATest, DirectionalRudyScanlineMatchesBoostPolygonTileBits)
{
  namespace bp = boost::polygon;
  constexpr int extent = 641;
  constexpr int bins = 32;
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 1;
  technology.layers.resize(3U);
  std::vector<icts::ClockWirePinMetal> obstructions;
  std::array<std::vector<bp::rectangle_data<int64_t>>, 3> reference_rects;
  for (std::size_t i = 0U; i < technology.layers.size(); ++i) {
    auto& layer = technology.layers[i];
    layer.id = static_cast<int32_t>(i);
    layer.horizontal = i != 1U;
    layer.preferred_pitch_dbu = 2 + static_cast<int>(i);
    bp::polygon_90_set_data<int64_t> reference;
    for (int n = 0; n < 384; ++n) {
      const int x = (113 * n + 7 * layer.id) % 653 - 8;
      const int y = (47 * n + 11 * layer.id) % 661 - 10;
      const icts::ClockWireRect box{x, y, x + 3 + n % 29, y + 7 + n % 31};
      obstructions.push_back({layer.id, box});
      reference.insert(bp::rectangle_data<int64_t>(box.xmin, box.ymin, box.xmax, box.ymax));
    }
    // Coincident corners with an opening and a closing edge at the same ordinate.
    for (const auto& box : {icts::ClockWireRect{60, 60, 80, 80}, icts::ClockWireRect{80, 80, 100, 100}}) {
      obstructions.push_back({layer.id, box});
      reference.insert(bp::rectangle_data<int64_t>(box.xmin, box.ymin, box.xmax, box.ymax));
    }
    reference.get_rectangles(reference_rects[i]);
  }
  const icts::ClockWireRect die{0, 0, extent, extent};
  const std::array signals{die};
  const auto serial = icts::ClockWireOccupancyMap::build(die, signals, technology, {}, obstructions, 1);
  const auto parallel = icts::ClockWireOccupancyMap::build(die, signals, technology, {}, obstructions, 4);
  ASSERT_TRUE(serial && parallel);
  const auto overlap = [](int64_t low, int64_t high, int tile) {
    return std::max(0.0L, std::min(static_cast<long double>(high) * bins / extent, static_cast<long double>(tile + 1))
                              - std::max(static_cast<long double>(low) * bins / extent, static_cast<long double>(tile)));
  };
  const double tile_span = static_cast<double>(extent) / bins;
  const double demand = extent * static_cast<double>(1.0L / bins / bins);
  const auto bits = [](double value) { return std::bit_cast<uint64_t>(value); };
  for (int row = 0; row < bins; ++row) {
    for (int column = 0; column < bins; ++column) {
      icts::ClockWireOccupancy capacity;
      for (std::size_t i = 0U; i < technology.layers.size(); ++i) {
        const auto& layer = technology.layers[i];
        long double blocked = 0.0L;
        for (const auto& rect : reference_rects[i]) {
          blocked += overlap(bp::yl(rect), bp::yh(rect), row) * overlap(bp::xl(rect), bp::xh(rect), column);
        }
        auto& tracks = layer.horizontal ? capacity.horizontal : capacity.vertical;
        tracks += (tile_span * tile_span / layer.preferred_pitch_dbu) * static_cast<double>(std::max(0.0L, 1.0L - blocked));
      }
      const auto x = static_cast<int>((column + 0.5) * tile_span);
      const auto y = static_cast<int>((row + 0.5) * tile_span);
      const auto ref = [&](double tracks) { return bits(demand >= tracks ? 1.0 : demand / tracks); };
      for (const auto* map : {&*serial, &*parallel}) {
        const auto tile = map->querySegmentOccupancy({x, y, x, y});
        EXPECT_EQ(bits(tile.horizontal), ref(capacity.horizontal)) << row << "," << column;
        EXPECT_EQ(bits(tile.vertical), ref(capacity.vertical)) << row << "," << column;
      }
    }
  }
  std::vector<icts::ClockWireRect> many_signals;
  for (int i = 0; i < 5000; ++i) {
    const int x = (31 * i) % extent;
    const int y = (17 * i) % extent;
    many_signals.push_back({x, y, x + i % 7, y + i % 3});
  }
  const auto serial_demand = icts::ClockWireOccupancyMap::build(die, many_signals, technology, {}, obstructions, 1);
  const auto parallel_demand = icts::ClockWireOccupancyMap::build(die, many_signals, technology, {}, obstructions, 4);
  ASSERT_TRUE(serial_demand && parallel_demand);
  for (int y = 10; y < extent; y += 20) {
    for (int x = 10; x < extent; x += 20) {
      const auto lhs = serial_demand->querySegmentOccupancy({x, y, x, y});
      const auto rhs = parallel_demand->querySegmentOccupancy({x, y, x, y});
      EXPECT_EQ(bits(lhs.horizontal), bits(rhs.horizontal));
      EXPECT_EQ(bits(lhs.vertical), bits(rhs.vertical));
    }
  }
}

TEST(FastSTATest, SpatialMetalCapAddsTheUpperFaceAndOnlyRepeatsCoplanarCap)
{
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = 1;
  technology.layers.resize(3);
  technology.layers[0].preferred_pitch_dbu = 5;
  technology.layers[1].horizontal = true;
  technology.layers[1].preferred_pitch_dbu = 2;
  technology.layers[1].area_capacitance_pf_per_um2 = 0.001;
  technology.layers[1].edge_capacitance_pf_per_um = 0.002;
  technology.layers[2].preferred_pitch_dbu = 5;
  const std::array signals{icts::ClockWireRect{0, 0, 10, 10}, icts::ClockWireRect{10, 0, 20, 10}, icts::ClockWireRect{10, 0, 20, 10}};
  const auto map = icts::ClockWireOccupancyMap::build({0, 0, 320, 160}, signals, technology);
  if (!map) {
    FAIL() << "Expected nonempty spatial capacitance fixture";
  }
  const auto check = [&](int offset, const icts::ClockWireOccupancyMap* occupancy, double vertical, double coplanar, double late_increment) -> void {
    auto context = MakeTinyContext();
    auto& parasitic = context.nets.front().editParasitic();
    parasitic.rc_nodes[0].location = {offset + 2, 5};
    parasitic.rc_nodes[1].location = {offset + 7, 5};
    const std::vector<icts::ClockWireMetal> metal{{0U, 1U, {2LL * (offset + 1), 8, 2LL * (offset + 8), 12}}};
    ASSERT_TRUE(icts::FastStaClockWire::assignMetalCapacitance(technology, metal, parasitic, occupancy));
    const double isolated = 14 * 0.001 + 18 * 0.002;
    const double physical = isolated + vertical + coplanar;
    const auto& edge = parasitic.rc_edges.front();
    if (occupancy == nullptr) {
      EXPECT_EQ(edge.capacitance_pf, isolated);
      EXPECT_EQ(parasitic.rc_nodes[0].lateral_cap_pf, late_increment / 2);
    }
    EXPECT_DOUBLE_EQ(edge.ground_capacitance_pf, isolated);
    EXPECT_DOUBLE_EQ(edge.capacitance_pf, physical);
    EXPECT_DOUBLE_EQ(edge.driver_capacitance_pf, physical);
    EXPECT_DOUBLE_EQ(edge.coupling_capacitance_pf, vertical + coplanar);
    EXPECT_DOUBLE_EQ(parasitic.rc_nodes[1].lateral_cap_pf, late_increment / 2);
    icts::FastStaParasitics::updateNetLoads(context);
    ASSERT_TRUE(icts::FastStaParasitics::reduceToPiElmore(context, 0U));
    const auto total = [](const icts::FastStaPiModel& pi) -> double { return pi.near_cap_pf + pi.far_cap_pf; };
    EXPECT_NEAR(context.nets.front().load_cap_pf, 0.20 + physical, 1e-12);
    EXPECT_NEAR(total(parasitic.driverPiByTiming()[0][0]), 0.20 + physical, 1e-12);
    EXPECT_NEAR(total(parasitic.driverPiByTiming()[1][0]), 0.20 + physical + late_increment, 1e-12);
  };
  check(0, nullptr, 0.0, 0.0, 18 * 0.002);
  check(0, &*map, (10.0 / 40.0) * 14 * 0.001, (10.0 / 50.0) * 18 * 0.002, (10.0 / 50.0) * 18 * 0.002);
  check(10, &*map, (20.0 / 40.0) * 14 * 0.001, (20.0 / 50.0) * 18 * 0.002, (20.0 / 50.0) * 18 * 0.002);
  technology.layers[1].height_dbu = 3;
  technology.layers[1].thickness_dbu = 2;
  technology.layers[1].spacing_dbu = 4;
  const double sidewall = (20.0 / 50.0) * 18 * 0.001 * 3 * 2 / 4;
  check(10, &*map, (20.0 / 40.0) * 14 * 0.001, sidewall, sidewall);
}

TEST(FastSTATest, SkewAddsTheOppositeCornerSpreadBelowTheDivergencePin)
{
  auto context = MakeTinyContext();
  context.clock_source_node_ids = {0U};
  context.nodes.push_back(
      MakeNode(icts::FastStaNodeKind::kSink, "other/CLK", "other", "CLK", "", icts::FastStaPoint{.x_dbu = 2000, .y_dbu = 1000}, 0.10, 1U, {}));
  context.nets.at(1U).mutableLoads().push_back(4U);
  const auto set = [&](icts::FastStaNodeId id, double early_ns, double late_ns) -> void {
    auto& node = context.nodes.at(id);
    node.editSide().early_timing.at(0U) = icts::FastStaTimingPoint{.arrival_ns = early_ns, .slew_ns = 0.01, .valid = true};
    node.editSide().late_timing.at(0U) = icts::FastStaTimingPoint{.arrival_ns = late_ns, .slew_ns = 0.01, .valid = true};
    node.setClockTiming(node.side().late_timing.at(0U));
  };
  set(0U, 0.0, 0.0);
  set(1U, 0.0, 0.0);
  set(2U, 0.40, 0.50);  // The shared driver output: its 0.10 corner gap is common to both sinks.
  set(3U, 0.85, 1.00);
  set(4U, 0.70, 0.95);

  const auto skew = icts::FastStaTiming::calcSkew(context);
  ASSERT_TRUE(skew.valid);
  EXPECT_NEAR(skew.max_arrival_ns, 1.00, 1e-12);
  EXPECT_NEAR(skew.min_arrival_ns, 0.95, 1e-12);
  // Late sink 3 against early sink 4, less the shared gap: 1.00 - 0.70 - 0.10.
  // Same-corner spreads are 0.05 (late) and 0.15 (early).
  EXPECT_NEAR(skew.skew_ns, 0.20, 1e-12);

  // With no corner gap below the divergence pin the same-corner spread remains.
  set(3U, 0.90, 1.00);
  set(4U, 0.85, 0.95);
  EXPECT_NEAR(icts::FastStaTiming::calcSkew(context).skew_ns, 0.05, 1e-12);
}

TEST(FastSTATest, TimingAndPowerUpdateContext)
{
  auto context = MakeTinyContext();

  ASSERT_TRUE(icts::FastStaTiming::update(context));
  EXPECT_TRUE(context.skew.valid);
  EXPECT_EQ(context.skew.max_sink_name, "sink/CLK");
  EXPECT_GT(context.nodes.at(3U).clockTiming().arrival_ns, 0.0);
  EXPECT_TRUE(icts::FastStaPower::update(context));
  EXPECT_NEAR(context.power.area_um2, 1.5, 1e-12);
  EXPECT_GT(context.power.switching_power_w, 0.0);
  EXPECT_GT(context.power.internal_power_w, 0.0);
  EXPECT_NEAR(context.power.leakage_power_w, 0.01, 1e-12);
}

TEST(FastSTATest, PowerUpdateRejectsMissingInternalPowerTable)
{
  auto context = MakeTinyContext();
  ASSERT_TRUE(icts::FastStaTiming::update(context));
  context.liberty_cell_by_master.at("BUF_X1").timing_arc.internal_power_tables.clear();

  EXPECT_FALSE(icts::FastStaPower::update(context));
  EXPECT_FALSE(context.power_valid);
  EXPECT_DOUBLE_EQ(context.power.total_power_w, 0.0);
}

TEST(FastSTATest, PowerUpdateRejectsMalformedInternalPowerTable)
{
  auto context = MakeTinyContext();
  ASSERT_TRUE(icts::FastStaTiming::update(context));
  auto& power_table = context.liberty_cell_by_master.at("BUF_X1").timing_arc.internal_power_tables.front();
  power_table.values.pop_back();

  EXPECT_FALSE(icts::FastStaPower::update(context));
  EXPECT_FALSE(context.power_valid);
  EXPECT_DOUBLE_EQ(context.power.total_power_w, 0.0);
}

TEST(FastSTATest, PowerUpdateClampsNegativeInternalPowerEnergy)
{
  auto context = MakeTinyContext();
  ASSERT_TRUE(icts::FastStaTiming::update(context));
  auto& power_table = context.liberty_cell_by_master.at("BUF_X1").timing_arc.internal_power_tables.front();
  std::ranges::fill(power_table.values, -1.0);

  // Internal energy is non-negative by definition: negative characterization entries
  // are clamped to zero instead of dropping the whole clock's power.
  EXPECT_TRUE(icts::FastStaPower::update(context));
  EXPECT_TRUE(context.power_valid);
  EXPECT_DOUBLE_EQ(context.power.total_power_w, 0.01003);
}

TEST(FastSTATest, PowerUpdateRejectsUnavailableLeakagePower)
{
  auto context = MakeTinyContext();
  ASSERT_TRUE(icts::FastStaTiming::update(context));
  context.liberty_cell_by_master.at("BUF_X1").leakage_power_w = std::nullopt;

  EXPECT_FALSE(icts::FastStaPower::update(context));
  EXPECT_FALSE(context.power_valid);
  EXPECT_DOUBLE_EQ(context.power.total_power_w, 0.0);
}

TEST(FastSTATest, PowerUpdateAcceptsExplicitZeroPowerData)
{
  auto context = MakeTinyContext();
  ASSERT_TRUE(icts::FastStaTiming::update(context));
  auto& cell = context.liberty_cell_by_master.at("BUF_X1");
  cell.leakage_power_w = 0.0;
  for (auto& power_table : cell.timing_arc.internal_power_tables) {
    std::ranges::fill(power_table.values, 0.0);
  }

  EXPECT_TRUE(icts::FastStaPower::update(context));
  EXPECT_TRUE(context.power_valid);
  EXPECT_DOUBLE_EQ(context.power.internal_power_w, 0.0);
  EXPECT_DOUBLE_EQ(context.power.leakage_power_w, 0.0);
}

auto MakeMultiClockMux(unsigned depth_a, unsigned depth_b, bool prebound = false) -> icts::FastStaContext
{
  using Kind = icts::FastStaNodeKind;
  constexpr auto none = icts::kInvalidFastStaNetId;
  icts::FastStaContext context;
  // Keep the original endpoint IDs fixed and give clk_b the lower source ID.
  context.nodes = {
      MakeNode(Kind::kSource, "clk_b", "", "clk_b", "", {}, 0, none, {}),
      MakeNode(Kind::kSource, "clk_a", "", "clk_a", "", {}, 0, none, {}),
      MakeNode(Kind::kSink, "mux/A", "mux", "A", "MUX", {}, 0.2, none, {}),
      MakeNode(prebound ? Kind::kBufferInput : Kind::kSink, "mux/B", "mux", "B", "MUX", {}, 0.2, none, {}),
      MakeNode(Kind::kBufferOutput, "mux/Y", "mux", "Y", "MUX", {}, 0, none, {}),
      MakeNode(Kind::kSink, "sink/CK", "sink", "CK", "", {}, 0.1, none, {}),
      MakeNode(Kind::kSink, "sink/D", "sink", "D", "", {}, 0.1, none, {}),
  };
  for (const auto id : {0U, 1U}) {
    context.nodes.at(id).top_level = true;
    auto& clock = context.constraints.clocks.emplace_back();
    clock.clock_name = context.nodes.at(id).name();
    clock.targets = {{icts::SdcObjectKind::kPort, clock.clock_name}};
    clock.period_ns = 10.0;
    clock.period_resolved = clock.waveform_resolved = true;
    clock.waveform_ns = {0.0, 5.0};
  }
  context.constraints.clock_groups.emplace_back().groups = {{"clk_a"}, {"clk_b"}};
  if (prebound) {
    context.buffer_input_node_id_by_inst["mux"] = 3U;
    context.buffer_output_node_id_by_inst["mux"] = 4U;
  }
  auto buffer = MakeReferenceBufferCell();
  buffer.timing_arc.positive_unate = true;
  buffer.timing_arcs = {buffer.timing_arc};
  context.liberty_cell_by_master["BUF_X1"] = buffer;
  auto mux = buffer;
  mux.cell_master = "MUX";
  mux.timing_arcs.push_back(buffer.timing_arc);
  mux.timing_arcs.back().from_port = "B";
  context.liberty_cell_by_master["MUX"] = mux;
  context.nodes.at(4U).setLogicFunction("(A * !S) + (B * S)");
  const auto arc = [&](icts::FastStaNodeId from, icts::FastStaNodeId to) {
    const auto& input = context.nodes.at(from);
    context.editLogicGraph().arcs.push_back({.from_node_id = icts::FastStaPointIndexOf(from),
                                             .to_node_id = icts::FastStaPointIndexOf(to),
                                             .cell_master = context.intern(input.cellMaster()),
                                             .from_port = context.intern(input.pinName()),
                                             .to_port = context.intern("Y"),
                                             .positive_unate = true});
  };
  const auto wire = [&](icts::FastStaNodeId from, icts::FastStaNodeId to) {
    context.nodes.at(from).output_net_ids.push_back(context.nets.size());
    context.nodes.at(to).incoming_net_id = context.nets.size();
    context.nets.push_back(MakeNet("net_" + std::to_string(from), from, {to}, 1.0));
  };
  const auto path = [&](icts::FastStaNodeId source, unsigned depth, icts::FastStaNodeId input) {
    for (unsigned i = 0; i < depth; ++i) {
      const auto id = context.nodes.size();
      const auto name = "buf_" + std::to_string(id);
      context.nodes.push_back(MakeNode(Kind::kSink, name + "/A", name, "A", "BUF_X1", {}, 0.2, none, {}));
      context.nodes.push_back(MakeNode(Kind::kBufferOutput, name + "/Y", name, "Y", "BUF_X1", {}, 0, none, {}));
      wire(source, id);
      arc(id, id + 1);
      source = id + 1;
    }
    wire(source, input);
    arc(input, 4U);
  };
  path(1U, depth_a, 2U);
  path(0U, depth_b, 3U);
  wire(4U, 5U);
  for (auto& node : context.nodes) {
    node.setPortName(node.pinName());
    node.domain = icts::FastStaNodeDomain::kLogic;
  }
  return context;
}

TEST(FastSTATest, UnownedMultiClockMuxDomainIsInvariantAcrossBufferDepthChanges)
{
  using Phase = icts::FastStaGateBatch::Phase;
  icts::FastStaGateBatch batch;
  for (const auto& [phase, a, b] : {std::tuple{Phase::kInput, 0U, 0U}, std::tuple{Phase::kReference, 2U, 0U}, std::tuple{Phase::kTrial, 0U, 2U}}) {
    SCOPED_TRACE(::testing::Message() << "depths " << a << "/" << b);
    auto context = MakeMultiClockMux(a, b);
    const auto error = icts::FastStaConstraints::prepare(context);
    ASSERT_FALSE(error) << error.value_or("");
    EXPECT_EQ(context.clock_source_node_ids, (std::vector<icts::FastStaNodeId>{0U, 1U}));
    EXPECT_EQ(context.buffer_input_node_id_by_inst.at("mux"), 2U);
    EXPECT_EQ(context.nodes.at(4U).side().clock_name, "clk_a");
    EXPECT_EQ(context.nodes.at(5U).side().clock_name, "clk_a");

    // Only events on the original pins participate. A domain flip exempts
    // the clk_a launch and loses the setup key between gate batch phases.
    batch.begin(phase, 7U);
    const icts::FastStaTimingCheck check{.data_node_id = 6U, .clock_node_id = 5U};
    const icts::FastStaTimingPoint capture{.clock = &context.nodes.at(check.clock_node_id).side().clock_name};
    for (const auto source : {0U, 1U}) {
      const icts::FastStaTimingPoint launch{.clock = &context.nodes.at(source).side().clock_name};
      const auto rule = icts::FastStaEvents::rule(context, check, icts::FastStaTransition::kRise, launch, capture);
      EXPECT_EQ(rule.exempt, source == 0U);
      if (!rule.exempt) {
        const icts::FastStaGateBatch::Group group{launch.clockName(), capture.clockName(), icts::FastStaLaunchRole::kRegister, check.kind, false, false, false, 0};
        batch.observe(group, check.data_node_id, check.clock_node_id + 1U, 0U, 0.5, 0.5, 0.5, 0.0, rule.status, source);
      }
    }
    ASSERT_TRUE(batch.finish()) << batch.reason;
    EXPECT_EQ(batch.count, 1U);
    EXPECT_TRUE(batch.reason.empty()) << batch.reason;
  }
}

TEST(FastSTATest, PreboundMultiClockMuxDoesNotLeakEarlierCanonicalClock)
{
  auto context = MakeMultiClockMux(0U, 2U, true);
  const auto error = icts::FastStaConstraints::prepare(context);
  ASSERT_FALSE(error) << error.value_or("");
  EXPECT_EQ(context.nodes.at(2U).side().clock_name, "clk_a");
  EXPECT_EQ(context.nodes.at(4U).side().clock_name, "clk_b");
  EXPECT_EQ(context.nodes.at(5U).side().clock_name, "clk_b");
  EXPECT_FALSE(context.clock_cell_output_by_input.contains(2U));
  const auto& inputs = context.clock_cell_inputs_by_output.at(4U);
  ASSERT_EQ(inputs.size(), 1U);
  EXPECT_EQ(inputs.front().input_node_id, 3U);
}

TEST(FastSTATest, CaseDisabledPreboundMuxInputDoesNotPropagateToSink)
{
  auto context = MakeMultiClockMux(0U, 0U);
  context.nodes.at(2U).kind = icts::FastStaNodeKind::kBufferInput;
  context.buffer_input_node_id_by_inst["mux"] = 2U;
  context.buffer_output_node_id_by_inst["mux"] = 4U;
  context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kSink, "mux/S", "mux", "S", "MUX", {}, 0, icts::kInvalidFastStaNetId, {}));
  context.constraints.case_analyses = {{.value = icts::SdcCaseValue::kOne, .objects = {{icts::SdcObjectKind::kPin, "mux/S"}}}};

  const auto error = icts::FastStaConstraints::prepare(context);
  ASSERT_FALSE(error) << error.value_or("");
  EXPECT_EQ(context.nodes.at(2U).side().clock_name, "clk_a");
  EXPECT_FALSE(context.clock_cell_output_by_input.contains(2U));
  EXPECT_EQ(context.buffer_input_node_id_by_inst.at("mux"), 3U);
  EXPECT_EQ(context.nodes.at(4U).side().clock_name, "clk_b");
  EXPECT_EQ(context.nodes.at(5U).side().clock_name, "clk_b");
}

TEST(FastSTATest, PromotedGeneratedClocksRespectCanonicalOrderAndPreboundInputs)
{
  for (const bool prebound : {false, true}) {
    auto context = MakeMultiClockMux(2U, 0U, prebound);
    auto& clocks = context.constraints.clocks;
    auto master = clocks.front();
    master.clock_name = "master";
    master.targets = {{icts::SdcObjectKind::kPort, "master"}};
    const auto master_id = context.nodes.size();
    context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kSource, "master", "", "master", "", {}, 0, icts::kInvalidFastStaNetId, {}));
    context.nodes.back().top_level = true;
    // Leave the generated targets disconnected from the master, as at a PLL boundary.
    for (auto& clock : clocks) {
      if (prebound && clock.clock_name == "clk_a") {
        continue;
      }
      clock.kind = icts::SdcClockDecl::Kind::kGenerated;
      clock.generated_sources = master.targets;
      clock.period_resolved = clock.waveform_resolved = false;
    }
    clocks.push_back(master);
    const auto error = icts::FastStaConstraints::prepare(context);
    ASSERT_FALSE(error) << error.value_or("");
    EXPECT_EQ(context.clock_source_node_ids, (std::vector<icts::FastStaNodeId>{0U, 1U, master_id}));
    EXPECT_EQ(context.nodes.at(5U).side().clock_name, prebound ? "clk_b" : "clk_a");
  }
}

TEST(FastSTATest, DeferredMuxInputRejoinsSameClockOrReplacesUnreachableBinding)
{
  for (const bool reachable : {true, false}) {
    auto context = MakeMultiClockMux(0U, 2U, true);
    auto& clocks = context.constraints.clocks;
    if (reachable) {
      clocks.back().targets.push_back(clocks.front().targets.front());
    }
    clocks.erase(clocks.begin());
    context.constraints.clock_groups.clear();
    const auto error = icts::FastStaConstraints::prepare(context);
    ASSERT_FALSE(error) << error.value_or("");
    EXPECT_EQ(context.nodes.at(5U).side().clock_name, "clk_a");
    EXPECT_EQ(context.buffer_input_node_id_by_inst.at("mux"), reachable ? 3U : 2U);
    EXPECT_EQ(context.clock_cell_inputs_by_output.at(4U).size(), reachable ? 2U : 1U);
    EXPECT_TRUE(context.clock_cell_output_by_input.contains(2U));
  }
}

TEST(FastSTATest, GeneratedClockOnDeferredMuxOutputKeepsPhysicalInputArc)
{
  auto context = MakeMultiClockMux(0U, 0U, true);
  // Replace clk_b with a generated clock at Y, leaving the pre-bound B unreachable.
  context.constraints.clock_groups.clear();
  context.constraints.clocks.front() = {.kind = icts::SdcClockDecl::Kind::kGenerated,
                                        .clock_name = "clk_mux",
                                        .targets = {{icts::SdcObjectKind::kPin, "mux/Y"}},
                                        .generated_sources = {{icts::SdcObjectKind::kPort, "clk_a"}}};

  const auto error = icts::FastStaConstraints::prepare(context);
  ASSERT_FALSE(error) << error.value_or("");
  EXPECT_EQ(context.clock_source_node_ids, (std::vector<icts::FastStaNodeId>{1U}));
  EXPECT_EQ(context.buffer_input_node_id_by_inst.at("mux"), 2U);
  ASSERT_TRUE(context.clock_cell_output_by_input.contains(2U));
  EXPECT_EQ(context.clock_cell_output_by_input.at(2U), (icts::FastStaClockOutputIds{4U}));
  EXPECT_EQ(context.nodes.at(4U).side().clock_name, "clk_mux");
  EXPECT_EQ(context.nodes.at(5U).side().clock_name, "clk_mux");
}

TEST(FastSTATest, ReconvergentSameClockMuxPropagatesBothUnpinnedInputsAndBlocksCaseDisabledInput)
{
  auto make_inv_cell = []() -> icts::FastStaLibertyCell {
    auto inv = MakeReferenceBufferCell();
    inv.cell_master = "INV_X1";
    inv.timing_arc.positive_unate = false;
    inv.timing_arc.negative_unate = true;
    inv.timing_arcs = {inv.timing_arc};
    return inv;
  };
  auto make_mux_cell = []() -> icts::FastStaLibertyCell {
    auto mux = MakeReferenceBufferCell();
    mux.cell_master = "MUX_X1";
    auto arc_a = mux.timing_arc;
    arc_a.from_port = "A";
    arc_a.to_port = "Y";
    arc_a.positive_unate = true;
    auto arc_b = arc_a;
    arc_b.from_port = "B";
    mux.input_port = "B";
    mux.timing_arc = arc_b;
    mux.timing_arcs = {arc_a, arc_b};
    return mux;
  };
  auto make_mux_context = [&](std::optional<bool> pin_s0_case) -> icts::FastStaContext {
    icts::FastStaContext context;
    context.clock_name = "clk";
    context.clock_net_name = "clk";
    context.clock_period_ns = 10.0;
    context.root_input_slew_ns = 0.1;
    context.liberty_cell_by_master["INV_X1"] = make_inv_cell();
    context.liberty_cell_by_master["MUX_X1"] = make_mux_cell();
    context.source_node_id = 0U;
    context.clock_source_node_ids = {0U};
    context.nodes = {
        MakeNode(icts::FastStaNodeKind::kSource, "clk", "", "clk", "", {}, 0.0, icts::kInvalidFastStaNetId, {0U}),
        MakeNode(icts::FastStaNodeKind::kBufferInput, "u_inv/A", "u_inv", "A", "INV_X1", {}, 0.2, 0U, {}),
        MakeNode(icts::FastStaNodeKind::kBufferOutput, "u_inv/Y", "u_inv", "Y", "INV_X1", {}, 0.0, icts::kInvalidFastStaNetId, {1U}),
        MakeNode(icts::FastStaNodeKind::kSink, "u_mux/A", "u_mux", "A", "MUX_X1", {}, 0.2, 1U, {}),
        MakeNode(icts::FastStaNodeKind::kBufferInput, "u_mux/B", "u_mux", "B", "MUX_X1", {}, 0.2, 0U, {}),
        MakeNode(icts::FastStaNodeKind::kBufferOutput, "u_mux/Y", "u_mux", "Y", "MUX_X1", {}, 0.0, icts::kInvalidFastStaNetId, {2U}),
        MakeNode(icts::FastStaNodeKind::kSink, "sink/CK", "sink", "CK", "", {}, 0.1, 2U, {}),
        MakeNode(icts::FastStaNodeKind::kSink, "u_mux/S0", "u_mux", "S0", "MUX_X1", {}, 0.0, icts::kInvalidFastStaNetId, {}),
    };
    context.nodes.at(5U).setLogicFunction("(A * !S0) + (B * S0)");
    context.nodes.at(7U).domain = icts::FastStaNodeDomain::kLogic;
    for (icts::FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
      context.nodes.at(id).setPortName(context.nodes.at(id).pinName());
      context.node_id_by_name.emplace(context.nodes.at(id).name(), id);
    }
    context.buffer_input_node_id_by_inst = {{"u_inv", 1U}};
    context.buffer_output_node_id_by_inst = {{"u_inv", 2U}};
    if (!pin_s0_case.has_value()) {
      context.buffer_input_node_id_by_inst.emplace("u_mux", 4U);
      context.buffer_output_node_id_by_inst.emplace("u_mux", 5U);
    } else {
      context.nodes.at(4U).kind = icts::FastStaNodeKind::kSink;
    }
    context.initial_buffer_inputs = context.buffer_input_node_id_by_inst;
    context.initial_buffer_outputs = context.buffer_output_node_id_by_inst;
    context.owner_clock_scope_available = true;
    context.owned_clock_node_ids = {0U, 1U, 4U, 5U, 6U};
    context.owned_clock_sink_node_ids = {6U};
    context.editLogicGraph().arcs = {
        {.from_node_id = 1U,
         .to_node_id = 2U,
         .cell_master = context.intern("INV_X1"),
         .from_port = context.intern("A"),
         .to_port = context.intern("Y"),
         .negative_unate = true},
        {.from_node_id = 3U,
         .to_node_id = 5U,
         .cell_master = context.intern("MUX_X1"),
         .from_port = context.intern("A"),
         .to_port = context.intern("Y"),
         .positive_unate = true},
        {.from_node_id = 4U,
         .to_node_id = 5U,
         .cell_master = context.intern("MUX_X1"),
         .from_port = context.intern("B"),
         .to_port = context.intern("Y"),
         .positive_unate = true},
    };
    auto make_net = [](std::string name, icts::FastStaNodeId driver, std::vector<icts::FastStaNodeId> loads, double wire_delay_ns) -> icts::FastStaNet {
      icts::FastStaNet net;
      net.setName(std::move(name));
      net.setDriver(driver);
      net.mutableLoads() = loads;
      net.editLoadRcNodes().resize(loads.size());
      for (std::size_t idx = 0U; idx < loads.size(); ++idx) {
        net.editLoadRcNodes().at(idx) = idx;
        net.editParasitic().rc_nodes.push_back(MakeRcNode("rc_" + std::to_string(idx), 0.05, 0.2, 0.25, wire_delay_ns, loads.at(idx)));
      }
      net.editParasitic().pi = icts::FastStaPiModel{.near_cap_pf = 0.05, .resistance_ohm = 100.0, .far_cap_pf = 0.20};
      net.editParasitic().editDriverPiByTiming() = {{{{net.parasitic().pi, net.parasitic().pi}}, {{net.parasitic().pi, net.parasitic().pi}}}};
      net.editParasitic().pre_reduced_pi_elmore = true;
      net.editParasitic().valid = true;
      return net;
    };
    context.nets = {
        make_net("clk", 0U, {1U, 4U}, 0.01),
        make_net("n_inv", 2U, {3U}, 0.01),
        make_net("n_mux", 5U, {6U}, 0.01),
    };
    for (icts::FastStaNetId id = 0U; id < context.nets.size(); ++id) {
      context.net_id_by_name.emplace(context.nets.at(id).name(), id);
    }
    icts::SdcClockDecl clk_decl;
    clk_decl.kind = icts::SdcClockDecl::Kind::kPrimary;
    clk_decl.clock_name = "clk";
    clk_decl.period_ns = 10.0;
    clk_decl.period_resolved = true;
    clk_decl.waveform_ns = {0.0, 5.0};
    clk_decl.waveform_resolved = true;
    clk_decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}};
    context.constraints.clocks = {std::move(clk_decl)};
    context.constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};
    if (pin_s0_case.has_value()) {
      context.constraints.case_analyses
          = {{.value = *pin_s0_case ? icts::SdcCaseValue::kOne : icts::SdcCaseValue::kZero, .objects = {{icts::SdcObjectKind::kPin, "u_mux/S0"}}}};
    }
    return context;
  };

  double unpinned_arrival_ns = 0.0;
  for (const bool clock_only : {false, true}) {
    auto unpinned = make_mux_context(std::nullopt);
    const auto failure = icts::FastStaConstraints::prepare(unpinned);
    ASSERT_FALSE(failure.has_value()) << failure.value_or("");
    EXPECT_EQ(unpinned.nodes.at(3U).kind, icts::FastStaNodeKind::kBufferInput);
    ASSERT_TRUE(unpinned.clock_cell_inputs_by_output.contains(5U));
    EXPECT_EQ(unpinned.clock_cell_inputs_by_output.at(5U).size(), 2U);
    EXPECT_NE(std::ranges::find(unpinned.owned_clock_node_ids, 2U), unpinned.owned_clock_node_ids.end());
    EXPECT_NE(std::ranges::find(unpinned.owned_clock_node_ids, 3U), unpinned.owned_clock_node_ids.end());
    EXPECT_EQ(unpinned.clock_cell_output_by_input.at(3U).front(), 5U);
    EXPECT_EQ(unpinned.clock_cell_output_by_input.at(4U).front(), 5U);

    icts::fast_sta::SeedClockSources(unpinned);
    std::queue<icts::FastStaNodeId> ready;
    ready.push(0U);
    icts::fast_sta::PropagateReadyQueue(unpinned, ready, clock_only);
    const auto& sink = unpinned.nodes.at(6U);
    ASSERT_TRUE(sink.side().late_timing.at(0U).valid);
    ASSERT_TRUE(sink.side().late_timing.at(1U).valid);
    // Inverted 2-hop branch A flips source edges and is strictly later than 1-hop branch B.
    EXPECT_EQ(sink.side().late_timing.at(0U).launch_clock_transition, icts::FastStaTransition::kFall);
    EXPECT_EQ(sink.side().late_timing.at(1U).launch_clock_transition, icts::FastStaTransition::kRise);
    unpinned_arrival_ns = sink.side().late_timing.at(1U).arrival_ns;
    EXPECT_GT(unpinned_arrival_ns, 0.2);
  }

  auto pinned_a = make_mux_context(false);
  const auto pinned_a_failure = icts::FastStaConstraints::prepare(pinned_a);
  ASSERT_FALSE(pinned_a_failure.has_value()) << pinned_a_failure.value_or("");
  EXPECT_EQ(pinned_a.nodes.at(3U).kind, icts::FastStaNodeKind::kBufferInput);
  EXPECT_EQ(pinned_a.nodes.at(4U).kind, icts::FastStaNodeKind::kSink);
  ASSERT_TRUE(pinned_a.clock_cell_inputs_by_output.contains(5U));
  EXPECT_EQ(pinned_a.clock_cell_inputs_by_output.at(5U).size(), 1U);
  EXPECT_EQ(pinned_a.clock_cell_inputs_by_output.at(5U).front().input_node_id, 3U);

  auto pinned_b = make_mux_context(true);
  const auto pinned_b_failure = icts::FastStaConstraints::prepare(pinned_b);
  ASSERT_FALSE(pinned_b_failure.has_value()) << pinned_b_failure.value_or("");
  EXPECT_EQ(pinned_b.nodes.at(4U).kind, icts::FastStaNodeKind::kBufferInput);
  ASSERT_TRUE(pinned_b.clock_cell_inputs_by_output.contains(5U));
  EXPECT_EQ(pinned_b.clock_cell_inputs_by_output.at(5U).size(), 1U);
  EXPECT_EQ(pinned_b.clock_cell_inputs_by_output.at(5U).front().input_node_id, 4U);
  icts::fast_sta::SeedClockSources(pinned_b);
  std::queue<icts::FastStaNodeId> ready_b;
  ready_b.push(0U);
  icts::fast_sta::PropagateReadyQueue(pinned_b, ready_b, false);
  const auto& sink_b = pinned_b.nodes.at(6U);
  ASSERT_TRUE(sink_b.side().late_timing.at(1U).valid);
  EXPECT_EQ(sink_b.side().late_timing.at(0U).launch_clock_transition, icts::FastStaTransition::kRise);
  EXPECT_GT(unpinned_arrival_ns, sink_b.side().late_timing.at(1U).arrival_ns);
}

TEST(FastSTATest, OwnedReconvergentCombinationalInputIsNotReportedAsClockSink)
{
  const auto test_dir = std::filesystem::path(__FILE__).parent_path();
  const auto lib_path = (test_dir.parent_path().parent_path() / "io/ClockSourceNormalization.lib").string();
  const std::vector<std::string> libraries{lib_path};
  dmInst->get_config().set_lib_paths(libraries);
  ASSERT_TRUE(dmInst->readLib(libraries));

  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  for (const auto* name : {"CTS_REPEATER", "MUX2_X1", "DFF_X1"}) {
    auto* master = layout.get_cell_master_list()->set_cell_master(name);
    master->set_width(1000U);
    master->set_height(1000U);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);

  icts::Inst buf("u_buf", "CTS_REPEATER", icts::InstType::kBuffer, {1000, 0});
  icts::Inst mux("u_mux", "MUX2_X1", icts::InstType::kMux, {2000, 0});
  icts::Inst reg("u_reg", "DFF_X1", icts::InstType::kFlipFlop, {3000, 0});

  icts::Net net_clk("clk");
  icts::Net net_buf("n_buf");
  icts::Net net_mux("n_mux");

  icts::Pin pin_clk("clk", icts::PinType::kIn, {0, 0}, nullptr, &net_clk, true);
  icts::Pin pin_buf_a("A", icts::PinType::kIn, {1000, 0}, &buf, &net_clk);
  icts::Pin pin_buf_y("Y", icts::PinType::kOut, {1000, 0}, &buf, &net_buf);
  icts::Pin pin_mux_a1("A1", icts::PinType::kIn, {2000, 0}, &mux, &net_buf);
  icts::Pin pin_mux_a2("A2", icts::PinType::kIn, {2000, 0}, &mux, &net_clk);
  icts::Pin pin_mux_z("Z", icts::PinType::kOut, {2000, 0}, &mux, &net_mux);
  icts::Pin pin_reg_ck("CLK", icts::PinType::kClock, {3000, 0}, &reg, &net_mux);

  buf.set_pins({&pin_buf_a, &pin_buf_y});
  mux.set_pins({&pin_mux_a1, &pin_mux_a2, &pin_mux_z});
  reg.set_pins({&pin_reg_ck});

  net_clk.set_driver(&pin_clk);
  net_clk.set_loads({&pin_buf_a, &pin_mux_a2});
  net_buf.set_driver(&pin_buf_y);
  net_buf.set_loads({&pin_mux_a1});
  net_mux.set_driver(&pin_mux_z);
  net_mux.set_loads({&pin_reg_ck});

  icts::Clock clock("clk", "clk");
  clock.set_clock_source(&pin_clk);
  clock.set_clock_source_net(&net_clk);
  clock.set_clock_period_ns(10.0);
  clock.add_net(&net_clk);
  clock.add_net(&net_buf);
  clock.add_net(&net_mux);
  // Mirror BFS trace visiting mux via A2 first so the reconvergent branch u_buf/A enters clock.get_loads().
  clock.set_loads({&pin_buf_a, &pin_reg_ck});
  ASSERT_TRUE(clock.addPropagationArc({.inst = &mux, .input_pin = &pin_mux_a2, .output_pin = &pin_mux_z, .kind = icts::ClockPropagationKind::kClockMux}).ok());

  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes = {
      {.pin_name = "clk", .input = true, .top_level = true},
      {.pin_name = "u_buf/A",
       .inst_name = "u_buf",
       .cell_master = "CTS_REPEATER",
       .x_dbu = 1000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A",
       .input_cap_profile_available = true},
      {.pin_name = "u_buf/Y", .inst_name = "u_buf", .cell_master = "CTS_REPEATER", .x_dbu = 1000, .output = true, .port_name = "Y", .logic_function = "A"},
      {.pin_name = "u_mux/A1",
       .inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .x_dbu = 2000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A1",
       .input_cap_profile_available = true},
      {.pin_name = "u_mux/A2",
       .inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .x_dbu = 2000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A2",
       .input_cap_profile_available = true},
      {.pin_name = "u_mux/Z",
       .inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .x_dbu = 2000,
       .output = true,
       .port_name = "Z",
       .logic_function = "(A1 & !S) | (A2 & S)"},
      {.pin_name = "u_reg/CLK",
       .inst_name = "u_reg",
       .cell_master = "DFF_X1",
       .x_dbu = 3000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 1.0,
       .input = true,
       .port_name = "CLK",
       .clock_pin = true,
       .input_cap_profile_available = true},
  };
  graph.nets = {
      {.net_name = "clk",
       .driver_pin = "clk",
       .load_pins = {"u_buf/A", "u_mux/A2"},
       .rc_segments = {{.begin_x_dbu = 0, .end_x_dbu = 1000, .resistance_ohm = 10.0, .capacitance_pf = 0.01},
                       {.begin_x_dbu = 0, .end_x_dbu = 2000, .resistance_ohm = 20.0, .capacitance_pf = 0.02}}},
      {.net_name = "n_buf",
       .driver_pin = "u_buf/Y",
       .load_pins = {"u_mux/A1"},
       .rc_segments = {{.begin_x_dbu = 1000, .end_x_dbu = 2000, .resistance_ohm = 10.0, .capacitance_pf = 0.01}}},
      {.net_name = "n_mux",
       .driver_pin = "u_mux/Z",
       .load_pins = {"u_reg/CLK"},
       .rc_segments = {{.begin_x_dbu = 2000, .end_x_dbu = 3000, .resistance_ohm = 10.0, .capacitance_pf = 0.01}}},
  };
  graph.arcs = {
      {.inst_name = "u_buf",
       .cell_master = "CTS_REPEATER",
       .input_port = "A",
       .output_port = "Y",
       .input_pin = "u_buf/A",
       .output_pin = "u_buf/Y",
       .positive_unate = true},
      {.inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .input_port = "A1",
       .output_port = "Z",
       .input_pin = "u_mux/A1",
       .output_pin = "u_mux/Z",
       .positive_unate = true},
      {.inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .input_port = "A2",
       .output_port = "Z",
       .input_pin = "u_mux/A2",
       .output_pin = "u_mux/Z",
       .positive_unate = true},
  };

  icts::SdcClockData constraints;
  icts::SdcClockDecl clk_decl;
  clk_decl.kind = icts::SdcClockDecl::Kind::kPrimary;
  clk_decl.clock_name = "clk";
  clk_decl.period_ns = 10.0;
  clk_decl.period_resolved = true;
  clk_decl.waveform_ns = {0.0, 5.0};
  clk_decl.waveform_resolved = true;
  clk_decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}};
  constraints.clocks = {std::move(clk_decl)};
  constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};

  icts::FastSTA fast_sta;
  fast_sta.bindEnvironment({.wrapper = &wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = 0.03});
  const auto built = fast_sta.buildContext({.clock = &clock, .timing_graph = &graph, .constraints = &constraints, .require_power = false});
  if (!built.context_id.has_value()) {
    FAIL() << built.failure_reason;
    return;
  }
  const auto context_id = *built.context_id;

  const auto clock_graph = fast_sta.collectClockGraph(context_id);
  if (!clock_graph.has_value()) {
    FAIL() << "collectClockGraph returned nullopt";
    return;
  }
  bool saw_buf_a = false;
  bool saw_reg_ck = false;
  for (const auto& node : clock_graph->nodes) {
    if (node.name == "u_buf/A") {
      saw_buf_a = true;
      EXPECT_FALSE(node.sink);
    } else if (node.name == "u_reg/CLK") {
      saw_reg_ck = true;
      EXPECT_TRUE(node.sink);
    }
  }
  EXPECT_TRUE(saw_buf_a);
  EXPECT_TRUE(saw_reg_ck);
}

TEST(FastSTATest, ClockProposalContextProjectsResidentReconvergentBridgeAndExcludesIntermediateSink)
{
  const auto test_dir = std::filesystem::path(__FILE__).parent_path();
  const auto lib_path = (test_dir.parent_path().parent_path() / "io/ClockSourceNormalization.lib").string();
  const std::vector<std::string> libraries{lib_path};
  dmInst->get_config().set_lib_paths(libraries);
  ASSERT_TRUE(dmInst->readLib(libraries));

  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  for (const auto* name : {"CTS_REPEATER", "MUX2_X1", "DFF_X1"}) {
    auto* master = layout.get_cell_master_list()->set_cell_master(name);
    master->set_width(1000U);
    master->set_height(1000U);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);

  icts::Design design;
  auto* buf = design.makeInst("u_buf");
  buf->set_cell_master("CTS_REPEATER");
  buf->set_type(icts::InstType::kBuffer);
  buf->set_location({1000, 0});
  auto* mux = design.makeInst("u_mux");
  mux->set_cell_master("MUX2_X1");
  mux->set_type(icts::InstType::kMux);
  mux->set_location({2000, 0});
  auto* reg = design.makeInst("u_reg");
  reg->set_cell_master("DFF_X1");
  reg->set_type(icts::InstType::kFlipFlop);
  reg->set_location({3000, 0});

  auto* net_clk = design.makeNet("clk");
  auto* net_mux = design.makeNet("n_mux");

  auto* pin_clk = design.makePin("clk");
  pin_clk->set_type(icts::PinType::kIn);
  pin_clk->set_location({0, 0});
  pin_clk->set_net(net_clk);
  pin_clk->set_io(true);

  auto* pin_buf_a = design.makePin("u_buf/A");
  pin_buf_a->set_name("A");
  pin_buf_a->set_type(icts::PinType::kIn);
  pin_buf_a->set_location({1000, 0});
  pin_buf_a->set_inst(buf);
  pin_buf_a->set_net(net_clk);

  auto* pin_mux_a2 = design.makePin("u_mux/A2");
  pin_mux_a2->set_name("A2");
  pin_mux_a2->set_type(icts::PinType::kIn);
  pin_mux_a2->set_location({2000, 0});
  pin_mux_a2->set_inst(mux);
  pin_mux_a2->set_net(net_clk);

  auto* pin_mux_z = design.makePin("u_mux/Z");
  pin_mux_z->set_name("Z");
  pin_mux_z->set_type(icts::PinType::kOut);
  pin_mux_z->set_location({2000, 0});
  pin_mux_z->set_inst(mux);
  pin_mux_z->set_net(net_mux);

  auto* pin_reg_ck = design.makePin("u_reg/CLK");
  pin_reg_ck->set_name("CLK");
  pin_reg_ck->set_type(icts::PinType::kClock);
  pin_reg_ck->set_location({3000, 0});
  pin_reg_ck->set_inst(reg);
  pin_reg_ck->set_net(net_mux);

  buf->set_pins({pin_buf_a});
  mux->set_pins({pin_mux_a2, pin_mux_z});
  reg->set_pins({pin_reg_ck});

  net_clk->set_driver(pin_clk);
  net_clk->set_loads({pin_buf_a, pin_mux_a2});
  net_mux->set_driver(pin_mux_z);
  net_mux->set_loads({pin_reg_ck});

  // Deliberately omit resident u_buf/Y -> net n_buf -> u_mux/A1 from Clock so
  // the clock-only overlay matches croc's i_tck_inv -> i_dft_tck_mux bridge.
  auto* clock = design.makeClock("clk", "clk");
  clock->set_clock_source(pin_clk);
  clock->set_clock_source_net(net_clk);
  clock->set_clock_period_ns(10.0);
  clock->add_net(net_clk);
  clock->add_net(net_mux);
  clock->set_loads({pin_buf_a, pin_reg_ck});
  ASSERT_TRUE(clock->addPropagationArc({.inst = mux, .input_pin = pin_mux_a2, .output_pin = pin_mux_z, .kind = icts::ClockPropagationKind::kClockMux}).ok());

  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes = {
      {.pin_name = "clk", .input = true, .top_level = true},
      {.pin_name = "u_buf/A",
       .inst_name = "u_buf",
       .cell_master = "CTS_REPEATER",
       .x_dbu = 1000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A",
       .input_cap_profile_available = true},
      {.pin_name = "u_buf/Y", .inst_name = "u_buf", .cell_master = "CTS_REPEATER", .x_dbu = 1000, .output = true, .port_name = "Y", .logic_function = "A"},
      {.pin_name = "u_mux/A1",
       .inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .x_dbu = 2000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A1",
       .input_cap_profile_available = true},
      {.pin_name = "u_mux/A2",
       .inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .x_dbu = 2000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A2",
       .input_cap_profile_available = true},
      {.pin_name = "u_mux/Z",
       .inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .x_dbu = 2000,
       .output = true,
       .port_name = "Z",
       .logic_function = "(A1 & !S) | (A2 & S)"},
      {.pin_name = "u_reg/CLK",
       .inst_name = "u_reg",
       .cell_master = "DFF_X1",
       .x_dbu = 3000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 1.0,
       .input = true,
       .port_name = "CLK",
       .clock_pin = true,
       .input_cap_profile_available = true},
  };
  graph.nets = {
      {.net_name = "clk",
       .driver_pin = "clk",
       .load_pins = {"u_buf/A", "u_mux/A2"},
       .rc_segments = {{.begin_x_dbu = 0, .end_x_dbu = 1000, .resistance_ohm = 10.0, .capacitance_pf = 0.01},
                       {.begin_x_dbu = 0, .end_x_dbu = 2000, .resistance_ohm = 20.0, .capacitance_pf = 0.02}}},
      {.net_name = "n_buf",
       .driver_pin = "u_buf/Y",
       .load_pins = {"u_mux/A1"},
       .rc_segments = {{.begin_x_dbu = 1000, .end_x_dbu = 2000, .resistance_ohm = 10.0, .capacitance_pf = 0.01}}},
      {.net_name = "n_mux",
       .driver_pin = "u_mux/Z",
       .load_pins = {"u_reg/CLK"},
       .rc_segments = {{.begin_x_dbu = 2000, .end_x_dbu = 3000, .resistance_ohm = 10.0, .capacitance_pf = 0.01}}},
  };
  graph.arcs = {
      {.inst_name = "u_buf",
       .cell_master = "CTS_REPEATER",
       .input_port = "A",
       .output_port = "Y",
       .input_pin = "u_buf/A",
       .output_pin = "u_buf/Y",
       .positive_unate = true},
      {.inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .input_port = "A1",
       .output_port = "Z",
       .input_pin = "u_mux/A1",
       .output_pin = "u_mux/Z",
       .positive_unate = true},
      {.inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .input_port = "A2",
       .output_port = "Z",
       .input_pin = "u_mux/A2",
       .output_pin = "u_mux/Z",
       .positive_unate = true},
  };

  icts::SdcClockData constraints;
  icts::SdcClockDecl clk_decl;
  clk_decl.kind = icts::SdcClockDecl::Kind::kPrimary;
  clk_decl.clock_name = "clk";
  clk_decl.period_ns = 10.0;
  clk_decl.period_resolved = true;
  clk_decl.waveform_ns = {0.0, 5.0};
  clk_decl.waveform_resolved = true;
  clk_decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}};
  constraints.clocks = {std::move(clk_decl)};
  constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};

  for (std::size_t i = 1U; i <= 6U; ++i) {
    const auto name = "independent_" + std::to_string(i);
    const auto receiver = "u_" + name;
    const auto terminal = receiver + "/CLK";
    auto* inst = design.makeInst(receiver);
    inst->set_cell_master("DFF_X1");
    inst->set_type(icts::InstType::kFlipFlop);
    inst->set_location({1000, 0});
    auto* net = design.makeNet(name);
    auto* port = design.makePin(name);
    port->set_io(true);
    port->set_type(icts::PinType::kIn);
    port->set_location({0, 0});
    port->set_net(net);
    auto* sink = design.makePin(terminal);
    sink->set_name("CLK");
    sink->set_type(icts::PinType::kClock);
    sink->set_inst(inst);
    sink->set_location({1000, 0});
    sink->set_net(net);
    inst->set_pins({sink});
    net->set_driver(port);
    net->set_loads({sink});
    auto* independent = design.makeClock(name, name);
    independent->set_clock_source(port);
    independent->set_clock_source_net(net);
    independent->set_clock_period_ns(10.0);
    independent->add_net(net);
    independent->set_loads({sink});
    auto decl = constraints.clocks.front();
    decl.clock_name = name;
    decl.targets.front().name = name;
    constraints.clocks.push_back(std::move(decl));
    constraints.propagated_clocks.push_back({.kind = icts::SdcObjectKind::kClock, .name = name});
    auto sink_node = graph.nodes.back();
    sink_node.pin_name = terminal;
    sink_node.inst_name = receiver;
    sink_node.x_dbu = 1000;
    graph.nodes.push_back({.pin_name = name, .input = true, .top_level = true});
    graph.nodes.push_back(std::move(sink_node));
    graph.nets.push_back(
        {.net_name = name, .driver_pin = name, .load_pins = {terminal}, .rc_segments = {{.end_x_dbu = 1000, .resistance_ohm = 10.0, .capacitance_pf = 0.01}}});
  }
  icts::FastSTA fast_sta;
  fast_sta.bindEnvironment({.wrapper = &wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = 0.03});
  const auto complete = fast_sta.buildContext(
      {.clock = clock, .timing_graph = &graph, .constraints = &constraints, .require_power = false, .committed_design = &design, .propagate_all_clocks = true});
  if (!complete.context_id.has_value()) {
    FAIL() << complete.failure_reason;
    return;
  }
  const auto complete_graph = fast_sta.collectClockGraph(*complete.context_id);
  if (!complete_graph.has_value()) {
    FAIL() << "collectClockGraph returned nullopt for complete context";
    return;
  }
  const auto complete_sink = std::ranges::find_if(complete_graph->nodes, [](const auto& node) -> bool { return node.sink; });
  ASSERT_NE(complete_sink, complete_graph->nodes.end());
  EXPECT_EQ(complete_sink->name, "u_reg/CLK");
  if (!complete_sink->arrival_ns.has_value()) {
    FAIL() << "Expected complete_sink arrival_ns to have a value";
    return;
  }

  const auto proposal = fast_sta.buildClockProposalContext(*complete.context_id, {.clock = clock,
                                                                                  .timing_graph = nullptr,
                                                                                  .constraints = &constraints,
                                                                                  .require_power = false,
                                                                                  .committed_design = &design,
                                                                                  .propagate_all_clocks = true});
  if (!proposal.context_id.has_value()) {
    FAIL() << proposal.failure_reason;
    return;
  }
  const auto proposal_id = *proposal.context_id;
  const auto clock_graph = fast_sta.collectClockGraph(proposal_id);
  if (!clock_graph.has_value()) {
    FAIL() << "collectClockGraph returned nullopt";
    return;
  }
  bool saw_buf_a = false;
  bool saw_reg_ck = false;
  std::optional<double> proposal_sink_arrival;
  for (const auto& node : clock_graph->nodes) {
    if (node.name == "u_buf/A") {
      saw_buf_a = true;
      EXPECT_FALSE(node.sink);
    } else if (node.name == "u_reg/CLK") {
      saw_reg_ck = true;
      EXPECT_TRUE(node.sink);
      proposal_sink_arrival = node.arrival_ns;
    }
  }
  EXPECT_TRUE(saw_buf_a);
  EXPECT_TRUE(saw_reg_ck);
  if (!proposal_sink_arrival.has_value()) {
    FAIL() << "Expected proposal_sink_arrival to have a value";
    return;
  }
  EXPECT_NEAR(*proposal_sink_arrival, *complete_sink->arrival_ns, 1e-6);

  const icts::FastStaEnvironment environment{.wrapper = &wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = 0.03};
  std::vector<icts::FastStaContextId> sources{*complete.context_id};
  icts::ClockLayout clock_layout;
  clock_layout.set_design_dbu_per_um(1000);
  const auto clocks = design.get_clocks();
  clock_layout.ensureClock("clk", "clk", 0U);
  for (std::size_t index = 1U; index < clocks.size(); ++index) {
    const auto* owner = clocks[index];
    const icts::FastStaBuildInput input{
        .clock = owner, .timing_graph = &graph, .constraints = &constraints, .require_power = false, .committed_design = &design, .propagate_all_clocks = true};
    auto authority = icts::FastStaBuilder::buildContext(environment, input);
    ASSERT_TRUE(authority.context) << authority.failure_reason;
    ASSERT_TRUE(icts::FastStaTiming::update(*authority.context));
    EXPECT_FALSE(authority.context->has_reconvergent_clock_cells);
    EXPECT_FALSE(authority.context->has_resident_owned_clock_nodes);
    EXPECT_EQ(authority.context->clock_overlay_membership, nullptr);
    auto individual = fast_sta.buildContext(input);
    ASSERT_TRUE(individual.context_id) << individual.failure_reason;
    sources.push_back(*individual.context_id);
    clock_layout.ensureClock(owner->get_clock_name(), owner->get_clock_net_name(), index);
  }
  const auto batch = fast_sta.buildClockProposalBatch(sources, design, clock_layout, constraints);
  ASSERT_TRUE(batch.shared_context_id) << batch.failure_reason;
  ASSERT_TRUE(fast_sta.selectClockScope(*batch.shared_context_id, 0U));
  const auto shared = fast_sta.collectClockGraph(*batch.shared_context_id);
  ASSERT_TRUE(shared);
  ASSERT_EQ(shared->nodes.size(), clock_graph->nodes.size());
  ASSERT_EQ(shared->edges.size(), clock_graph->edges.size());
  for (const auto& edge : clock_graph->edges) {
    EXPECT_TRUE(std::ranges::any_of(shared->edges, [&](const auto& candidate) -> bool {
      return candidate.cell_arc == edge.cell_arc && candidate.negative_unate == edge.negative_unate
             && shared->nodes.at(candidate.from_node_id).name == clock_graph->nodes.at(edge.from_node_id).name
             && shared->nodes.at(candidate.to_node_id).name == clock_graph->nodes.at(edge.to_node_id).name;
    }));
  }
  for (std::size_t index = 1U; index < clocks.size(); ++index) {
    ASSERT_TRUE(fast_sta.selectClockScope(*batch.shared_context_id, index));
    const auto independent = fast_sta.collectClockGraph(*batch.shared_context_id);
    ASSERT_TRUE(independent);
    EXPECT_EQ(independent->nodes.size(), 2U);
    ASSERT_EQ(independent->edges.size(), 1U);
    EXPECT_EQ(independent->edges.front().net_name, clocks[index]->get_clock_net_name());
  }
}

TEST(FastSTATest, CompleteAndSharedClockGraphsUseCaseResolvedCellPolarity)
{
  const auto liberty = (std::filesystem::path(__FILE__).parent_path() / "FastSTAReceiver.lib").string();
  dmInst->get_config().set_lib_paths({liberty});
  ASSERT_TRUE(dmInst->readLib({liberty}));
  icts::Wrapper wrapper;
  icts::Design design;
  auto* cell = design.makeInst("u_pol");
  cell->set_cell_master("CLOCK_POLARITY");
  cell->set_type(icts::InstType::kMux);
  auto* ff = design.makeInst("u_ff");
  ff->set_cell_master("CLOCK_RECEIVER");
  ff->set_type(icts::InstType::kFlipFlop);
  auto* root = design.makeNet("clock");
  auto* branch = design.makeNet("branch");
  const auto pin = [&](const std::string& name, const std::string& port, icts::PinType type, icts::Inst* inst, icts::Net* net, int x) -> icts::Pin* {
    auto* result = design.makePin(name);
    result->set_name(port);
    result->set_type(type);
    result->set_inst(inst);
    result->set_net(net);
    result->set_io(inst == nullptr);
    result->set_location({x, 0});
    return result;
  };
  auto* source = pin("clock", "clock", icts::PinType::kIn, nullptr, root, 0);
  auto* input = pin("u_pol/A", "A", icts::PinType::kIn, cell, root, 1000);
  auto* output = pin("u_pol/Y", "Y", icts::PinType::kOut, cell, branch, 1000);
  auto* sink = pin("u_ff/A", "A", icts::PinType::kClock, ff, branch, 2000);
  cell->set_pins({input, output});
  ff->set_pins({sink});
  root->set_driver(source);
  root->set_loads({input});
  branch->set_driver(output);
  branch->set_loads({sink});
  auto* clock = design.makeClock("C", "clock");
  clock->set_clock_source(source);
  clock->set_clock_source_net(root);
  clock->set_clock_period_ns(10.0);
  clock->add_net(root);
  clock->add_net(branch);
  clock->set_loads({sink});
  ASSERT_TRUE(clock->addPropagationArc({.inst = cell, .input_pin = input, .output_pin = output, .kind = icts::ClockPropagationKind::kClockMux}).ok());
  icts::ClockLayout layout;
  layout.set_design_dbu_per_um(1000);
  layout.ensureClock("C", "clock", 0U);
  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes
      = {{.pin_name = "clock", .input = true, .top_level = true},
         {.pin_name = "u_pol/A", .inst_name = "u_pol", .cell_master = "CLOCK_POLARITY", .x_dbu = 1000, .input_cap_pf = 0.01, .input = true, .port_name = "A"},
         {.pin_name = "u_pol/S", .inst_name = "u_pol", .cell_master = "CLOCK_POLARITY", .x_dbu = 1000, .input_cap_pf = 0.01, .input = true, .port_name = "S"},
         {.pin_name = "u_pol/Y",
          .inst_name = "u_pol",
          .cell_master = "CLOCK_POLARITY",
          .x_dbu = 1000,
          .output = true,
          .port_name = "Y",
          .logic_function = "(!S * A) + (S * !A)"},
         {.pin_name = "u_ff/A",
          .inst_name = "u_ff",
          .cell_master = "CLOCK_RECEIVER",
          .x_dbu = 2000,
          .input_cap_pf = 0.01,
          .input = true,
          .port_name = "A",
          .clock_pin = true}};
  graph.nets = {{.net_name = "clock",
                 .driver_pin = "clock",
                 .load_pins = {"u_pol/A"},
                 .rc_segments = {{.end_x_dbu = 1000, .resistance_ohm = 10.0, .capacitance_pf = 0.01}}},
                {.net_name = "branch",
                 .driver_pin = "u_pol/Y",
                 .load_pins = {"u_ff/A"},
                 .rc_segments = {{.begin_x_dbu = 1000, .end_x_dbu = 2000, .resistance_ohm = 10.0, .capacitance_pf = 0.01}}}};
  graph.arcs = {{.inst_name = "u_pol",
                 .cell_master = "CLOCK_POLARITY",
                 .input_port = "A",
                 .output_port = "Y",
                 .input_pin = "u_pol/A",
                 .output_pin = "u_pol/Y",
                 .positive_unate = true,
                 .negative_unate = true}};

  for (const bool inverted : {false, true}) {
    icts::SdcClockData constraints;
    auto& declaration = constraints.clocks.emplace_back();
    declaration.clock_name = "C";
    declaration.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clock"}};
    declaration.period_ns = 10.0;
    declaration.period_resolved = true;
    declaration.waveform_ns = {0.0, 5.0};
    declaration.waveform_resolved = true;
    constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "C"}};
    constraints.case_analyses
        = {{.value = inverted ? icts::SdcCaseValue::kOne : icts::SdcCaseValue::kZero, .objects = {{.kind = icts::SdcObjectKind::kPin, .name = "u_pol/S"}}}};
    constraints.main_slew_range = {0.60, 0.60};
    constraints.electrical_limits = {{.rule = icts::SdcElectricalRule::kTransition,
                                      .scope = icts::SdcElectricalScope::kLibPin,
                                      .object_name = "FastSTAReceiver/CLOCK_POLARITY/Y",
                                      .value = 0.06}};
    icts::FastSTA sta;
    sta.bindEnvironment({.wrapper = &wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = 0.03});
    const auto complete = sta.buildContext({.clock = clock,
                                            .timing_graph = &graph,
                                            .constraints = &constraints,
                                            .require_power = false,
                                            .committed_design = &design,
                                            .committed_layout = &layout,
                                            .propagate_all_clocks = true});
    ASSERT_TRUE(complete.context_id) << complete.failure_reason;
    const std::array sources{*complete.context_id};
    const auto batch = sta.buildClockProposalBatch(sources, design, layout, constraints);
    ASSERT_TRUE(batch.shared_context_id) << batch.failure_reason;
    ASSERT_TRUE(sta.selectClockScope(*batch.shared_context_id, 0U));
    for (const auto id : {*complete.context_id, *batch.shared_context_id}) {
      const auto view = sta.collectClockGraph(id);
      ASSERT_TRUE(view);
      const auto arc = std::ranges::find(view->edges, "CLOCK_POLARITY", &icts::FastStaClockGraphEdge::cell_master);
      ASSERT_NE(arc, view->edges.end());
      EXPECT_TRUE(arc->cell_arc);
      EXPECT_EQ(arc->negative_unate, inverted);
      const auto electrical = sta.queryClockElectricalScope(id);
      ASSERT_TRUE(electrical);
      bool found_limit = false;
      for (const auto node : electrical->node_ids) {
        const auto status = sta.querySlewStatus(id, node);
        ASSERT_TRUE(status);
        if (status->node_name == "u_pol/Y") {
          found_limit = true;
          EXPECT_DOUBLE_EQ(status->max_slew_ns, 0.03);
        }
      }
      EXPECT_TRUE(found_limit);
    }
  }
}

TEST(FastSTATest, ThreeStateInoutPadSkipsCasePropagationWhenDisabledOrUnknown)
{
  const auto build_pad_context = [&](std::optional<bool> oe_case_value) -> icts::FastStaContext {
    icts::FastStaContext context;
    context.clock_name = "clk";
    context.clock_net_name = "clk";
    context.clock_period_ns = 10.0;
    context.root_input_slew_ns = 0.05;

    auto pad_cell = MakeCell("PAD_CELL", 0.01, 2.0, 1e-7);
    pad_cell.input_port = "PAD";
    pad_cell.output_port = "C";
    icts::FastStaLibertyArc arc_pad_c = pad_cell.timing_arc;
    arc_pad_c.from_port = "PAD";
    arc_pad_c.to_port = "C";
    arc_pad_c.positive_unate = true;
    icts::FastStaLibertyArc arc_i_pad = pad_cell.timing_arc;
    arc_i_pad.from_port = "I";
    arc_i_pad.to_port = "PAD";
    arc_i_pad.positive_unate = true;
    pad_cell.timing_arcs = {arc_pad_c, arc_i_pad};
    context.liberty_cell_by_master["PAD_CELL"] = std::move(pad_cell);

    auto ff_cell = MakeCell("DFF_X1", 0.01, 1.0, 1e-7);
    ff_cell.input_port = "CK";
    ff_cell.output_port = "Q";
    context.liberty_cell_by_master["DFF_X1"] = std::move(ff_cell);

    auto make_logic_node = [&](icts::FastStaNodeKind kind, const std::string& name, const std::string& inst, const std::string& port, const std::string& master,
                               icts::FastStaNetId incoming, std::vector<icts::FastStaNetId> outgoing) -> icts::FastStaNode {
      auto node = MakeNode(kind, name, inst, port, master, {}, 0.01, incoming, std::move(outgoing));
      node.domain = icts::FastStaNodeDomain::kLogic;
      node.setPortName(port);
      return node;
    };

    auto clk_src = MakeNode(icts::FastStaNodeKind::kSource, "clk", "", "clk", "", {}, 0.0, icts::kInvalidFastStaNetId, {0U});
    auto clk_ff = MakeNode(icts::FastStaNodeKind::kSink, "u_ff/CK", "u_ff", "CK", "DFF_X1", {}, 0.01, 0U, {});
    clk_ff.setPortName("CK");
    clk_ff.clock_pin = true;

    auto pad_port = make_logic_node(icts::FastStaNodeKind::kSink, "pad_io", "", "pad_io", "", icts::kInvalidFastStaNetId, {1U});
    pad_port.top_level = true;
    pad_port.input = true;

    auto pad_i = make_logic_node(icts::FastStaNodeKind::kSink, "u_pad/I", "u_pad", "I", "PAD_CELL", icts::kInvalidFastStaNetId, {});
    pad_i.input = true;
    auto pad_oe = make_logic_node(icts::FastStaNodeKind::kSink, "u_pad/OE", "u_pad", "OE", "PAD_CELL", icts::kInvalidFastStaNetId, {});
    pad_oe.input = true;
    auto pad_ie = make_logic_node(icts::FastStaNodeKind::kSink, "u_pad/IE", "u_pad", "IE", "PAD_CELL", icts::kInvalidFastStaNetId, {});
    pad_ie.input = true;
    auto pad_pin = make_logic_node(icts::FastStaNodeKind::kSink, "u_pad/PAD", "u_pad", "PAD", "PAD_CELL", 1U, {});
    pad_pin.input = true;
    pad_pin.output = true;
    pad_pin.inout = true;
    pad_pin.setLogicFunction("I");
    pad_pin.setThreeStateFunction("(!OE)");

    auto pad_c = make_logic_node(icts::FastStaNodeKind::kSink, "u_pad/C", "u_pad", "C", "PAD_CELL", icts::kInvalidFastStaNetId, {2U});
    pad_c.output = true;
    pad_c.setLogicFunction("(PAD&IE)");

    auto ff_d = make_logic_node(icts::FastStaNodeKind::kSink, "u_ff/D", "u_ff", "D", "DFF_X1", 2U, {});
    ff_d.input = true;

    context.nodes = {clk_src, clk_ff, pad_port, pad_i, pad_oe, pad_ie, pad_pin, pad_c, ff_d};
    for (icts::FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
      context.node_id_by_name.emplace(context.nodes.at(id).name(), id);
    }
    context.source_node_id = 0U;
    context.clock_source_node_ids = {0U};

    auto make_net_simple
        = [](std::string name, icts::FastStaNodeId driver, std::vector<icts::FastStaNodeId> loads, icts::FastStaNetDomain domain) -> icts::FastStaNet {
      std::vector<icts::FastStaRcNode> rc_nodes{MakeRcNode(name + "@0", 0.0, 0.0, 0.0, 0.0, driver)};
      std::vector<icts::FastStaRcEdge> rc_edges;
      std::vector<icts::FastStaRcNodeId> load_rc_ids;
      for (std::size_t idx = 0U; idx < loads.size(); ++idx) {
        const auto rc_id = static_cast<icts::FastStaRcNodeId>(idx + 1U);
        rc_nodes.push_back(MakeRcNode(name + "@" + std::to_string(rc_id), 0.01, 0.01, 0.02, 0.01, loads.at(idx)));
        rc_edges.push_back(icts::FastStaRcEdge{.from = 0U, .to = rc_id, .resistance_ohm = 10.0});
        load_rc_ids.push_back(rc_id);
      }
      auto net = MakeNet(std::move(name), driver, std::move(loads), 3.0, MakeParasitic(std::move(rc_nodes), std::move(rc_edges), 0U));
      net.editLoadRcNodes() = std::move(load_rc_ids);
      net.domain = domain;
      return net;
    };
    context.nets = {
        make_net_simple("clk", 0U, {1U}, icts::FastStaNetDomain::kClock),
        make_net_simple("pad_io", 2U, {6U}, icts::FastStaNetDomain::kLogic),
        make_net_simple("n_pad_c", 7U, {8U}, icts::FastStaNetDomain::kLogic),
    };
    for (icts::FastStaNetId id = 0U; id < context.nets.size(); ++id) {
      context.net_id_by_name.emplace(context.nets.at(id).name(), id);
    }
    context.editLogicGraph().arcs = {
        {.from_node_id = 3U,
         .to_node_id = 6U,
         .cell_master = context.intern("PAD_CELL"),
         .from_port = context.intern("I"),
         .to_port = context.intern("PAD"),
         .positive_unate = true},
        {.from_node_id = 6U,
         .to_node_id = 7U,
         .cell_master = context.intern("PAD_CELL"),
         .from_port = context.intern("PAD"),
         .to_port = context.intern("C"),
         .positive_unate = true},
    };
    icts::SdcClockDecl clk_decl;
    clk_decl.kind = icts::SdcClockDecl::Kind::kPrimary;
    clk_decl.clock_name = "clk";
    clk_decl.period_ns = 10.0;
    clk_decl.period_resolved = true;
    clk_decl.waveform_ns = {0.0, 5.0};
    clk_decl.waveform_resolved = true;
    clk_decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}};
    context.constraints.clocks = {std::move(clk_decl)};
    context.constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};
    context.constraints.case_analyses = {
        {.value = icts::SdcCaseValue::kZero, .objects = {{icts::SdcObjectKind::kPin, "u_pad/I"}}},
        {.value = icts::SdcCaseValue::kOne, .objects = {{icts::SdcObjectKind::kPin, "u_pad/IE"}}},
    };
    if (oe_case_value.has_value()) {
      context.constraints.case_analyses.push_back(
          {.value = *oe_case_value ? icts::SdcCaseValue::kOne : icts::SdcCaseValue::kZero, .objects = {{icts::SdcObjectKind::kPin, "u_pad/OE"}}});
    }
    return context;
  };

  auto disabled_oe = build_pad_context(false);
  ASSERT_FALSE(icts::FastStaConstraints::prepare(disabled_oe).has_value());
  EXPECT_FALSE(disabled_oe.nodes.at(6U).case_value.has_value());
  EXPECT_FALSE(disabled_oe.nodes.at(7U).case_value.has_value());
  ASSERT_TRUE(icts::FastStaTiming::update(disabled_oe)) << disabled_oe.timing_summary.fallback_reason;
  EXPECT_TRUE(disabled_oe.nodeTiming(8U, false).at(0U).valid);
  EXPECT_EQ(disabled_oe.nodeTiming(6U, false).at(0U).launch_node_id, 2U);

  auto unknown_oe = build_pad_context(std::nullopt);
  ASSERT_FALSE(icts::FastStaConstraints::prepare(unknown_oe).has_value());
  EXPECT_FALSE(unknown_oe.nodes.at(6U).case_value.has_value());
  EXPECT_FALSE(unknown_oe.nodes.at(7U).case_value.has_value());

  auto enabled_oe = build_pad_context(true);
  ASSERT_FALSE(icts::FastStaConstraints::prepare(enabled_oe).has_value());
  EXPECT_EQ(enabled_oe.nodes.at(6U).case_value, std::optional<bool>{false});
  EXPECT_EQ(enabled_oe.nodes.at(7U).case_value, std::optional<bool>{false});
}

TEST(FastSTATest, ReconvergentOppositePolarityPreservesAllFourSourceLocalStates)
{
  icts::FastStaLibertyCell inv_cell = MakeReferenceBufferCell();
  inv_cell.cell_master = "INV_X1";
  inv_cell.timing_arc.positive_unate = false;
  inv_cell.timing_arc.negative_unate = true;

  icts::FastStaLibertyCell mux_cell = MakeReferenceBufferCell();
  mux_cell.cell_master = "MUX_X1";
  auto arc_a = mux_cell.timing_arc;
  arc_a.from_port = "A";
  arc_a.to_port = "Y";
  arc_a.positive_unate = true;
  auto arc_b = arc_a;
  arc_b.from_port = "B";
  mux_cell.input_port = "B";
  mux_cell.timing_arc = arc_b;
  mux_cell.timing_arcs = {arc_a, arc_b};

  icts::FastStaContext context;
  context.clock_name = "clk";
  context.clock_net_name = "clk";
  context.clock_period_ns = 10.0;
  context.root_input_slew_ns = 0.1;
  context.liberty_cell_by_master["INV_X1"] = inv_cell;
  context.liberty_cell_by_master["MUX_X1"] = mux_cell;
  context.source_node_id = 0U;
  context.clock_source_node_ids = {0U};
  context.nodes = {
      MakeNode(icts::FastStaNodeKind::kSource, "clk", "", "clk", "", {}, 0.0, icts::kInvalidFastStaNetId, {0U}),
      MakeNode(icts::FastStaNodeKind::kBufferInput, "u_inv/A", "u_inv", "A", "INV_X1", {}, 0.2, 0U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "u_inv/Y", "u_inv", "Y", "INV_X1", {}, 0.0, icts::kInvalidFastStaNetId, {1U}),
      MakeNode(icts::FastStaNodeKind::kSink, "u_mux/A", "u_mux", "A", "MUX_X1", {}, 0.2, 1U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferInput, "u_mux/B", "u_mux", "B", "MUX_X1", {}, 0.2, 0U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "u_mux/Y", "u_mux", "Y", "MUX_X1", {}, 0.0, icts::kInvalidFastStaNetId, {2U}),
      MakeNode(icts::FastStaNodeKind::kSink, "sink/CK", "sink", "CK", "", {}, 0.1, 2U, {}),
      MakeNode(icts::FastStaNodeKind::kSink, "u_mux/S0", "u_mux", "S0", "MUX_X1", {}, 0.0, icts::kInvalidFastStaNetId, {}),
  };
  context.nodes.at(2U).setLogicFunction("!A");
  context.nodes.at(5U).setLogicFunction("(A * !S0) + (B * S0)");
  context.nodes.at(7U).domain = icts::FastStaNodeDomain::kLogic;
  for (icts::FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    context.nodes.at(id).setPortName(context.nodes.at(id).pinName());
    context.node_id_by_name.emplace(context.nodes.at(id).name(), id);
  }
  context.buffer_input_node_id_by_inst = {{"u_inv", 1U}, {"u_mux", 4U}};
  context.buffer_output_node_id_by_inst = {{"u_inv", 2U}, {"u_mux", 5U}};
  context.initial_buffer_inputs = context.buffer_input_node_id_by_inst;
  context.initial_buffer_outputs = context.buffer_output_node_id_by_inst;
  context.editLogicGraph().arcs = {
      {.from_node_id = 1U,
       .to_node_id = 2U,
       .cell_master = context.intern("INV_X1"),
       .from_port = context.intern("A"),
       .to_port = context.intern("Y"),
       .negative_unate = true},
      {.from_node_id = 3U,
       .to_node_id = 5U,
       .cell_master = context.intern("MUX_X1"),
       .from_port = context.intern("A"),
       .to_port = context.intern("Y"),
       .positive_unate = true},
      {.from_node_id = 4U,
       .to_node_id = 5U,
       .cell_master = context.intern("MUX_X1"),
       .from_port = context.intern("B"),
       .to_port = context.intern("Y"),
       .positive_unate = true},
  };
  auto make_net_4s = [](std::string name, icts::FastStaNodeId driver, std::vector<icts::FastStaNodeId> loads, double resistance_ohm) -> icts::FastStaNet {
    std::vector<icts::FastStaRcNode> rc_nodes{MakeRcNode(name + "@0", 0.0, 0.0, 0.0, 0.0, driver)};
    std::vector<icts::FastStaRcEdge> rc_edges;
    std::vector<icts::FastStaRcNodeId> load_rc_ids;
    for (std::size_t idx = 0U; idx < loads.size(); ++idx) {
      const auto rc_id = static_cast<icts::FastStaRcNodeId>(idx + 1U);
      rc_nodes.push_back(MakeRcNode(name + "@" + std::to_string(rc_id), 0.05, 0.2, 0.25, 0.01, loads.at(idx)));
      rc_edges.push_back(icts::FastStaRcEdge{.from = 0U, .to = rc_id, .resistance_ohm = resistance_ohm});
      load_rc_ids.push_back(rc_id);
    }
    auto net = MakeNet(std::move(name), driver, std::move(loads), 3.0, MakeParasitic(std::move(rc_nodes), std::move(rc_edges), 0U));
    net.editLoadRcNodes() = std::move(load_rc_ids);
    return net;
  };
  context.nets = {
      make_net_4s("clk", 0U, {1U, 4U}, 100.0),
      make_net_4s("n_inv", 2U, {3U}, 100.0),
      make_net_4s("n_mux", 5U, {6U}, 100.0),
  };
  for (icts::FastStaNetId id = 0U; id < context.nets.size(); ++id) {
    context.net_id_by_name.emplace(context.nets.at(id).name(), id);
  }
  icts::SdcClockDecl clk_decl;
  clk_decl.kind = icts::SdcClockDecl::Kind::kPrimary;
  clk_decl.clock_name = "clk";
  clk_decl.period_ns = 10.0;
  clk_decl.period_resolved = true;
  clk_decl.waveform_ns = {0.0, 5.0};
  clk_decl.waveform_resolved = true;
  clk_decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}};
  context.constraints.clocks = {std::move(clk_decl)};
  context.constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};

  ASSERT_FALSE(icts::FastStaConstraints::prepare(context).has_value());
  ASSERT_TRUE(icts::FastStaTiming::update(context)) << context.timing_summary.fallback_reason;
  EXPECT_TRUE(icts::fast_sta::HasCompleteSinkTiming(context));

  // Normal monotone / single-polarity stage populates only 2 of 4 slots and still passes sparse completeness.
  const auto& inv_out = context.nodes.at(2U);
  EXPECT_FALSE(inv_out.side().clock_late_timing.at(0U).at(0U).valid);
  EXPECT_TRUE(inv_out.side().clock_late_timing.at(0U).at(1U).valid);
  EXPECT_TRUE(inv_out.side().clock_late_timing.at(1U).at(0U).valid);
  EXPECT_FALSE(inv_out.side().clock_late_timing.at(1U).at(1U).valid);

  // Reconvergent opposite-polarity MUX and its downstream sink preserve all 4 (source, local) states.
  const auto& mux_out = context.nodes.at(5U);
  const auto& sink = context.nodes.at(6U);
  for (std::size_t source_index = 0U; source_index < 2U; ++source_index) {
    for (std::size_t local_index = 0U; local_index < 2U; ++local_index) {
      EXPECT_TRUE(mux_out.side().clock_early_timing.at(source_index).at(local_index).valid);
      EXPECT_TRUE(mux_out.side().clock_late_timing.at(source_index).at(local_index).valid);
      EXPECT_TRUE(sink.side().clock_early_timing.at(source_index).at(local_index).valid);
      EXPECT_TRUE(sink.side().clock_late_timing.at(source_index).at(local_index).valid);
    }
  }
  EXPECT_GT(sink.side().clock_late_timing.at(0U).at(1U).arrival_ns, sink.side().clock_late_timing.at(0U).at(0U).arrival_ns);
}

TEST(FastSTATest, ClockDomainCycleReturnsATimingFailure)
{
  icts::FastStaContext context;
  context.nodes = {
      MakeNode(icts::FastStaNodeKind::kSink, "a", "", "a", "", {}, 0.01, 1U, {0U}),
      MakeNode(icts::FastStaNodeKind::kSink, "b", "", "b", "", {}, 0.01, 0U, {1U}),
  };
  context.nets = {MakeNet("a_net", 0U, {1U}, 1.0), MakeNet("b_net", 1U, {0U}, 1.0)};
  for (auto& node : context.nodes) {
    node.domain = icts::FastStaNodeDomain::kClock;
  }
  EXPECT_FALSE(icts::FastStaTiming::update(context));
  EXPECT_EQ(context.timing_summary.status, icts::FastStaTimingStatus::kInvalidInput);
  EXPECT_EQ(context.timing_summary.fallback_reason, "clock_timing_graph_contains_cycle");
}

TEST(FastSTATest, ClockProposalBatchMatchesIndividualProposalContextsAcrossMultipleClocks)
{
  const auto test_dir = std::filesystem::path(__FILE__).parent_path();
  std::ifstream fixture_lib(test_dir.parent_path().parent_path() / "io/ClockSourceNormalization.lib");
  ASSERT_TRUE(fixture_lib.is_open());
  std::string lib((std::istreambuf_iterator<char>(fixture_lib)), std::istreambuf_iterator<char>());
  const auto library_end = lib.rfind('}');
  ASSERT_NE(library_end, std::string::npos);
  lib.insert(library_end, R"lib(
  cell(CTS_INVERTER) {
    pin(A) { direction : input; capacitance : 0.01; max_transition : 0.5; }
    pin(Y) {
      direction : output;
      function : "!A";
      max_capacitance : 0.3;
      timing() {
        related_pin : "A";
        timing_sense : negative_unate;
        timing_type : combinational;
        cell_rise(delay) { values("0.03125, 0.046875", "0.03125, 0.046875"); }
        cell_fall(delay) { values("0.03125, 0.046875", "0.03125, 0.046875"); }
        rise_transition(delay) { values("0.0625, 0.0625", "0.0625, 0.0625"); }
        fall_transition(delay) { values("0.0625, 0.0625", "0.0625, 0.0625"); }
      }
    }
  }
)lib");
  const auto lib_path = std::filesystem::temp_directory_path()
                        / ("icts_fast_sta_batch_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".lib");
  std::ofstream(lib_path) << lib;
  const std::vector<std::string> libraries{lib_path.string()};
  dmInst->get_config().set_lib_paths(libraries);
  const bool loaded = dmInst->readLib(libraries);
  std::filesystem::remove(lib_path);
  ASSERT_TRUE(loaded);

  idb::IdbLayout idb_layout;
  idb::IdbDesign idb_design(&idb_layout);
  idb_layout.get_units()->set_microns_dbu(1000);
  std::array<idb::IdbLayerRouting*, 2U> layers{};
  for (std::size_t i = 0U; i < layers.size(); ++i) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layout.get_layers()->set_layer(i == 0U ? "M1" : "M2", "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_direction(i == 0U ? idb::IdbLayerDirection::kHorizontal : idb::IdbLayerDirection::kVertical);
    layer->set_width(200);
    layer->set_pitch({idb::IdbLayerOrientType::kBothXY, 500, 500});
    layer->set_offset({idb::IdbLayerOrientType::kBothXY, 0, 0});
    layer->set_resistance(0.1);
    layer->set_capacitance(0.0001);
    layer->set_edge_capacitance(0.00004);
    auto spacing = std::make_unique<idb::IdbLayerSpacing>();
    spacing->set_spacing_type(idb::IdbLayerSpacingType::kSpacingDefault);
    spacing->set_min_spacing(200);
    layer->get_spacing_list()->add_spacing(spacing.release());
    idb_layout.get_layers()->add_routing_layer(layer);
    layers.at(i) = layer;
  }
  auto* via = idb_layout.get_via_list()->add_via("M1_M2_via")->get_instance();
  via->set_resistance(1.0);
  via->get_bottom_layer_shape()->set_layer(layers.at(0U));
  via->get_top_layer_shape()->set_layer(layers.at(1U));
  via->get_bottom_layer_shape()->add_rect(-100, -100, 100, 100);
  via->get_top_layer_shape()->add_rect(-100, -100, 100, 100);
  auto* repeater_master = idb_layout.get_cell_master_list()->set_cell_master("CTS_REPEATER");
  auto* inverter_master = idb_layout.get_cell_master_list()->set_cell_master("CTS_INVERTER");
  for (auto* master : {repeater_master, inverter_master}) {
    ASSERT_NE(master, nullptr);
    master->set_type(idb::CellMasterType::kCore);
    master->set_width(1000U);
    master->set_height(1000U);
    for (const auto& [term_name, dir] : {std::pair{"A", idb::IdbConnectDirection::kInput}, std::pair{"Y", idb::IdbConnectDirection::kOutput}}) {
      auto* term = master->add_term(term_name);
      ASSERT_NE(term, nullptr);
      term->set_direction(dir);
      auto* shape = term->add_port()->add_layer_shape();
      shape->set_layer(layers.at(0U));
      shape->add_rect(0, 0, 1000, 1000);
    }
  }
  auto* ff_master = idb_layout.get_cell_master_list()->set_cell_master("DFF_X1");
  ASSERT_NE(ff_master, nullptr);
  ff_master->set_type(idb::CellMasterType::kCore);
  ff_master->set_width(1000U);
  ff_master->set_height(1000U);
  {
    auto* term = ff_master->add_term("CLK");
    ASSERT_NE(term, nullptr);
    term->set_direction(idb::IdbConnectDirection::kInput);
    auto* shape = term->add_port()->add_layer_shape();
    shape->set_layer(layers.at(0U));
    shape->add_rect(0, 0, 1000, 1000);
  }
  for (const auto& [inst_name, master_ptr, x, y] : {std::tuple{"u_buf0", repeater_master, 1000, 0}, std::tuple{"u_reg0", ff_master, 3000, 0},
                                                    std::tuple{"u_buf1", inverter_master, 1000, 5000}, std::tuple{"u_reg1", ff_master, 4000, 5000}}) {
    auto* idb_inst = idb_design.get_instance_list()->add_instance(inst_name);
    ASSERT_NE(idb_inst, nullptr);
    idb_inst->set_cell_master(master_ptr);
    ASSERT_TRUE(idb_design.placeInstance(inst_name, x, y, idb::IdbOrient::kN_R0, idb::IdbPlacementStatus::kPlaced));
  }
  for (const auto& [io_name, x, y] : {std::tuple{"clk0", 0, 0}, std::tuple{"clk1", 0, 5000}}) {
    auto* io_pin = idb_design.get_io_pin_list()->add_pin_list(io_name);
    ASSERT_NE(io_pin, nullptr);
    io_pin->set_as_io();
    io_pin->set_net_name(io_name);
    io_pin->set_location(x, y);
    io_pin->set_orient();
    io_pin->set_average_coordinate(x, y);
    auto shape = std::make_unique<idb::IdbLayerShape>(idb::IdbLayerShapeType::kRect);
    shape->set_layer(layers.at(0U));
    shape->add_rect(x - 200, y - 200, x + 200, y + 200);
    io_pin->get_port_box_list().push_back(shape.release());
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&idb_layout);
  wrapper.set_idb_design(&idb_design);

  icts::Design design;
  auto* buf0 = design.makeInst("u_buf0");
  buf0->set_cell_master("CTS_REPEATER");
  buf0->set_type(icts::InstType::kBuffer);
  buf0->set_location({1000, 0});
  auto* reg0 = design.makeInst("u_reg0");
  reg0->set_cell_master("DFF_X1");
  reg0->set_type(icts::InstType::kFlipFlop);
  reg0->set_location({3000, 0});

  auto* buf1 = design.makeInst("u_buf1");
  buf1->set_cell_master("CTS_INVERTER");
  buf1->set_type(icts::InstType::kInverter);
  buf1->set_location({1000, 5000});
  auto* reg1 = design.makeInst("u_reg1");
  reg1->set_cell_master("DFF_X1");
  reg1->set_type(icts::InstType::kFlipFlop);
  reg1->set_location({4000, 5000});

  auto make_in_port = [&](const std::string& name, int x, int y, icts::Net* net) -> icts::Pin* {
    auto* pin = design.makePin(name);
    pin->set_type(icts::PinType::kIn);
    pin->set_location({x, y});
    pin->set_net(net);
    pin->set_io(true);
    return pin;
  };
  auto make_inst_pin
      = [&](const std::string& full_name, const std::string& port_name, icts::PinType type, int x, int y, icts::Inst* inst, icts::Net* net) -> icts::Pin* {
    auto* pin = design.makePin(full_name);
    pin->set_name(port_name);
    pin->set_type(type);
    pin->set_location({x, y});
    pin->set_inst(inst);
    pin->set_net(net);
    return pin;
  };

  auto* net_clk0 = design.makeNet("clk0");
  auto* net_sub0 = design.makeNet("clk0_sub");
  auto* net_clk1 = design.makeNet("clk1");
  auto* net_sub1 = design.makeNet("clk1_sub");

  auto* pin_clk0 = make_in_port("clk0", 0, 0, net_clk0);
  auto* pin_buf0_a = make_inst_pin("u_buf0/A", "A", icts::PinType::kIn, 1000, 0, buf0, net_clk0);
  auto* pin_buf0_y = make_inst_pin("u_buf0/Y", "Y", icts::PinType::kOut, 1000, 0, buf0, net_sub0);
  auto* pin_reg0_ck = make_inst_pin("u_reg0/CLK", "CLK", icts::PinType::kClock, 3000, 0, reg0, net_sub0);
  buf0->set_pins({pin_buf0_a, pin_buf0_y});
  reg0->set_pins({pin_reg0_ck});
  net_clk0->set_driver(pin_clk0);
  net_clk0->set_loads({pin_buf0_a});
  net_sub0->set_driver(pin_buf0_y);
  net_sub0->set_loads({pin_reg0_ck});

  auto* pin_clk1 = make_in_port("clk1", 0, 5000, net_clk1);
  auto* pin_buf1_a = make_inst_pin("u_buf1/A", "A", icts::PinType::kIn, 1000, 5000, buf1, net_clk1);
  auto* pin_buf1_y = make_inst_pin("u_buf1/Y", "Y", icts::PinType::kOut, 1000, 5000, buf1, net_sub1);
  auto* pin_reg1_ck = make_inst_pin("u_reg1/CLK", "CLK", icts::PinType::kClock, 4000, 5000, reg1, net_sub1);
  buf1->set_pins({pin_buf1_a, pin_buf1_y});
  reg1->set_pins({pin_reg1_ck});
  net_clk1->set_driver(pin_clk1);
  net_clk1->set_loads({pin_buf1_a});
  net_sub1->set_driver(pin_buf1_y);
  net_sub1->set_loads({pin_reg1_ck});

  auto* clock0 = design.makeClock("clk0", "clk0");
  clock0->set_clock_source(pin_clk0);
  clock0->set_clock_source_net(net_clk0);
  clock0->set_clock_period_ns(10.0);
  clock0->add_net(net_clk0);
  clock0->add_net(net_sub0);
  clock0->set_loads({pin_reg0_ck});
  ASSERT_TRUE(clock0->addPropagationArc({.inst = buf0, .input_pin = pin_buf0_a, .output_pin = pin_buf0_y, .kind = icts::ClockPropagationKind::kBuffer}).ok());

  auto* clock1 = design.makeClock("clk1", "clk1");
  clock1->set_clock_source(pin_clk1);
  clock1->set_clock_source_net(net_clk1);
  clock1->set_clock_period_ns(20.0);
  clock1->add_net(net_clk1);
  clock1->add_net(net_sub1);
  clock1->set_loads({pin_reg1_ck});
  ASSERT_TRUE(clock1->addPropagationArc({.inst = buf1, .input_pin = pin_buf1_a, .output_pin = pin_buf1_y, .kind = icts::ClockPropagationKind::kInverter}).ok());

  icts::ClockLayout clock_layout;
  clock_layout.set_design_dbu_per_um(1000);
  clock_layout.ensureClock("clk0", "clk0", 0U);
  clock_layout.ensureClock("clk1", "clk1", 1U);
  const auto add_routed_net
      = [&](std::size_t clock_idx, const std::string& clock_name, const std::string& net_name, icts::Point<int> begin, icts::Point<int> end) -> void {
    icts::ClockLayoutNet net;
    net.clock_name = clock_name;
    net.net_name = net_name;
    net.clock_index = clock_idx;
    icts::ClockLayoutSegment seg;
    seg.begin = begin;
    seg.end = end;
    seg.clock_index = clock_idx;
    seg.routed = true;
    seg.degraded = false;
    net.routed_segments.push_back(seg);
    clock_layout.addNet(net);
  };
  add_routed_net(0U, "clk0", "clk0", {0, 0}, {1000, 0});
  add_routed_net(0U, "clk0", "clk0_sub", {1000, 0}, {3000, 0});
  add_routed_net(1U, "clk1", "clk1", {0, 5000}, {1000, 5000});
  add_routed_net(1U, "clk1", "clk1_sub", {1000, 5000}, {4000, 5000});

  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes = {
      {.pin_name = "clk0", .input = true, .top_level = true},
      {.pin_name = "u_buf0/A",
       .inst_name = "u_buf0",
       .cell_master = "CTS_REPEATER",
       .x_dbu = 1000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A",
       .input_cap_profile_available = true},
      {.pin_name = "u_buf0/Y", .inst_name = "u_buf0", .cell_master = "CTS_REPEATER", .x_dbu = 1000, .output = true, .port_name = "Y", .logic_function = "A"},
      {.pin_name = "u_reg0/CLK",
       .inst_name = "u_reg0",
       .cell_master = "DFF_X1",
       .x_dbu = 3000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 1.0,
       .input = true,
       .port_name = "CLK",
       .clock_pin = true,
       .input_cap_profile_available = true},
      {.pin_name = "clk1", .y_dbu = 5000, .input = true, .top_level = true},
      {.pin_name = "u_buf1/A",
       .inst_name = "u_buf1",
       .cell_master = "CTS_INVERTER",
       .x_dbu = 1000,
       .y_dbu = 5000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A",
       .input_cap_profile_available = true},
      {.pin_name = "u_buf1/Y",
       .inst_name = "u_buf1",
       .cell_master = "CTS_INVERTER",
       .x_dbu = 1000,
       .y_dbu = 5000,
       .output = true,
       .port_name = "Y",
       .logic_function = "!A"},
      {.pin_name = "u_reg1/CLK",
       .inst_name = "u_reg1",
       .cell_master = "DFF_X1",
       .x_dbu = 4000,
       .y_dbu = 5000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 1.0,
       .input = true,
       .port_name = "CLK",
       .clock_pin = true,
       .input_cap_profile_available = true},
  };
  graph.nets = {
      {.net_name = "clk0", .driver_pin = "clk0", .load_pins = {"u_buf0/A"}, .rc_segments = {}},
      {.net_name = "clk0_sub", .driver_pin = "u_buf0/Y", .load_pins = {"u_reg0/CLK"}, .rc_segments = {}},
      {.net_name = "clk1", .driver_pin = "clk1", .load_pins = {"u_buf1/A"}, .rc_segments = {}},
      {.net_name = "clk1_sub", .driver_pin = "u_buf1/Y", .load_pins = {"u_reg1/CLK"}, .rc_segments = {}},
  };
  graph.arcs = {
      {.inst_name = "u_buf0",
       .cell_master = "CTS_REPEATER",
       .input_port = "A",
       .output_port = "Y",
       .input_pin = "u_buf0/A",
       .output_pin = "u_buf0/Y",
       .positive_unate = true},
      {.inst_name = "u_buf1",
       .cell_master = "CTS_INVERTER",
       .input_port = "A",
       .output_port = "Y",
       .input_pin = "u_buf1/A",
       .output_pin = "u_buf1/Y",
       .negative_unate = true},
  };

  icts::SdcClockData constraints;
  for (const auto& [name, period] : {std::pair{std::string{"clk0"}, 10.0}, std::pair{std::string{"clk1"}, 20.0}}) {
    icts::SdcClockDecl decl;
    decl.kind = icts::SdcClockDecl::Kind::kPrimary;
    decl.clock_name = name;
    decl.period_ns = period;
    decl.period_resolved = true;
    decl.waveform_ns = {0.0, 0.5 * period};
    decl.waveform_resolved = true;
    decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = name}};
    constraints.clocks.push_back(std::move(decl));
    constraints.propagated_clocks.push_back({.kind = icts::SdcObjectKind::kClock, .name = name});
  }

  icts::FastSTA fast_sta;
  fast_sta.bindEnvironment({.wrapper = &wrapper,
                            .dbu_per_um = 1000,
                            .routing_layer = 1,
                            .root_input_slew_ns = 0.03,
                            .sdc_clock_transitions_ns = std::map<std::string, double>{{"clk0", 0.02}, {"clk1", 0.05}}});
  const auto complete0 = fast_sta.buildContext({.clock = clock0,
                                                .timing_graph = &graph,
                                                .constraints = &constraints,
                                                .require_power = false,
                                                .committed_design = &design,
                                                .committed_layout = &clock_layout,
                                                .propagate_all_clocks = true});
  ASSERT_TRUE(complete0.context_id.has_value()) << complete0.failure_reason;
  const auto complete1 = fast_sta.buildContext({.clock = clock1,
                                                .timing_graph = &graph,
                                                .constraints = &constraints,
                                                .require_power = false,
                                                .committed_design = &design,
                                                .committed_layout = &clock_layout,
                                                .propagate_all_clocks = true});
  ASSERT_TRUE(complete1.context_id.has_value()) << complete1.failure_reason;
  const std::array<icts::FastStaContextId, 2U> sources{*complete0.context_id, *complete1.context_id};

  const auto verify_parity = [&](icts::FastStaContextId shared_id, const icts::ClockLayout& current_layout) -> void {
    const std::array<icts::Clock*, 2U> clocks{clock0, clock1};
    for (std::size_t i = 0U; i < clocks.size(); ++i) {
      ASSERT_TRUE(fast_sta.selectClockScope(shared_id, i));
      const auto individual = fast_sta.buildClockProposalContext(sources.at(i), {.clock = clocks.at(i),
                                                                                 .timing_graph = nullptr,
                                                                                 .constraints = &constraints,
                                                                                 .require_power = false,
                                                                                 .committed_design = &design,
                                                                                 .committed_layout = &current_layout,
                                                                                 .propagate_all_clocks = true});
      ASSERT_TRUE(individual.context_id.has_value()) << individual.failure_reason;

      const auto shared_graph = fast_sta.collectClockGraph(shared_id);
      const auto single_graph = fast_sta.collectClockGraph(*individual.context_id);
      ASSERT_TRUE(shared_graph.has_value());
      ASSERT_TRUE(single_graph.has_value());
      EXPECT_EQ(shared_graph->clock_name, single_graph->clock_name);
      ASSERT_EQ(shared_graph->nodes.size(), single_graph->nodes.size());
      ASSERT_EQ(shared_graph->edges.size(), single_graph->edges.size());
      ASSERT_EQ(shared_graph->root_node_ids.size(), single_graph->root_node_ids.size());
      for (const auto& single_node : single_graph->nodes) {
        const auto found = std::ranges::find(shared_graph->nodes, single_node.name, &icts::FastStaClockGraphNode::name);
        ASSERT_NE(found, shared_graph->nodes.end()) << single_node.name;
        EXPECT_EQ(found->sink, single_node.sink);
        ASSERT_EQ(found->arrival_ns.has_value(), single_node.arrival_ns.has_value());
        ASSERT_EQ(found->slew_ns.has_value(), single_node.slew_ns.has_value());
        if (single_node.arrival_ns.has_value()) {
          EXPECT_DOUBLE_EQ(*found->arrival_ns, *single_node.arrival_ns);
        }
        if (single_node.slew_ns.has_value()) {
          EXPECT_DOUBLE_EQ(*found->slew_ns, *single_node.slew_ns);
        }
      }
      const auto graph_edges = [](const icts::FastStaClockGraph& g) {
        std::vector<std::tuple<std::string, std::string, bool, bool, std::string, std::string>> result;
        result.reserve(g.edges.size());
        for (const auto& e : g.edges) {
          result.emplace_back(g.nodes.at(e.from_node_id).name, g.nodes.at(e.to_node_id).name, e.cell_arc, e.negative_unate, e.net_name, e.cell_master);
        }
        std::ranges::sort(result);
        return result;
      };
      EXPECT_EQ(graph_edges(*shared_graph), graph_edges(*single_graph));
      if (i == 1U) {
        const auto inverter = std::ranges::find(shared_graph->edges, "CTS_INVERTER", &icts::FastStaClockGraphEdge::cell_master);
        ASSERT_NE(inverter, shared_graph->edges.end());
        EXPECT_TRUE(inverter->cell_arc);
        EXPECT_TRUE(inverter->negative_unate);
      }
      const auto graph_roots = [](const icts::FastStaClockGraph& g) {
        std::vector<std::string> names;
        names.reserve(g.root_node_ids.size());
        for (const auto id : g.root_node_ids) {
          names.push_back(g.nodes.at(id).name);
        }
        std::ranges::sort(names);
        return names;
      };
      EXPECT_EQ(graph_roots(*shared_graph), graph_roots(*single_graph));

      const auto shared_scope = fast_sta.queryClockElectricalScope(shared_id);
      const auto single_scope = fast_sta.queryClockElectricalScope(*individual.context_id);
      ASSERT_TRUE(shared_scope.has_value());
      ASSERT_TRUE(single_scope.has_value());
      EXPECT_EQ(shared_scope->net_ids.size(), single_scope->net_ids.size());
      EXPECT_EQ(shared_scope->external_pad_boundary_net_ids.size(), single_scope->external_pad_boundary_net_ids.size());
      EXPECT_EQ(shared_scope->declaration_only_net_ids.size(), single_scope->declaration_only_net_ids.size());
      EXPECT_EQ(shared_scope->node_ids.size(), single_scope->node_ids.size());

      std::unordered_map<std::string, icts::FastStaCapStatus> shared_caps;
      for (const auto net_id : shared_scope->net_ids) {
        const auto cap = fast_sta.queryCapStatus(shared_id, net_id);
        ASSERT_TRUE(cap.has_value());
        shared_caps.emplace(cap->net_name, *cap);
      }
      for (const auto net_id : single_scope->net_ids) {
        const auto cap = fast_sta.queryCapStatus(*individual.context_id, net_id);
        ASSERT_TRUE(cap.has_value());
        ASSERT_TRUE(shared_caps.contains(cap->net_name));
        EXPECT_DOUBLE_EQ(shared_caps.at(cap->net_name).load_cap_pf, cap->load_cap_pf);
        EXPECT_DOUBLE_EQ(shared_caps.at(cap->net_name).max_cap_pf, cap->max_cap_pf);
      }
      std::unordered_map<std::string, icts::FastStaSlewStatus> shared_slews;
      for (const auto node_id : shared_scope->node_ids) {
        const auto slew = fast_sta.querySlewStatus(shared_id, node_id);
        ASSERT_TRUE(slew.has_value());
        shared_slews.emplace(slew->node_name, *slew);
      }
      for (const auto node_id : single_scope->node_ids) {
        const auto slew = fast_sta.querySlewStatus(*individual.context_id, node_id);
        ASSERT_TRUE(slew.has_value());
        ASSERT_TRUE(shared_slews.contains(slew->node_name));
        EXPECT_DOUBLE_EQ(shared_slews.at(slew->node_name).slew_ns, slew->slew_ns);
        EXPECT_DOUBLE_EQ(shared_slews.at(slew->node_name).max_slew_ns, slew->max_slew_ns);
        EXPECT_DOUBLE_EQ(shared_slews.at(slew->node_name).clock_slew_budget_ns, slew->clock_slew_budget_ns);
      }
      EXPECT_TRUE(fast_sta.eraseContext(*individual.context_id));
    }
  };

  const auto read_sink_arrival = [&](icts::FastStaContextId context_id, std::size_t scope_index, std::string_view sink_name) -> double {
    EXPECT_TRUE(fast_sta.selectClockScope(context_id, scope_index));
    const auto graph_view = fast_sta.collectClockGraph(context_id);
    if (!graph_view.has_value()) {
      ADD_FAILURE() << "collectClockGraph unavailable";
      return 0.0;
    }
    const auto iter = std::ranges::find(graph_view->nodes, sink_name, &icts::FastStaClockGraphNode::name);
    if (iter == graph_view->nodes.end() || !iter->arrival_ns.has_value()) {
      ADD_FAILURE() << "Sink arrival unavailable: " << sink_name;
      return 0.0;
    }
    return *iter->arrival_ns;
  };

  const auto batch1 = fast_sta.buildClockProposalBatch(sources, design, clock_layout, constraints, std::nullopt, false);
  ASSERT_TRUE(batch1.ok()) << batch1.failure_reason;
  ASSERT_TRUE(batch1.shared_context_id.has_value());
  verify_parity(*batch1.shared_context_id, clock_layout);
  const double clk0_arrival_before = read_sink_arrival(*batch1.shared_context_id, 0U, "u_reg0/CLK");
  const double clk1_arrival_before = read_sink_arrival(*batch1.shared_context_id, 1U, "u_reg1/CLK");

  // Mutate only clk1_sub route geometry into a longer detour while keeping pin endpoints, and reuse clk0 RC from batch1.
  auto* clk1_entry = clock_layout.findClock(1U);
  ASSERT_NE(clk1_entry, nullptr);
  auto& clk1_sub_segments = clk1_entry->nets.back().routed_segments;
  auto make_detour_seg = [](icts::Point<int> begin, icts::Point<int> end) -> icts::ClockLayoutSegment {
    icts::ClockLayoutSegment seg;
    seg.begin = begin;
    seg.end = end;
    seg.clock_index = 1U;
    seg.routed = true;
    seg.degraded = false;
    return seg;
  };
  clk1_sub_segments = {
      make_detour_seg({1000, 5000}, {1000, 7000}),
      make_detour_seg({1000, 7000}, {4000, 7000}),
      make_detour_seg({4000, 7000}, {4000, 5000}),
  };
  const auto batch2 = fast_sta.buildClockProposalBatch(sources, design, clock_layout, constraints, batch1.shared_context_id, false);
  ASSERT_TRUE(batch2.ok()) << batch2.failure_reason;
  ASSERT_TRUE(batch2.shared_context_id.has_value());
  verify_parity(*batch2.shared_context_id, clock_layout);
  EXPECT_DOUBLE_EQ(read_sink_arrival(*batch2.shared_context_id, 0U, "u_reg0/CLK"), clk0_arrival_before);
  EXPECT_GT(read_sink_arrival(*batch2.shared_context_id, 1U, "u_reg1/CLK"), clk1_arrival_before);

  const std::unordered_set<std::string> dirty{"clk1_sub"};
  const auto incremental = fast_sta.buildClockProposalBatch(sources, design, clock_layout, constraints, batch1.shared_context_id, false, &dirty);
  const auto rebuilt = fast_sta.buildClockProposalBatch(sources, design, clock_layout, constraints, std::nullopt, false);
  ASSERT_TRUE(incremental.ok()) << incremental.failure_reason;
  ASSERT_TRUE(rebuilt.ok()) << rebuilt.failure_reason;
  ASSERT_TRUE(incremental.shared_context_id);
  ASSERT_TRUE(rebuilt.shared_context_id);
  EXPECT_EQ(incremental.updated_scopes, (std::vector<bool>{false, true}));
  verify_parity(*incremental.shared_context_id, clock_layout);
  for (std::size_t scope = 0; scope < 2U; ++scope) {
    ASSERT_TRUE(fast_sta.selectClockScope(*incremental.shared_context_id, scope));
    ASSERT_TRUE(fast_sta.selectClockScope(*rebuilt.shared_context_id, scope));
    const auto a = fast_sta.collectClockGraph(*incremental.shared_context_id);
    const auto b = fast_sta.collectClockGraph(*rebuilt.shared_context_id);
    ASSERT_TRUE(a && b);
    ASSERT_EQ(a->nodes.size(), b->nodes.size());
    const auto exact = [](std::optional<double> lhs, std::optional<double> rhs) {
      EXPECT_EQ(lhs.has_value(), rhs.has_value());
      if (lhs && rhs) {
        EXPECT_EQ(std::bit_cast<std::uint64_t>(*lhs), std::bit_cast<std::uint64_t>(*rhs));
      }
    };
    for (const auto& node : a->nodes) {
      const auto peer = std::ranges::find(b->nodes, node.name, &icts::FastStaClockGraphNode::name);
      ASSERT_NE(peer, b->nodes.end());
      exact(node.arrival_ns, peer->arrival_ns);
      exact(node.slew_ns, peer->slew_ns);
    }
  }
  EXPECT_TRUE(fast_sta.eraseContext(*incremental.shared_context_id));
  EXPECT_TRUE(fast_sta.eraseContext(*rebuilt.shared_context_id));
  EXPECT_TRUE(fast_sta.eraseContext(*batch1.shared_context_id));
  EXPECT_TRUE(fast_sta.eraseContext(*batch2.shared_context_id));
  EXPECT_TRUE(fast_sta.eraseContext(*complete0.context_id));
  EXPECT_TRUE(fast_sta.eraseContext(*complete1.context_id));
}

TEST(FastSTATest, PortSlewRemainsPairedWithItsAnalysisRc)
{
  icts::Wrapper wrapper;
  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes = {
      {.pin_name = "clk", .input = true, .top_level = true},
      {.pin_name = "ff/CK",
       .inst_name = "ff",
       .x_dbu = 1000,
       .input_cap_pf = 0.144,
       .input_cap_pf_by_timing = {{{0.072, 0.036}, {0.144, 0.108}}},
       .max_slew_ns = 0.095,
       .input = true,
       .port_name = "CK",
       .clock_pin = true,
       .input_cap_profile_available = true},
  };
  graph.nets
      = {{.net_name = "clk", .driver_pin = "clk", .load_pins = {"ff/CK"}, .rc_segments = {{.begin_x_dbu = 0, .end_x_dbu = 1000, .resistance_ohm = 100.0}}}};

  icts::SdcClockData constraints;
  constraints.clocks = {{.kind = icts::SdcClockDecl::Kind::kPrimary,
                         .clock_name = "clk",
                         .targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}},
                         .generated_sources = {},
                         .period_ns = 10.0,
                         .period_resolved = true,
                         .waveform_ns = {0.0, 5.0},
                         .generated_edges = {},
                         .generated_edge_shifts_ns = {},
                         .waveform_resolved = true}};
  const icts::SdcObjectRef clock_ref{.kind = icts::SdcObjectKind::kClock, .name = "clk"};
  constraints.propagated_clocks = {clock_ref};
  constraints.clock_transitions = {
      {.clocks = {clock_ref}, .value_ns = 0.080, .transition = icts::SdcTransition::kRise, .max = false},
      {.clocks = {clock_ref}, .value_ns = 0.030, .transition = icts::SdcTransition::kRise, .min = false},
      {.clocks = {clock_ref}, .value_ns = 0.050, .transition = icts::SdcTransition::kFall, .max = false},
      {.clocks = {clock_ref}, .value_ns = 0.045, .transition = icts::SdcTransition::kFall, .min = false},
  };

  icts::FastSTA fast_sta;
  fast_sta.bindEnvironment({.wrapper = &wrapper, .dbu_per_um = 1000, .routing_layer = 1});
  const auto build = fast_sta.buildContext({.timing_graph = &graph, .constraints = &constraints, .require_power = false});
  if (!build.context_id) {
    FAIL() << build.failure_reason;
  }
  const auto context_id = *build.context_id;
  const auto slew = fast_sta.querySlewStatus(context_id, 1U);
  if (!slew) {
    FAIL() << "Missing sink slew";
  }
  const auto& sink_slew = *slew;
  ASSERT_TRUE(sink_slew.constraint_available);
  EXPECT_FALSE(sink_slew.violated);
  EXPECT_NEAR(sink_slew.slew_ns, 0.090, 0.0001);

  const auto clock_graph = fast_sta.collectClockGraph(context_id);
  if (!clock_graph) {
    FAIL() << "Missing clock graph";
  }
  const auto& nodes = clock_graph->nodes;
  const auto sink = std::ranges::find(nodes, "ff/CK", &icts::FastStaClockGraphNode::name);
  ASSERT_NE(sink, nodes.end());
  ASSERT_EQ(sink->timing_states.size(), 4U);
  constexpr std::array<std::array<double, 2U>, 2U> expected_slew_ns{{{0.090, 0.055}, {0.050, 0.060}}};
  for (const auto& state : sink->timing_states) {
    SCOPED_TRACE(static_cast<int>(state.analysis));
    SCOPED_TRACE(static_cast<int>(state.local_transition));
    EXPECT_EQ(state.source_transition, state.local_transition);
    const auto analysis = state.analysis == icts::FastStaClockGraphAnalysis::kEarly ? 0U : 1U;
    const auto edge = state.local_transition == icts::FastStaClockGraphTransition::kRise ? 0U : 1U;
    EXPECT_NEAR(state.slew_ns, expected_slew_ns.at(analysis).at(edge), 0.0001);
    EXPECT_EQ(state.worst_slew_ns, std::optional{state.slew_ns});
  }
}

TEST(FastSTATest, ClockSlewStorageIsLazyForLogicNodesAndNets)
{
  auto context = MakeTinyContext();
  const auto data_src = context.nodes.size();
  const auto data_sink = data_src + 1U;
  const auto data_net = context.nets.size();
  context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kSource, "data", "", "data", "", {}, 0.0, icts::kInvalidFastStaNetId, {data_net}));
  context.nodes.back().domain = icts::FastStaNodeDomain::kLogic;
  context.nodes.back().top_level = true;
  context.nodes.back().input = true;
  context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kSink, "out", "", "out", "", {}, 0.1, data_net, {}));
  context.nodes.back().domain = icts::FastStaNodeDomain::kLogic;
  context.nodes.back().top_level = true;
  context.nodes.back().output = true;
  auto rc = MakeParasitic({MakeRcNode("data@0", 0.0, 0.0, 0.0, 0.0, data_src), MakeRcNode("data@1", 0.0, 0.1, 0.1, 0.0, data_sink)},
                          {{.from = 0U, .to = 1U, .resistance_ohm = 100.0}}, 0U);
  context.nets.push_back(MakeNet("data", data_src, {data_sink}, 1.0, std::move(rc)));
  context.nets.back().domain = icts::FastStaNetDomain::kLogic;

  ASSERT_TRUE(icts::FastStaTiming::update(context)) << context.timing_summary.fallback_reason;
  for (const auto& point : context.nodeTiming(data_sink, true)) {
    EXPECT_TRUE(point.valid);
  }
  for (const auto& point : context.nodeTiming(data_sink, false)) {
    EXPECT_TRUE(point.valid);
  }
  EXPECT_FALSE(context.nodes.at(2U).side().clock_worst_slew_timing.empty());
  EXPECT_FALSE(context.nets.at(1U).clockState().clock_worst_slew_driver_timing.empty());
  for (const auto id : {data_src, data_sink}) {
    const auto& states = context.nodes.at(id).side().clock_worst_slew_timing;
    EXPECT_EQ(states.capacity(), 0U);
  }
  const auto& responses = context.nets.at(data_net).clockState().clock_worst_slew_driver_timing;
  EXPECT_EQ(responses.capacity(), 0U);
}

TEST(FastSTATest, IntermediateArrivalArcWorstSlewIsDetectedAcrossStages)
{
  auto make_const_table = [](icts::FastStaLibertyTableKind kind, icts::FastStaTransition transition, double value) -> icts::FastStaLibertyTable {
    return icts::FastStaLibertyTable{
        .kind = kind,
        .transition = transition,
        .axes = {MakeAxis(icts::FastStaLibertyAxisKind::kInputSlew, {0.01, 0.20}), MakeAxis(icts::FastStaLibertyAxisKind::kOutputLoad, {0.01, 1.00})},
        .values = {value, value, value, value},
    };
  };
  auto make_const_arc = [&](double delay_ns, double slew_ns) -> icts::FastStaLibertyArc {
    icts::FastStaLibertyArc arc;
    arc.from_port = "A";
    arc.to_port = "Y";
    arc.positive_unate = true;
    arc.delay_tables = {make_const_table(icts::FastStaLibertyTableKind::kCellDelay, icts::FastStaTransition::kRise, delay_ns),
                        make_const_table(icts::FastStaLibertyTableKind::kCellDelay, icts::FastStaTransition::kFall, delay_ns)};
    arc.slew_tables = {make_const_table(icts::FastStaLibertyTableKind::kOutputSlew, icts::FastStaTransition::kRise, slew_ns),
                       make_const_table(icts::FastStaLibertyTableKind::kOutputSlew, icts::FastStaTransition::kFall, slew_ns)};
    return arc;
  };

  auto multi_cell = MakeReferenceBufferCell();
  multi_cell.cell_master = "MULTI_ARC_BUF";
  multi_cell.output_slew_limit_ns = 0.060;
  multi_cell.timing_arcs = {
      make_const_arc(0.030, 0.020),
      make_const_arc(0.050, 0.090),
      make_const_arc(0.080, 0.030),
  };
  multi_cell.timing_arc = multi_cell.timing_arcs.back();

  auto stage2_cell = MakeReferenceBufferCell();
  stage2_cell.cell_master = "STAGE2_BUF";
  stage2_cell.output_slew_limit_ns = 0.200;
  auto make_slope_table
      = [&](icts::FastStaLibertyTableKind kind, icts::FastStaTransition transition, double low_slew_val, double high_slew_val) -> icts::FastStaLibertyTable {
    return icts::FastStaLibertyTable{
        .kind = kind,
        .transition = transition,
        .axes = {MakeAxis(icts::FastStaLibertyAxisKind::kInputSlew, {0.01, 0.20}), MakeAxis(icts::FastStaLibertyAxisKind::kOutputLoad, {0.01, 1.00})},
        .values = {low_slew_val, low_slew_val, high_slew_val, high_slew_val},
    };
  };
  icts::FastStaLibertyArc stage2_arc;
  stage2_arc.from_port = "A";
  stage2_arc.to_port = "Y";
  stage2_arc.positive_unate = true;
  stage2_arc.delay_tables = {make_slope_table(icts::FastStaLibertyTableKind::kCellDelay, icts::FastStaTransition::kRise, 0.040, 0.060),
                             make_slope_table(icts::FastStaLibertyTableKind::kCellDelay, icts::FastStaTransition::kFall, 0.040, 0.060)};
  stage2_arc.slew_tables = {make_slope_table(icts::FastStaLibertyTableKind::kOutputSlew, icts::FastStaTransition::kRise, 0.020, 0.140),
                            make_slope_table(icts::FastStaLibertyTableKind::kOutputSlew, icts::FastStaTransition::kFall, 0.020, 0.140)};
  stage2_cell.timing_arcs = {stage2_arc};
  stage2_cell.timing_arc = stage2_cell.timing_arcs.front();

  auto ff_cell = MakeCell("DFF_X1", 0.02, 1.0, 1e-5);

  icts::FastStaContext context;
  context.clock_name = "clk";
  context.clock_net_name = "clk";
  context.clock_period_ns = 10.0;
  context.root_input_slew_ns = 0.020;
  context.configured_buffer_slew_ns = 0.060;
  context.configured_sink_slew_ns = 0.060;
  context.source_node_id = 0U;
  auto make_clock_node = [](icts::FastStaNodeKind kind, std::string name, std::string inst_name, std::string pin_name, std::string cell_master,
                            icts::FastStaPoint location, double input_cap_pf, icts::FastStaNetId incoming_net_id,
                            std::vector<icts::FastStaNetId> output_net_ids, bool top_level, bool input, bool output) -> icts::FastStaNode {
    auto node = MakeNode(kind, std::move(name), std::move(inst_name), std::move(pin_name), std::move(cell_master), location, input_cap_pf, incoming_net_id,
                         std::move(output_net_ids));
    node.top_level = top_level;
    node.input = input;
    node.output = output;
    node.setPortName(node.pinName());
    node.setUniformSlewLimit(kind == icts::FastStaNodeKind::kBufferOutput ? 0.060 : 0.060, false);
    return node;
  };
  context.nodes = {
      make_clock_node(icts::FastStaNodeKind::kSource, "clk", "", "clk", "", {}, 0.0, icts::kInvalidFastStaNetId, {0U}, true, true, false),
      make_clock_node(icts::FastStaNodeKind::kBufferInput, "u_multi/A", "u_multi", "A", "MULTI_ARC_BUF", {.x_dbu = 1000, .y_dbu = 0}, 0.02, 0U, {}, false, true,
                      false),
      make_clock_node(icts::FastStaNodeKind::kBufferOutput, "u_multi/Y", "u_multi", "Y", "MULTI_ARC_BUF", {.x_dbu = 1000, .y_dbu = 0}, 0.0,
                      icts::kInvalidFastStaNetId, {1U}, false, false, true),
      make_clock_node(icts::FastStaNodeKind::kBufferInput, "u_stage2/A", "u_stage2", "A", "STAGE2_BUF", {.x_dbu = 2000, .y_dbu = 0}, 0.02, 1U, {}, false, true,
                      false),
      make_clock_node(icts::FastStaNodeKind::kBufferOutput, "u_stage2/Y", "u_stage2", "Y", "STAGE2_BUF", {.x_dbu = 2000, .y_dbu = 0}, 0.0,
                      icts::kInvalidFastStaNetId, {2U}, false, false, true),
      make_clock_node(icts::FastStaNodeKind::kSink, "u_ff/CLK", "u_ff", "CLK", "DFF_X1", {.x_dbu = 3000, .y_dbu = 0}, 0.02, 2U, {}, false, true, false),
  };
  context.nodes.at(2U).setUniformSlewLimit(0.060, true);
  context.nodes.at(3U).setInputCaps({{{0.02, 0.02}, {0.04, 0.04}}});
  context.nodes.at(3U).input_cap_profile_available = true;
  context.nodes.at(4U).setUniformSlewLimit(0.200, true);
  context.liberty_cell_by_master.emplace("MULTI_ARC_BUF", multi_cell);
  context.liberty_cell_by_master.emplace("STAGE2_BUF", stage2_cell);
  context.liberty_cell_by_master.emplace("DFF_X1", ff_cell);
  context.clock_receiver_liberty_by_master.emplace("MULTI_ARC_BUF", multi_cell);
  context.clock_receiver_liberty_by_master.emplace("STAGE2_BUF", stage2_cell);
  context.clock_receiver_liberty_by_master.emplace("DFF_X1", ff_cell);
  for (icts::FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    context.node_id_by_name.emplace(context.nodes.at(id).name(), id);
  }
  context.buffer_input_node_id_by_inst = {{"u_multi", 1U}, {"u_stage2", 3U}};
  context.buffer_output_node_id_by_inst = {{"u_multi", 2U}, {"u_stage2", 4U}};
  context.initial_buffer_inputs = context.buffer_input_node_id_by_inst;
  context.initial_buffer_outputs = context.buffer_output_node_id_by_inst;
  context.editLogicGraph().arcs = {
      {.from_node_id = 1U,
       .to_node_id = 2U,
       .cell_master = context.intern("MULTI_ARC_BUF"),
       .from_port = context.intern("A"),
       .to_port = context.intern("Y"),
       .positive_unate = true},
      {.from_node_id = 3U,
       .to_node_id = 4U,
       .cell_master = context.intern("STAGE2_BUF"),
       .from_port = context.intern("A"),
       .to_port = context.intern("Y"),
       .positive_unate = true},
  };
  auto make_simple_net = [](std::string name, icts::FastStaNodeId driver, std::vector<icts::FastStaNodeId> loads) -> icts::FastStaNet {
    std::vector<icts::FastStaRcNode> rc_nodes{MakeRcNode(name + "@0", 0.0, 0.0, 0.0, 0.0, driver)};
    std::vector<icts::FastStaRcEdge> rc_edges;
    std::vector<icts::FastStaRcNodeId> load_rc_ids;
    for (std::size_t idx = 0U; idx < loads.size(); ++idx) {
      const auto rc_id = static_cast<icts::FastStaRcNodeId>(idx + 1U);
      rc_nodes.push_back(MakeRcNode(name + "@" + std::to_string(rc_id), 0.02, 0.1, 0.1, 0.02, loads.at(idx)));
      rc_edges.push_back(icts::FastStaRcEdge{.from = 0U, .to = rc_id, .resistance_ohm = 50.0});
      load_rc_ids.push_back(rc_id);
    }
    auto net = MakeNet(std::move(name), driver, std::move(loads), 1.0, MakeParasitic(std::move(rc_nodes), std::move(rc_edges), 0U));
    net.editLoadRcNodes() = std::move(load_rc_ids);
    return net;
  };
  context.nets = {
      make_simple_net("clk", 0U, {1U}),
      make_simple_net("n1", 2U, {3U}),
      make_simple_net("n2", 4U, {5U}),
  };
  for (icts::FastStaNetId id = 0U; id < context.nets.size(); ++id) {
    context.net_id_by_name.emplace(context.nets.at(id).name(), id);
  }
  icts::SdcClockDecl decl;
  decl.kind = icts::SdcClockDecl::Kind::kPrimary;
  decl.clock_name = "clk";
  decl.period_ns = 10.0;
  decl.period_resolved = true;
  decl.waveform_ns = {0.0, 5.0};
  decl.waveform_resolved = true;
  decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}};
  context.constraints.clocks = {std::move(decl)};
  context.constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};
  context.electrical_limits = std::make_shared<const icts::ScopedElectricalLimits>(context.constraints);

  ASSERT_FALSE(icts::FastStaConstraints::prepare(context).has_value());
  ASSERT_TRUE(icts::FastStaTiming::update(context)) << context.timing_summary.fallback_reason;

  // Earliest/latest arrivals stay owned by the 30ps/80ps arcs, while the 50ps/90ps arc drives worst slew
  // across both the multi-arc cell output and downstream wire/buffer stages.
  const auto& multi_out = context.nodes.at(2U);
  const auto& multi_early = multi_out.side().clock_early_timing.at(0U).at(0U);
  const auto& multi_late = multi_out.side().clock_late_timing.at(0U).at(0U);
  EXPECT_NEAR(multi_early.arrival_ns, 0.030, 0.005);
  EXPECT_NEAR(multi_late.arrival_ns, 0.080, 0.005);
  EXPECT_NEAR(multi_late.arrival_ns - multi_early.arrival_ns, 0.050, 1e-6);
  EXPECT_NEAR(multi_late.slew_ns, 0.030, 1e-6);
  const auto& stage2_in = context.nodes.at(3U);
  EXPECT_LT(stage2_in.side().clock_late_timing.at(0U).at(0U).slew_ns, 0.040);

  const auto& stage2_out = context.nodes.at(4U);
  EXPECT_LT(stage2_out.side().clock_late_timing.at(0U).at(0U).slew_ns, 0.040);
  const auto& output_net = context.nets.at(1U);
  for (std::size_t analysis = 0U; analysis < 2U; ++analysis) {
    const auto& worst = multi_out.side().clock_worst_slew_timing.at(analysis).at(0U).at(0U);
    EXPECT_NEAR(worst.slew_ns, 0.090, 1e-6);
    const auto& response = output_net.clockState().clock_worst_slew_driver_timing.at(analysis).at(0U).at(0U);
    EXPECT_TRUE(response.valid);
    EXPECT_DOUBLE_EQ(response.driver_slew_ns, worst.slew_ns);
    EXPECT_NEAR(response.gate_delay_ns, 0.050, 1e-6);
    const auto expected_driver
        = icts::FastStaDmpCeff::calcDriverTiming(multi_cell, multi_cell.timing_arcs.at(1U), output_net.driverPiByTiming().at(analysis).at(0U),
                                                 icts::FastStaTransition::kRise, worst.driver_input_slew_ns);
    EXPECT_EQ(response, expected_driver);
    const auto elmore_ns = output_net.parasitic().rc_nodes.at(output_net.loadRcNodes().front()).details().elmore_delay_ns_by_timing.at(analysis).at(0U);
    const auto expected_load = icts::FastStaDmpCeff::calcLoadDelaySlew(expected_driver, elmore_ns, &stage2_cell);
    const auto load_slew_ns = stage2_in.side().clock_worst_slew_timing.at(analysis).at(0U).at(0U).slew_ns;
    EXPECT_DOUBLE_EQ(load_slew_ns, expected_load.load_slew_ns);
    EXPECT_GE(load_slew_ns, 0.090 - 1e-9);
    EXPECT_GT(stage2_out.side().clock_worst_slew_timing.at(analysis).at(0U).at(0U).slew_ns, 0.060);
  }
}

void verifyPreboundMuxCaseSelection(bool select_a2)
{
  const auto test_dir = std::filesystem::path(__FILE__).parent_path();
  const auto lib_path = (test_dir.parent_path().parent_path() / "io/ClockSourceNormalization.lib").string();
  const std::vector<std::string> libraries{lib_path};
  dmInst->get_config().set_lib_paths(libraries);
  ASSERT_TRUE(dmInst->readLib(libraries));

  idb::IdbLayout idb_layout;
  idb_layout.get_units()->set_microns_dbu(1000);
  for (const auto* name : {"MUX2_X1", "DFF_X1"}) {
    auto* master = idb_layout.get_cell_master_list()->set_cell_master(name);
    master->set_width(1000U);
    master->set_height(1000U);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&idb_layout);

  icts::Design design;
  auto* mux = design.makeInst("u_mux");
  mux->set_cell_master("MUX2_X1");
  mux->set_type(icts::InstType::kMux);
  mux->set_location({1000, 0});
  auto* reg = design.makeInst("u_reg");
  reg->set_cell_master("DFF_X1");
  reg->set_type(icts::InstType::kFlipFlop);
  reg->set_location({2000, 0});

  auto* net_clk = design.makeNet("clk");
  auto* net_mux = design.makeNet("mux_out");
  auto make_pin = [&](const std::string& full_name, const std::string& port, icts::PinType type, icts::Inst* inst, icts::Net* net, int x) -> icts::Pin* {
    auto* pin = design.makePin(full_name);
    pin->set_name(port);
    pin->set_type(type);
    pin->set_inst(inst);
    pin->set_net(net);
    pin->set_io(inst == nullptr);
    pin->set_location({x, 0});
    return pin;
  };
  auto* pin_clk = make_pin("clk", "clk", icts::PinType::kIn, nullptr, net_clk, 0);
  auto* pin_mux_a1 = make_pin("u_mux/A1", "A1", icts::PinType::kIn, mux, net_clk, 1000);
  auto* pin_mux_a2 = make_pin("u_mux/A2", "A2", icts::PinType::kIn, mux, net_clk, 1000);
  auto* pin_mux_z = make_pin("u_mux/Z", "Z", icts::PinType::kOut, mux, net_mux, 1000);
  auto* pin_reg_ck = make_pin("u_reg/CLK", "CLK", icts::PinType::kClock, reg, net_mux, 2000);
  mux->set_pins({pin_mux_a1, pin_mux_a2, pin_mux_z});
  reg->set_pins({pin_reg_ck});
  net_clk->set_driver(pin_clk);
  net_clk->set_loads({pin_mux_a1, pin_mux_a2});
  net_mux->set_driver(pin_mux_z);
  net_mux->set_loads({pin_reg_ck});

  auto* clock = design.makeClock("clk", "clk");
  clock->set_clock_source(pin_clk);
  clock->set_clock_source_net(net_clk);
  clock->set_clock_period_ns(10.0);
  clock->add_net(net_clk);
  clock->add_net(net_mux);
  clock->set_loads({pin_reg_ck});
  // Always pre-bind A1 -> Z so reversed selection (select_a2) tests replacing a disabled prebound primary.
  ASSERT_TRUE(clock->addPropagationArc({.inst = mux, .input_pin = pin_mux_a1, .output_pin = pin_mux_z, .kind = icts::ClockPropagationKind::kClockMux}).ok());

  icts::ClockLayout clock_layout;
  clock_layout.set_design_dbu_per_um(1000);
  clock_layout.ensureClock("clk", "clk", 0U);

  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes = {
      {.pin_name = "clk", .input = true, .top_level = true},
      {.pin_name = "u_mux/A1",
       .inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .x_dbu = 1000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A1",
       .input_cap_profile_available = true},
      {.pin_name = "u_mux/A2",
       .inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .x_dbu = 1000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 0.5,
       .input = true,
       .port_name = "A2",
       .input_cap_profile_available = true},
      {.pin_name = "u_mux/S", .inst_name = "u_mux", .cell_master = "MUX2_X1", .x_dbu = 1000, .input_cap_pf = 0.01, .input = true, .port_name = "S"},
      {.pin_name = "u_mux/Z",
       .inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .x_dbu = 1000,
       .output = true,
       .port_name = "Z",
       .logic_function = "(A1 & !S) | (A2 & S)"},
      {.pin_name = "u_reg/CLK",
       .inst_name = "u_reg",
       .cell_master = "DFF_X1",
       .x_dbu = 2000,
       .input_cap_pf = 0.01,
       .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
       .max_slew_ns = 1.0,
       .input = true,
       .port_name = "CLK",
       .clock_pin = true,
       .input_cap_profile_available = true},
  };
  graph.nets = {
      {.net_name = "clk",
       .driver_pin = "clk",
       .load_pins = {"u_mux/A1", "u_mux/A2"},
       .rc_segments = {{.begin_x_dbu = 0, .end_x_dbu = 1000, .resistance_ohm = 10.0, .capacitance_pf = 0.01}}},
      {.net_name = "mux_out",
       .driver_pin = "u_mux/Z",
       .load_pins = {"u_reg/CLK"},
       .rc_segments = {{.begin_x_dbu = 1000, .end_x_dbu = 2000, .resistance_ohm = 10.0, .capacitance_pf = 0.01}}},
  };
  graph.arcs = {
      {.inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .input_port = "A1",
       .output_port = "Z",
       .input_pin = "u_mux/A1",
       .output_pin = "u_mux/Z",
       .positive_unate = true},
      {.inst_name = "u_mux",
       .cell_master = "MUX2_X1",
       .input_port = "A2",
       .output_port = "Z",
       .input_pin = "u_mux/A2",
       .output_pin = "u_mux/Z",
       .positive_unate = true},
  };

  icts::SdcClockData constraints;
  icts::SdcClockDecl decl;
  decl.kind = icts::SdcClockDecl::Kind::kPrimary;
  decl.clock_name = "clk";
  decl.period_ns = 10.0;
  decl.period_resolved = true;
  decl.waveform_ns = {0.0, 5.0};
  decl.waveform_resolved = true;
  decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}};
  constraints.clocks = {std::move(decl)};
  constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};
  constraints.case_analyses
      = {{.value = select_a2 ? icts::SdcCaseValue::kOne : icts::SdcCaseValue::kZero, .objects = {{.kind = icts::SdcObjectKind::kPin, .name = "u_mux/S"}}}};

  icts::FastSTA fast_sta;
  fast_sta.bindEnvironment({.wrapper = &wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = 0.03});
  const auto complete = fast_sta.buildContext({.clock = clock,
                                               .timing_graph = &graph,
                                               .constraints = &constraints,
                                               .require_power = false,
                                               .committed_design = &design,
                                               .committed_layout = &clock_layout,
                                               .propagate_all_clocks = true});
  ASSERT_TRUE(complete.context_id.has_value()) << complete.failure_reason;
  const std::array sources{*complete.context_id};
  const auto batch = fast_sta.buildClockProposalBatch(sources, design, clock_layout, constraints);
  ASSERT_TRUE(batch.shared_context_id.has_value()) << batch.failure_reason;
  ASSERT_TRUE(fast_sta.selectClockScope(*batch.shared_context_id, 0U));

  for (const auto id : {*complete.context_id, *batch.shared_context_id}) {
    const auto view = fast_sta.collectClockGraph(id);
    ASSERT_TRUE(view.has_value());
    auto find_node = [&](std::string_view name) -> const icts::FastStaClockGraphNode* {
      const auto it = std::ranges::find(view->nodes, name, &icts::FastStaClockGraphNode::name);
      return it == view->nodes.end() ? nullptr : &*it;
    };
    const auto* a1 = find_node("u_mux/A1");
    const auto* a2 = find_node("u_mux/A2");
    const auto* z = find_node("u_mux/Z");
    ASSERT_NE(a1, nullptr);
    ASSERT_NE(a2, nullptr);
    ASSERT_NE(z, nullptr);
    EXPECT_EQ(a1->kind, select_a2 ? icts::FastStaClockPointKind::kSink : icts::FastStaClockPointKind::kBufferInput);
    EXPECT_EQ(a2->kind, select_a2 ? icts::FastStaClockPointKind::kBufferInput : icts::FastStaClockPointKind::kSink);
    const bool has_a1_to_z
        = std::ranges::any_of(view->edges, [&](const auto& edge) -> bool { return edge.cell_arc && edge.from_node_id == a1->id && edge.to_node_id == z->id; });
    const bool has_a2_to_z
        = std::ranges::any_of(view->edges, [&](const auto& edge) -> bool { return edge.cell_arc && edge.from_node_id == a2->id && edge.to_node_id == z->id; });
    EXPECT_EQ(has_a1_to_z, !select_a2);
    EXPECT_EQ(has_a2_to_z, select_a2);
  }
  EXPECT_TRUE(fast_sta.eraseContext(*batch.shared_context_id));
  EXPECT_TRUE(fast_sta.eraseContext(*complete.context_id));
}

TEST(FastSTATest, CollectClockGraphExcludesCaseDisabledMuxArcsInSingleAndSharedContexts)
{
  verifyPreboundMuxCaseSelection(false);
}

TEST(FastSTATest, CollectClockGraphExcludesPreboundPrimaryMuxArcWhenCaseSelectsOtherInput)
{
  verifyPreboundMuxCaseSelection(true);
}

TEST(FastSTATest, SharedTrunkLateralCouplingCancelsCommonHoldSkewViaCrpr)
{
  icts::FastStaContext context;
  context.clock_name = "clk";
  context.clock_net_name = "clk_root";
  context.clock_period_ns = 10.0;
  context.root_input_slew_ns = 0.05;
  context.propagate_all_clocks = true;

  auto buf = MakeCell("BUF_X1", 0.20, 1.5, 0.01);
  buf.timing_arcs.push_back(buf.timing_arc);
  auto launch_arc = buf.timing_arc;
  launch_arc.from_port = "CLK";
  launch_arc.to_port = "Q";
  launch_arc.edge_triggered = true;
  launch_arc.trigger_transition = icts::FastStaTransition::kRise;
  buf.timing_arcs.push_back(std::move(launch_arc));
  context.liberty_cell_by_master["BUF_X1"] = std::move(buf);

  icts::SdcClockDecl clk_decl;
  clk_decl.kind = icts::SdcClockDecl::Kind::kPrimary;
  clk_decl.clock_name = "clk";
  clk_decl.period_ns = 10.0;
  clk_decl.period_resolved = true;
  clk_decl.waveform_ns = {0.0, 5.0};
  clk_decl.waveform_resolved = true;
  clk_decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk_src"}};
  context.constraints.clocks = {clk_decl};
  context.constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};

  // Clock tree:
  //   clk_src(0) -> [net0: heavy lateral cap] -> buf_trunk/A(1) -> buf_trunk/Y(2)
  //     -> [net1] -> buf_leaf/A(3) (heavy lateral cap on leaf branch) -> buf_leaf/Y(5) -> [net2] -> {ff_launch/CLK(6), ff_cap/CLK(7)}
  //     -> [net1] -> buf_side/A(4) -> buf_side/Y(8) -> [net3] -> ff_side/CLK(9)
  context.source_node_id = 0U;
  context.nodes = {
      MakeNode(icts::FastStaNodeKind::kSource, "clk_src", "", "clk_src", "", {}, 0.0, icts::kInvalidFastStaNetId, {0U}),
      MakeNode(icts::FastStaNodeKind::kBufferInput, "buf_trunk/A", "buf_trunk", "A", "BUF_X1", {}, 0.20, 0U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "buf_trunk/Y", "buf_trunk", "Y", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {1U}),
      MakeNode(icts::FastStaNodeKind::kBufferInput, "buf_leaf/A", "buf_leaf", "A", "BUF_X1", {}, 0.20, 1U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferInput, "buf_side/A", "buf_side", "A", "BUF_X1", {}, 0.20, 1U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "buf_leaf/Y", "buf_leaf", "Y", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {2U}),
      MakeNode(icts::FastStaNodeKind::kSink, "ff_launch/CLK", "ff_launch", "CLK", "", {}, 0.10, 2U, {}),
      MakeNode(icts::FastStaNodeKind::kSink, "ff_cap/CLK", "ff_cap", "CLK", "", {}, 0.10, 2U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "buf_side/Y", "buf_side", "Y", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {3U}),
      MakeNode(icts::FastStaNodeKind::kSink, "ff_side/CLK", "ff_side", "CLK", "", {}, 0.10, 3U, {}),
      // Data pins:
      MakeNode(icts::FastStaNodeKind::kSource, "ff_launch/Q", "ff_launch", "Q", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {}),
      MakeNode(icts::FastStaNodeKind::kSink, "ff_cap/D", "ff_cap", "D", "BUF_X1", {}, 0.05, icts::kInvalidFastStaNetId, {}),
      MakeNode(icts::FastStaNodeKind::kSource, "ff_side/Q", "ff_side", "Q", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {}),
      MakeNode(icts::FastStaNodeKind::kSink, "ff_cap/D_side", "ff_cap", "D_side", "BUF_X1", {}, 0.05, icts::kInvalidFastStaNetId, {}),
  };
  context.nodes[0].top_level = true;
  for (std::size_t id = 10U; id <= 13U; ++id) {
    context.nodes[id].domain = icts::FastStaNodeDomain::kLogic;
  }
  context.buffer_input_node_id_by_inst = {{"buf_trunk", 1U}, {"buf_leaf", 3U}, {"buf_side", 4U}};
  context.buffer_output_node_id_by_inst = {{"buf_trunk", 2U}, {"buf_leaf", 5U}, {"buf_side", 8U}};

  auto rc_root_far = MakeRcNode("clk_root@1", 0.10, 0.20, 0.30, 0.0, 1U);
  rc_root_far.driver_wire_cap_pf = 0.10;
  rc_root_far.lateral_cap_pf = 0.80;

  auto rc_mid_leaf = MakeRcNode("clk_mid@1", 0.10, 0.20, 0.30, 0.0, 3U);
  rc_mid_leaf.driver_wire_cap_pf = 0.10;
  rc_mid_leaf.lateral_cap_pf = 0.60;
  auto rc_mid_side = MakeRcNode("clk_mid@2", 0.10, 0.20, 0.30, 0.0, 4U);
  rc_mid_side.driver_wire_cap_pf = 0.10;

  context.nets = {
      MakeNet("clk_root", 0U, {1U}, 5.0,
              MakeParasitic({MakeRcNode("clk_root@0", 0.0, 0.0, 0.0, 0.0, 0U), std::move(rc_root_far)},
                            {icts::FastStaRcEdge{.from = 0U, .to = 1U, .resistance_ohm = 300.0}}, 0U)),
      MakeNet("clk_mid", 2U, {3U, 4U}, 5.0,
              MakeParasitic({MakeRcNode("clk_mid@0", 0.0, 0.0, 0.0, 0.0, 2U), std::move(rc_mid_leaf), std::move(rc_mid_side)},
                            {icts::FastStaRcEdge{.from = 0U, .to = 1U, .resistance_ohm = 300.0},
                             icts::FastStaRcEdge{.from = 0U, .to = 2U, .resistance_ohm = 50.0}},
                            0U)),
      MakeNet("clk_leaf", 5U, {6U, 7U}, 5.0,
              MakeParasitic({MakeRcNode("clk_leaf@0", 0.0, 0.0, 0.0, 0.0, 5U), MakeRcNode("clk_leaf@1", 0.02, 0.10, 0.12, 0.0, 6U),
                             MakeRcNode("clk_leaf@2", 0.02, 0.10, 0.12, 0.0, 7U)},
                            {icts::FastStaRcEdge{.from = 0U, .to = 1U, .resistance_ohm = 50.0},
                             icts::FastStaRcEdge{.from = 0U, .to = 2U, .resistance_ohm = 50.0}},
                            0U)),
      MakeNet("clk_side", 8U, {9U}, 5.0,
              MakeParasitic({MakeRcNode("clk_side@0", 0.0, 0.0, 0.0, 0.0, 8U), MakeRcNode("clk_side@1", 0.02, 0.10, 0.12, 0.0, 9U)},
                            {icts::FastStaRcEdge{.from = 0U, .to = 1U, .resistance_ohm = 50.0}}, 0U)),
  };

  auto& lg = context.editLogicGraph();
  lg.launches.push_back({.output_node_id = 10U,
                         .clock_node_id = 6U,
                         .cell_master = context.intern("BUF_X1"),
                         .clock_port = context.intern("CLK"),
                         .output_port = context.intern("Q"),
                         .clock_transition = icts::FastStaTransition::kRise});
  lg.launches.push_back({.output_node_id = 12U,
                         .clock_node_id = 9U,
                         .cell_master = context.intern("BUF_X1"),
                         .clock_port = context.intern("CLK"),
                         .output_port = context.intern("Q"),
                         .clock_transition = icts::FastStaTransition::kRise});
  lg.arcs.push_back({.from_node_id = 10U,
                     .to_node_id = 11U,
                     .cell_master = context.intern("BUF_X1"),
                     .from_port = context.intern("A"),
                     .to_port = context.intern("Y"),
                     .positive_unate = true});
  lg.arcs.push_back({.from_node_id = 12U,
                     .to_node_id = 13U,
                     .cell_master = context.intern("BUF_X1"),
                     .from_port = context.intern("A"),
                     .to_port = context.intern("Y"),
                     .positive_unate = true});
  // Tight hold requirement: clk->Q + buf (~0.21 ns) easily clears 0.12 ns with CRPR,
  // but fails badly (~-0.3 ns) if shared-trunk late-early coupling skew is NOT removed by CRPR.
  lg.checks.push_back({.data_node_id = 11U,
                       .clock_node_id = 7U,
                       .cell_master = context.intern("BUF_X1"),
                       .clock_port = context.intern("CLK"),
                       .data_port = context.intern("D"),
                       .kind = icts::FastStaTimingCheckKind::kHold,
                       .clock_transition = icts::FastStaTransition::kRise,
                       .requirement_override_ns = 0.12});
  lg.checks.push_back({.data_node_id = 13U,
                       .clock_node_id = 7U,
                       .cell_master = context.intern("BUF_X1"),
                       .clock_port = context.intern("CLK"),
                       .data_port = context.intern("D_side"),
                       .kind = icts::FastStaTimingCheckKind::kHold,
                       .clock_transition = icts::FastStaTransition::kRise,
                       .requirement_override_ns = 0.12});

  ASSERT_TRUE(icts::FastStaTiming::update(context));
  const double leaf_delta
      = context.nodes[5].side().late_timing[0].arrival_ns - context.nodes[5].side().early_timing[0].arrival_ns;
  const double trunk_delta
      = context.nodes[2].side().late_timing[0].arrival_ns - context.nodes[2].side().early_timing[0].arrival_ns;
  ASSERT_GT(trunk_delta, 0.15);
  ASSERT_GT(leaf_delta, trunk_delta + 0.10);

  const auto find_hold_rise = [&](std::string_view capture_pin) -> const icts::FastStaTimingRelationFact* {
    for (const auto& rel : context.timing_relations) {
      if (rel.check == icts::FastStaTimingCheckKind::kHold && rel.data_transition == icts::FastStaTransition::kRise
          && rel.capture_pin_name == capture_pin) {
        return &rel;
      }
    }
    return nullptr;
  };
  const auto* same_leaf_hold = find_hold_rise("ff_cap/D");
  const auto* cross_branch_hold = find_hold_rise("ff_cap/D_side");
  ASSERT_NE(same_leaf_hold, nullptr);
  ASSERT_NE(cross_branch_hold, nullptr);

  // Adjacent FFs sharing buf_leaf/Y must cancel 100% of the shared-trunk late-early coupling skew
  // up to the deepest common pin buf_leaf/Y (leaving only the sub-femtosecond DMP waveform delta on net_leaf).
  const double raw_same_skew
      = context.nodes[7].side().late_timing[0].arrival_ns - context.nodes[6].side().early_timing[0].arrival_ns;
  EXPECT_NEAR(same_leaf_hold->crpr_ns, leaf_delta, 1e-12);
  EXPECT_NEAR(same_leaf_hold->adverse_clock_skew_ns, raw_same_skew - leaf_delta, 1e-12);
  EXPECT_LT(std::abs(same_leaf_hold->adverse_clock_skew_ns), 1e-6);
  EXPECT_GT(same_leaf_hold->slack_ns, 0.05);

  // Cross-branch ff_side -> ff_cap diverges at buf_trunk/Y: cancels trunk_delta, preserves below-fork skew!
  const double raw_cross_skew
      = context.nodes[7].side().late_timing[0].arrival_ns - context.nodes[9].side().early_timing[0].arrival_ns;
  EXPECT_NEAR(cross_branch_hold->crpr_ns, trunk_delta, 1e-12);
  EXPECT_NEAR(cross_branch_hold->adverse_clock_skew_ns, raw_cross_skew - trunk_delta, 1e-12);
  EXPECT_GT(cross_branch_hold->adverse_clock_skew_ns, 0.10);

  // Verify slack_ns + adverse_clock_skew_ns preserves zero-skew slack identically with/without CRPR.
  auto no_crpr = context;
  no_crpr.crpr_mode = icts::FastStaCrprMode::kDisabled;
  ASSERT_TRUE(icts::FastStaTiming::update(no_crpr));
  const auto find_no_crpr = [&](std::string_view capture_pin) -> const icts::FastStaTimingRelationFact* {
    for (const auto& rel : no_crpr.timing_relations) {
      if (rel.check == icts::FastStaTimingCheckKind::kHold && rel.data_transition == icts::FastStaTransition::kRise
          && rel.capture_pin_name == capture_pin) {
        return &rel;
      }
    }
    return nullptr;
  };
  const auto* raw_same = find_no_crpr("ff_cap/D");
  ASSERT_NE(raw_same, nullptr);
  EXPECT_DOUBLE_EQ(raw_same->crpr_ns, 0.0);
  EXPECT_NEAR(same_leaf_hold->slack_ns + same_leaf_hold->adverse_clock_skew_ns, raw_same->slack_ns + raw_same->adverse_clock_skew_ns, 1e-12);

  // Verify compact stored_checks publication materializes CRPR bit-exact with dense timing_relations.
  auto compact = context;
  ASSERT_TRUE(icts::FastStaTiming::update(compact, true));
  auto compact_analysis = icts::fast_sta::AnalyzeLogic(compact, {}, {}, true);
  ASSERT_TRUE(compact_analysis.complete()) << compact_analysis.diagnostic;
  icts::fast_sta::PrepareLogicPublication(std::move(compact_analysis)).apply(compact);
  const auto materialized = compact.materializeTimingRelations();
  ASSERT_EQ(materialized.size(), context.timing_relations.size());
  for (std::size_t i = 0U; i < materialized.size(); ++i) {
    EXPECT_EQ(materialized[i].relation_id, context.timing_relations[i].relation_id);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(materialized[i].slack_ns), std::bit_cast<std::uint64_t>(context.timing_relations[i].slack_ns));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(materialized[i].adverse_clock_skew_ns),
              std::bit_cast<std::uint64_t>(context.timing_relations[i].adverse_clock_skew_ns));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(materialized[i].crpr_ns), std::bit_cast<std::uint64_t>(context.timing_relations[i].crpr_ns));
  }
}

TEST(FastSTATest, ReconvergentDataPathPreventsFalseHoldMaskingUnderCrpr)
{
  icts::FastStaContext context;
  context.clock_name = "clk";
  context.clock_net_name = "clk_root";
  context.clock_period_ns = 10.0;
  context.root_input_slew_ns = 0.05;
  context.propagate_all_clocks = true;

  auto buf = MakeCell("BUF_X1", 0.20, 1.5, 0.01);
  buf.timing_arcs.push_back(buf.timing_arc);
  auto launch_arc = buf.timing_arc;
  launch_arc.from_port = "CLK";
  launch_arc.to_port = "Q";
  launch_arc.edge_triggered = true;
  launch_arc.trigger_transition = icts::FastStaTransition::kRise;
  buf.timing_arcs.push_back(std::move(launch_arc));
  context.liberty_cell_by_master["BUF_X1"] = std::move(buf);

  auto slow_buf = MakeCell("BUF_SLOW", 0.20, 1.5, 0.01);
  slow_buf.timing_arc.delay_tables = {MakeTable(icts::FastStaLibertyTableKind::kCellDelay, 0.14),
                                      MakeTable(icts::FastStaLibertyTableKind::kCellDelay, 0.14, icts::FastStaTransition::kFall)};
  slow_buf.timing_arcs.push_back(slow_buf.timing_arc);
  context.liberty_cell_by_master["BUF_SLOW"] = std::move(slow_buf);

  auto or2 = MakeCell("OR2_X1", 0.10, 2.0, 0.01);
  auto arc_a = or2.timing_arc;
  arc_a.from_port = "A";
  arc_a.to_port = "Y";
  auto arc_b = or2.timing_arc;
  arc_b.from_port = "B";
  arc_b.to_port = "Y";
  or2.timing_arcs = {arc_a, arc_b};
  context.liberty_cell_by_master["OR2_X1"] = std::move(or2);

  icts::SdcClockDecl clk_decl;
  clk_decl.kind = icts::SdcClockDecl::Kind::kPrimary;
  clk_decl.clock_name = "clk";
  clk_decl.period_ns = 10.0;
  clk_decl.period_resolved = true;
  clk_decl.waveform_ns = {0.0, 5.0};
  clk_decl.waveform_resolved = true;
  clk_decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk_src"}};
  context.constraints.clocks = {clk_decl};
  context.constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};

  // Clock tree:
  //   clk_src(0) -> [net0] -> {buf_shared/A(1) [heavy lateral_cap=1.0 pF!], buf_other/A(2)}
  //   buf_shared/Y(3) -> [net1] -> {ff_same/CLK(4), ff_cap/CLK(5)}
  //   buf_other/Y(6)  -> [net2] -> ff_other/CLK(7)
  // Data cone reconverging at OR2 -> ff_cap/D:
  //   ff_same/Q(8)  -> OR2/A(10) -> OR2/Y(12)  (faster early arrival than ff_other by ~0.04 ns, high CRPR with ff_cap!)
  //   ff_other/Q(9) -> delay_buf(11) -> OR2/B(13) -> OR2/Y(12)  (slightly later early arrival, ZERO CRPR with ff_cap!)
  context.source_node_id = 0U;
  context.nodes = {
      MakeNode(icts::FastStaNodeKind::kSource, "clk_src", "", "clk_src", "", {}, 0.0, icts::kInvalidFastStaNetId, {0U}),
      MakeNode(icts::FastStaNodeKind::kBufferInput, "buf_shared/A", "buf_shared", "A", "BUF_X1", {}, 0.20, 0U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferInput, "buf_other/A", "buf_other", "A", "BUF_X1", {}, 0.20, 0U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "buf_shared/Y", "buf_shared", "Y", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {1U}),
      MakeNode(icts::FastStaNodeKind::kSink, "ff_same/CLK", "ff_same", "CLK", "", {}, 0.10, 1U, {}),
      MakeNode(icts::FastStaNodeKind::kSink, "ff_cap/CLK", "ff_cap", "CLK", "", {}, 0.10, 1U, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "buf_other/Y", "buf_other", "Y", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {2U}),
      MakeNode(icts::FastStaNodeKind::kSink, "ff_other/CLK", "ff_other", "CLK", "", {}, 0.10, 2U, {}),
      // Logic nodes:
      MakeNode(icts::FastStaNodeKind::kSource, "ff_same/Q", "ff_same", "Q", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {}),
      MakeNode(icts::FastStaNodeKind::kSource, "ff_other/Q", "ff_other", "Q", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "dly_same/Y", "dly_same", "Y", "BUF_X1", {}, 0.0, icts::kInvalidFastStaNetId, {}),
      MakeNode(icts::FastStaNodeKind::kBufferOutput, "dly_other/Y", "dly_other", "Y", "BUF_SLOW", {}, 0.0, icts::kInvalidFastStaNetId, {}),
      MakeNode(icts::FastStaNodeKind::kSink, "or2/Y", "or2", "Y", "OR2_X1", {}, 0.05, icts::kInvalidFastStaNetId, {}),
  };
  context.nodes[0].top_level = true;
  for (std::size_t id = 8U; id <= 12U; ++id) {
    context.nodes[id].domain = icts::FastStaNodeDomain::kLogic;
  }
  context.buffer_input_node_id_by_inst = {{"buf_shared", 1U}, {"buf_other", 2U}};
  context.buffer_output_node_id_by_inst = {{"buf_shared", 3U}, {"buf_other", 6U}};

  auto rc_shared_a = MakeRcNode("clk_root@1", 0.05, 0.20, 0.25, 0.0, 1U);
  rc_shared_a.driver_wire_cap_pf = 0.05;
  rc_shared_a.lateral_cap_pf = 1.00;
  auto rc_other_a = MakeRcNode("clk_root@2", 0.05, 0.20, 0.25, 0.0, 2U);
  rc_other_a.driver_wire_cap_pf = 0.05;

  context.nets = {
      MakeNet("clk_root", 0U, {1U, 2U}, 5.0,
              MakeParasitic({MakeRcNode("clk_root@0", 0.0, 0.0, 0.0, 0.0, 0U), std::move(rc_shared_a), std::move(rc_other_a)},
                            {icts::FastStaRcEdge{.from = 0U, .to = 1U, .resistance_ohm = 300.0},
                             icts::FastStaRcEdge{.from = 0U, .to = 2U, .resistance_ohm = 300.0}},
                            0U)),
      MakeNet("clk_shared", 3U, {4U, 5U}, 5.0,
              MakeParasitic({MakeRcNode("clk_shared@0", 0.0, 0.0, 0.0, 0.0, 3U), MakeRcNode("clk_shared@1", 0.02, 0.10, 0.12, 0.0, 4U),
                             MakeRcNode("clk_shared@2", 0.02, 0.10, 0.12, 0.0, 5U)},
                            {icts::FastStaRcEdge{.from = 0U, .to = 1U, .resistance_ohm = 50.0},
                             icts::FastStaRcEdge{.from = 0U, .to = 2U, .resistance_ohm = 50.0}},
                            0U)),
      MakeNet("clk_other", 6U, {7U}, 5.0,
              MakeParasitic({MakeRcNode("clk_other@0", 0.0, 0.0, 0.0, 0.0, 6U), MakeRcNode("clk_other@1", 0.02, 0.10, 0.12, 0.0, 7U)},
                            {icts::FastStaRcEdge{.from = 0U, .to = 1U, .resistance_ohm = 50.0}}, 0U)),
  };

  auto& lg = context.editLogicGraph();
  lg.launches.push_back({.output_node_id = 8U,
                         .clock_node_id = 4U,
                         .cell_master = context.intern("BUF_X1"),
                         .clock_port = context.intern("CLK"),
                         .output_port = context.intern("Q"),
                         .clock_transition = icts::FastStaTransition::kRise});
  lg.launches.push_back({.output_node_id = 9U,
                         .clock_node_id = 7U,
                         .cell_master = context.intern("BUF_X1"),
                         .clock_port = context.intern("CLK"),
                         .output_port = context.intern("Q"),
                         .clock_transition = icts::FastStaTransition::kRise});
  lg.arcs.push_back({.from_node_id = 8U,
                     .to_node_id = 10U,
                     .cell_master = context.intern("BUF_X1"),
                     .from_port = context.intern("A"),
                     .to_port = context.intern("Y"),
                     .positive_unate = true});
  lg.arcs.push_back({.from_node_id = 9U,
                     .to_node_id = 11U,
                     .cell_master = context.intern("BUF_SLOW"),
                     .from_port = context.intern("A"),
                     .to_port = context.intern("Y"),
                     .positive_unate = true});
  lg.arcs.push_back({.from_node_id = 10U,
                     .to_node_id = 12U,
                     .cell_master = context.intern("OR2_X1"),
                     .from_port = context.intern("A"),
                     .to_port = context.intern("Y"),
                     .positive_unate = true});
  lg.arcs.push_back({.from_node_id = 11U,
                     .to_node_id = 12U,
                     .cell_master = context.intern("OR2_X1"),
                     .from_port = context.intern("B"),
                     .to_port = context.intern("Y"),
                     .positive_unate = true});
  // Hold requirement = 0.25 ns:
  //   ff_same path: data delay ~0.31 ns, early skew = 0 (after ~0.30 ns CRPR) -> positive hold slack (~+0.06 ns)!
  //   ff_other path: data delay ~0.35 ns, ZERO CRPR, late(ff_cap/CLK) - early(ff_other/CLK) ~0.30 ns -> REAL hold violation (~-0.20 ns)!
  lg.checks.push_back({.data_node_id = 12U,
                       .clock_node_id = 5U,
                       .cell_master = context.intern("BUF_X1"),
                       .clock_port = context.intern("CLK"),
                       .data_port = context.intern("D"),
                       .kind = icts::FastStaTimingCheckKind::kHold,
                       .clock_transition = icts::FastStaTransition::kRise,
                       .requirement_override_ns = 0.25});

  ASSERT_TRUE(icts::FastStaTiming::update(context));
  const double shared_crpr
      = context.nodes[3].side().late_timing[0].arrival_ns - context.nodes[3].side().early_timing[0].arrival_ns;
  ASSERT_GT(shared_crpr, 0.20);
  // First check that ff_same won early arrival at or2/Y (making naive CRPR mask ff_other's violation!).
  const auto early_at_ep = context.nodeTiming(12U, true)[0];
  ASSERT_EQ(early_at_ep.launch_clock_node_id, 4U);

  // CRPR MUST clear ff_same's hold path (positive slack)...
  const icts::FastStaTimingRelationFact* same_rel = nullptr;
  const icts::FastStaTimingRelationFact* other_rel = nullptr;
  for (const auto& rel : context.timing_relations) {
    if (rel.check == icts::FastStaTimingCheckKind::kHold && rel.data_transition == icts::FastStaTransition::kRise) {
      if (rel.launch_clock_node_id == 4U) {
        same_rel = &rel;
      } else if (rel.launch_clock_node_id == 7U) {
        other_rel = &rel;
      }
    }
  }
  ASSERT_NE(same_rel, nullptr);
  EXPECT_GT(same_rel->slack_ns, 0.0);
  EXPECT_NEAR(same_rel->crpr_ns, shared_crpr, 1e-12);
  // ...AND MUST NOT mask ff_other's real hold violation!
  ASSERT_NE(other_rel, nullptr);
  EXPECT_DOUBLE_EQ(other_rel->crpr_ns, 0.0);
  EXPECT_LT(other_rel->slack_ns, -0.05);
  EXPECT_EQ(context.timing_summary.hold_violation_count, 1U);
  EXPECT_LT(context.timing_summary.hold_wns_ns, -0.05);

  // Verify compact stored_checks publication ALSO prevents false hold masking and matches dense bit-for-bit.
  auto compact = context;
  ASSERT_TRUE(icts::FastStaTiming::update(compact, true));
  auto compact_analysis = icts::fast_sta::AnalyzeLogic(compact, {}, {}, true);
  ASSERT_TRUE(compact_analysis.complete()) << compact_analysis.diagnostic;
  icts::FastStaTimingSummary compact_summary;
  icts::fast_sta::FillLogicSummary(compact, compact_analysis, compact_summary);
  icts::fast_sta::PrepareLogicPublication(std::move(compact_analysis)).apply(compact);
  EXPECT_EQ(compact_summary.hold_violation_count, 1U);
  EXPECT_DOUBLE_EQ(compact_summary.hold_wns_ns, context.timing_summary.hold_wns_ns);
  const auto materialized = compact.materializeTimingRelations();
  ASSERT_EQ(materialized.size(), context.timing_relations.size());
  for (std::size_t i = 0U; i < materialized.size(); ++i) {
    EXPECT_EQ(materialized[i].relation_id, context.timing_relations[i].relation_id);
    EXPECT_EQ(std::bit_cast<std::uint64_t>(materialized[i].slack_ns), std::bit_cast<std::uint64_t>(context.timing_relations[i].slack_ns));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(materialized[i].crpr_ns), std::bit_cast<std::uint64_t>(context.timing_relations[i].crpr_ns));
  }

  // Verify FastStaGateBatch tracks un-CRPR'd raw slack (side 0) and CRPR-corrected slack (side 1) without double-counting.
  icts::FastStaGateBatch batch;
  batch.begin(icts::FastStaGateBatch::Phase::kInput, context.nodes.size());
  icts::FastStaClockPathCapture capture{.clock_name = "clk", .limits = {}, .batch = &batch};
  auto batch_in = icts::fast_sta::AnalyzeLogic(context, {}, std::span{&capture, 1U});
  ASSERT_TRUE(batch_in.complete()) << batch_in.diagnostic;
  batch.begin(icts::FastStaGateBatch::Phase::kReference, context.nodes.size());
  auto batch_ref = icts::fast_sta::AnalyzeLogic(context, {}, std::span{&capture, 1U});
  ASSERT_TRUE(batch_ref.complete()) << batch_ref.diagnostic;
  ASSERT_EQ(batch.groups.size(), 1U);
  const auto& group_state = batch.groups.begin()->second;
  // Side 0 (raw) is ff_same's un-CRPR'd slack (~-0.1157 ns); side 1 (corrected) is ff_other's true CRPR slack (NOT double-counted!).
  EXPECT_NEAR(group_state.original[0].worst, same_rel->slack_ns - same_rel->crpr_ns, 1e-12);
  EXPECT_NEAR(group_state.original[1].worst, other_rel->slack_ns, 1e-12);
}

}  // namespace
}  // namespace icts_test
