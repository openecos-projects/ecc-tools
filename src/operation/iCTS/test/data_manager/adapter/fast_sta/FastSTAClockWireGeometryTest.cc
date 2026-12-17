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
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTAClockWire.hh"
#include "FastSTAParasitics.hh"
#include "IdbLayer.h"
#include "IdbLayout.h"
#include "IdbUnits.h"
#include "gtest/gtest.h"
#include "io/Wrapper.hh"
#include "state/FastSTAClockState.hh"

namespace icts {
namespace {
auto capacitanceTechnology() -> ClockWireTechnology
{
  ClockWireTechnology technology;
  technology.dbu_per_um = 1;
  technology.layers.resize(1);
  technology.layers[0].area_capacitance_pf_per_um2 = 1;
  technology.layers[0].edge_capacitance_pf_per_um = 1;
  return technology;
}

auto emptyParasitic(std::size_t edges) -> FastStaNetParasitic
{
  FastStaNetParasitic result;
  result.rc_nodes.resize(2 * edges);
  for (std::size_t i = 0; i < edges; ++i) {
    result.rc_edges.push_back({.from = 2 * i, .to = 2 * i + 1});
  }
  return result;
}

TEST(ClockWireGeometry, RemoteMetalCapIsUnchangedWhenOtherOwnersOverlap)
{
  auto parasitic = emptyParasitic(3);
  const std::vector<ClockWireMetal> metal{{0, 0, {0, 0, 4, 4}}, {1, 0, {0, 0, 4, 4}}, {2, 0, {10, 0, 14, 4}}};
  ASSERT_TRUE(FastStaClockWire::assignMetalCapacitance(capacitanceTechnology(), metal, parasitic));
  EXPECT_DOUBLE_EQ(parasitic.rc_edges[0].capacitance_pf, 6);
  EXPECT_DOUBLE_EQ(parasitic.rc_edges[1].capacitance_pf, 6);
  // An isolated physical 2x2 square has area 4 + perimeter 8, regardless of a
  // disconnected overlap elsewhere on the same layer/net.
  EXPECT_DOUBLE_EQ(parasitic.rc_edges[2].capacitance_pf, 12);
}

TEST(ClockWireGeometry, OwnerDuplicatesAndInputOrderingDoNotCreateCapacitance)
{
  std::vector<ClockWireMetal> metal{{0, 0, {0, 0, 4, 4}}, {0, 0, {0, 0, 4, 4}}, {1, 0, {0, 0, 4, 4}}};
  auto a = emptyParasitic(2);
  ASSERT_TRUE(FastStaClockWire::assignMetalCapacitance(capacitanceTechnology(), metal, a));
  std::ranges::reverse(metal);
  auto b = emptyParasitic(2);
  ASSERT_TRUE(FastStaClockWire::assignMetalCapacitance(capacitanceTechnology(), metal, b));
  EXPECT_DOUBLE_EQ(a.rc_edges[0].capacitance_pf, 6);
  EXPECT_DOUBLE_EQ(a.rc_edges[1].capacitance_pf, 6);
  for (std::size_t i = 0; i < 2; ++i)
    EXPECT_DOUBLE_EQ(a.rc_edges[i].capacitance_pf, b.rc_edges[i].capacitance_pf);
}

TEST(ClockWireGeometry, TouchingPiecesExcludeTheirInternalBoundary)
{
  auto parasitic = emptyParasitic(2);
  ASSERT_TRUE(FastStaClockWire::assignMetalCapacitance(capacitanceTechnology(), {{0, 0, {0, 0, 4, 4}}, {1, 0, {4, 0, 8, 4}}}, parasitic));
  EXPECT_DOUBLE_EQ(parasitic.rc_edges[0].capacitance_pf, 10);
  EXPECT_DOUBLE_EQ(parasitic.rc_edges[1].capacitance_pf, 10);
}

TEST(ClockWireGeometry, HoleBoundaryAndAreaAreBothConserved)
{
  auto parasitic = emptyParasitic(4);
  const std::vector<ClockWireMetal> ring{{0, 0, {0, 0, 8, 2}}, {1, 0, {0, 6, 8, 8}}, {2, 0, {0, 2, 2, 6}}, {3, 0, {6, 2, 8, 6}}};
  ASSERT_TRUE(FastStaClockWire::assignMetalCapacitance(capacitanceTechnology(), ring, parasitic));
  const auto total = std::accumulate(parasitic.rc_edges.begin(), parasitic.rc_edges.end(), 0.0,
                                     [](double sum, const auto& edge) -> double { return sum + edge.capacitance_pf; });
  EXPECT_DOUBLE_EQ(total, 36);  // Physical area 12, outer+inner perimeter 24.
}

TEST(ClockWireGeometry, MissingTracksRemainUnavailableAndDeclaredCountIsRespected)
{
  ClockWireLayer layer;
  EXPECT_FALSE(FastStaClockWire::nearestTrack(layer, true, 200, -1000, 1000));
  layer.tracks.push_back({true, 100, 200, 3});
  EXPECT_EQ(FastStaClockWire::nearestTrack(layer, true, 200, -1000, 1000), 100);
  EXPECT_EQ(FastStaClockWire::nearestTrack(layer, true, -100, -1000, 1000), 100);
  EXPECT_FALSE(FastStaClockWire::nearestTrack(layer, true, 700, 600, 800));
  layer.tracks[0].count.reset();
  EXPECT_EQ(FastStaClockWire::nearestTrack(layer, true, -100, -1000, 1000), -100);
}

TEST(ClockWireGeometry, MissingUnconfiguredLayerRcCanonicalizesAffineSegments)
{
  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  for (const auto* name : {"M1", "M2", "M3", "M4", "M5"}) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(name, "ROUTING"));
    ASSERT_NE(layer, nullptr);
    layer->set_width(100);
    if (std::string_view(name) == "M4" || std::string_view(name) == "M5") {
      layer->set_resistance(0.1);
      layer->set_capacitance(0.001);
      layer->set_edge_capacitance(0.0);
    }
    layout.get_layers()->add_routing_layer(layer);
  }

  Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  FastStaContext context;
  context.wrapper = &wrapper;
  context.dbu_per_um = 1000;
  context.routing_layer = 4;
  context.clock_layers = {4U, 5U};
  ASSERT_FALSE(wrapper.queryClockWireTechnology(4, context.clock_layers).has_value());
  ASSERT_FALSE(FastStaClockWire::prepareTechnology(context).has_value());
  ASSERT_FALSE(context.clock_wire_technology);

  context.nodes.resize(5);
  context.nodes[0].location = {0, 1000};
  context.nodes[1].location = {2000, 1000};
  context.nodes[2].location = {1000, 0};
  context.nodes[3].location = context.nodes[2].location;
  context.nodes[4].location = {3000, 2000};
  FastStaNet net;
  net.setName("clock");
  net.domain = FastStaNetDomain::kClock;
  net.setDriver(0U);
  net.mutableLoads() = {1U, 2U, 3U, 4U};
  context.nets.push_back(std::move(net));
  const std::vector<FastStaRcSegment> segments{
      {.begin = {0, 1000}, .end = {2000, 1000}},    {.begin = {2000, 1000}, .end = {0, 1000}},    {.begin = {500, 1000}, .end = {1500, 1000}},
      {.begin = {1000, 0}, .end = {1000, 2000}},    {.begin = {0, 1000}, .end = {0, 2000}},       {.begin = {0, 2000}, .end = {1000, 2000}},
      {.begin = {2000, 1000}, .end = {3000, 2000}}, {.begin = {2000, 1000}, .end = {2000, 1200}},
  };
  ASSERT_TRUE(FastStaParasitics::buildNetParasiticFromSegments(context, 0U, segments)) << context.timing_summary.fallback_reason;
  const auto& rc = context.nets.front().parasitic();
  ASSERT_FALSE(rc.rc_nodes.empty());
  EXPECT_EQ(rc.rc_edges.size(), rc.rc_nodes.size() - 1);
  EXPECT_EQ(rc.rc_nodes.at(rc.rootRcNodeId()).terminal_node_id, 0U);
  const auto terminal = std::ranges::find_if(rc.rc_nodes, [](const auto& node) -> bool { return node.terminal_node_id == 2U; });
  ASSERT_NE(terminal, rc.rc_nodes.end());
  EXPECT_EQ(terminal->details().terminals, (std::vector<FastStaNodeId>{2U, 3U}));

  // The orthogonal branches span 3 um in union and the diagonal is 2 um.
  // The loop and open stub add no RC to the terminal tree.
  double resistance = 0.0;
  double edge_cap = 0.0;
  for (const auto& edge : rc.rc_edges) {
    resistance += edge.resistance_ohm;
    edge_cap += edge.capacitance_pf;
  }
  double node_cap = 0.0;
  for (const auto& node : rc.rc_nodes)
    node_cap += node.wire_cap_pf;
  const auto expected = wrapper.queryRequiredClockTimingWireCapacitanceProfile(4, 5.0, std::nullopt);
  EXPECT_NEAR(resistance, wrapper.queryRequiredWireResistance(4, 5.0, std::nullopt), 1e-12);
  EXPECT_NEAR(edge_cap, expected.total_cap_pf, 1e-12);
  EXPECT_NEAR(node_cap, edge_cap, 1e-12);
}

auto layeringTechnology() -> ClockWireTechnology
{
  ClockWireTechnology technology;
  technology.dbu_per_um = 1;
  technology.horizontal_layer = 1;
  technology.vertical_layer = 0;
  technology.layers.resize(2);
  for (std::size_t i = 0; i < 2; ++i) {
    auto& layer = technology.layers[i];
    layer.id = static_cast<int32_t>(i);
    layer.name = std::to_string(i);
    layer.horizontal = i == 1;
    layer.width_dbu = 1;
    layer.sheet_resistance_ohm = 1;
    layer.tracks = {{true, 0, 1, std::nullopt}, {false, 0, 1, std::nullopt}};
  }
  technology.vias.emplace_back(ClockWireVia{.name = "via", .resistance_ohm = 2, .bottom_metal = {}, .top_metal = {}});
  return technology;
}

TEST(ClockWireGeometry, CollinearSubdivisionDoesNotTurnLongRunIntoShortJogs)
{
  std::vector<ClockWireSite> whole{{"a", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"b", {3, 0}, {}, {{1, 0, {3, 0}}}, {}}};
  std::vector<ClockWireLeg> one{{0, 1, 1, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::assignLayers(layeringTechnology(), whole, one, std::nullopt));
  EXPECT_EQ(one[0].layer, 1U);
  std::vector<ClockWireSite> split{
      {"a", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"x", {1, 0}, {}, {}, {}}, {"y", {2, 0}, {}, {}, {}}, {"b", {3, 0}, {}, {{1, 0, {3, 0}}}, {}}};
  std::vector<ClockWireLeg> pieces{{0, 1, 1, false, {}, {}}, {1, 2, 1, false, {}, {}}, {2, 3, 1, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::assignLayers(layeringTechnology(), split, pieces, std::nullopt));
  for (const auto& wire : pieces)
    EXPECT_EQ(wire.layer, one[0].layer);
  EXPECT_EQ(whole.front().layers, split.front().layers);
  EXPECT_EQ(whole.back().layers, split.back().layers);
}

TEST(ClockWireGeometry, FailedLayeringDoesNotPublishWireAssignments)
{
  auto technology = layeringTechnology();
  technology.vias.clear();
  std::vector<ClockWireSite> sites{{"a", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"b", {3, 0}, {}, {{1, 0, {3, 0}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  EXPECT_TRUE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt));
  EXPECT_EQ(wires[0].layer, 1U);
}

TEST(ClockWireGeometry, PinTapReusesExistingMetalAndPrunesTheObsoleteTerminalStub)
{
  for (const auto x : {2, 10}) {
    FastStaContext context;
    context.nodes.resize(2);
    context.nodes[0].setName("source");
    context.nodes[1].setName("sink");
    std::vector<ClockWireSite> sites{{"a", {0, 0}, {}, {{0, 1, {x, 0}}}, {}}, {"b", {10, 0}, {}, {{1, 1, {10, 0}}}, {}}};
    std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
    ASSERT_FALSE(FastStaClockWire::attachPinAccess(context, layeringTechnology(), sites, wires));
    EXPECT_EQ(sites.size(), x == 10 ? 1U : 2U);
    EXPECT_EQ(wires.size(), x == 10 ? 0U : 1U);
    int64_t length = 0;
    std::size_t terminals = 0;
    for (const auto& wire : wires)
      length += std::abs(sites[wire.from].point.x_dbu - sites[wire.to].point.x_dbu);
    for (const auto& site : sites)
      terminals += site.terminals.size();
    EXPECT_EQ(length, 10 - x);
    EXPECT_EQ(terminals, 2U);
    ASSERT_FALSE(FastStaClockWire::assignLayers(layeringTechnology(), sites, wires, std::nullopt));
  }
}

TEST(ClockWireGeometry, FixedMetalIndexDistinguishesLayerNetAndTouchingConductors)
{
  const auto index = ClockWirePhysicalIndex::create({{"pin", "own", {0, {0, 0, 2, 2}}, ""}, {"other", "foreign", {1, {0, 0, 2, 2}}, ""}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  EXPECT_FALSE(index->overlaps(0, {0, 0, 4, 4}, "own"));
  EXPECT_TRUE(index->overlaps(1, {0, 0, 4, 4}, "own"));
  EXPECT_TRUE(index->overlaps(1, {4, 1, 6, 3}, "own"));
  EXPECT_FALSE(index->overlaps(1, {5, 1, 7, 3}, "own"));
  EXPECT_FALSE(index->overlaps(2, {0, 0, 4, 4}, "own"));
  EXPECT_FALSE(ClockWirePhysicalIndex::create({{"invalid", "foreign", {0, {0, 0, 0, 2}}, ""}}));
}

auto physicalTechnology() -> ClockWireTechnology
{
  auto technology = layeringTechnology();
  for (auto& layer : technology.layers)
    layer.sheet_resistance_ohm = 0.1;
  auto& via = technology.vias.at(0);
  if (via.has_value()) {
    via->bottom_metal = {{-1, -1, 1, 1}};
    via->top_metal = {{-1, -1, 1, 1}};
  }
  return technology;
}

TEST(ClockWireGeometry, ElectricallyCheaperShortJogCannotShortAnotherPin)
{
  const auto technology = physicalTechnology();
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {8, -2, 12, 2}}, ""}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {20, 0}, {}, {{1, 0, {20, 0}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  auto unconstrained = wires;
  auto old_sites = sites;
  ASSERT_FALSE(FastStaClockWire::assignLayers(technology, old_sites, unconstrained, std::nullopt));
  EXPECT_EQ(unconstrained[0].layer, 0U);
  ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_FALSE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt));
  EXPECT_EQ(wires[0].layer, 1U);
  EXPECT_EQ(sites[0].layers.size(), 2U);
  EXPECT_EQ(sites[1].layers.size(), 2U);
}

TEST(ClockWireGeometry, BlockedPreferredTrackRetainsAClearAlternateLayerPath)
{
  const auto technology = physicalTechnology();
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {-2, -2, 2, 60}}, ""}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 1, {0, 0}}}, {}}, {"sink", {0, 100}, {}, {{1, 1, {0, 100}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 0, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_FALSE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt));
  EXPECT_EQ(wires[0].layer, 1U);
}

TEST(ClockWireGeometry, ViaEnclosureIsCheckedBeyondTheWireFootprint)
{
  const auto technology = physicalTechnology();
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {-2, -2, -1, 2}}, ""}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 1, {0, 0}}}, {}}, {"sink", {20, 0}, {}, {{1, 0, {20, 0}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt));
  EXPECT_FALSE(wires[0].blocked_layers.contains(0));
  EXPECT_TRUE(sites[0].blocked_vias.contains(0));
  EXPECT_FALSE(sites[1].blocked_vias.contains(0));
}

TEST(ClockWireGeometry, FailedPhysicalPreparationDoesNotPublishPartialConstraints)
{
  const auto index = ClockWirePhysicalIndex::create({});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {}, {}}, {"sink", {20, 0}, {}, {}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  wires[0].blocked_layers = {4};
  sites[0].blocked_vias = {3};
  EXPECT_TRUE(FastStaClockWire::constrainPhysicalMetal(physicalTechnology(), *index, "clock", sites, wires, std::nan("")));
  EXPECT_EQ(wires[0].blocked_layers, std::set<std::size_t>{4});
  EXPECT_EQ(sites[0].blocked_vias, std::set<std::size_t>{3});
}

TEST(ClockWireGeometry, BlockedTerminalViaEscapesBeforeTheLongPreferredRun)
{
  const auto technology = physicalTechnology();
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {-2, -2, -1, 2}}, "fixed_cell"}});
  if (!index.has_value()) {
    FAIL() << "Expected a valid fixed physical-metal index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {100, 0}, {}, {{1, 0, {100, 0}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  auto blocked_sites = sites;
  auto blocked_wires = wires;
  ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", blocked_sites, blocked_wires, std::nullopt));
  ASSERT_TRUE(FastStaClockWire::assignLayers(technology, blocked_sites, blocked_wires, std::nullopt));
  ASSERT_FALSE(FastStaClockWire::assignPhysicalLayers(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_EQ(sites.size(), 3U);
  ASSERT_EQ(wires.size(), 2U);
  EXPECT_EQ(sites[0].point.x_dbu, 0);
  EXPECT_EQ(sites[1].point.x_dbu, 100);
  EXPECT_EQ(sites[0].layers, std::set<std::size_t>{0});
  EXPECT_EQ(sites[2].layers, (std::set<std::size_t>{0, 1}));
  int64_t length = 0;
  for (const auto& wire : wires) {
    const auto a = sites[wire.from].point, b = sites[wire.to].point;
    length += std::abs(a.x_dbu - b.x_dbu);
    EXPECT_FALSE(
        index->overlaps(technology.layers[wire.layer].id, {2LL * std::min(a.x_dbu, b.x_dbu) - 1, -1, 2LL * std::max(a.x_dbu, b.x_dbu) + 1, 1}, "clock"));
    if (wire.layer == 0) {
      EXPECT_LE(0.1 * std::abs(a.x_dbu - b.x_dbu), 2.0);
    }
  }
  EXPECT_EQ(length, 100);
}

TEST(ClockWireGeometry, UnreachableViaEscapePreservesTheEntireInputGeometry)
{
  auto technology = physicalTechnology();
  auto& via = technology.vias.at(0);
  if (!via.has_value()) {
    FAIL() << "Expected the fixture's physical via.";
  }
  via->resistance_ohm = 0.01;
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {-2, -2, -1, 2}}, "fixed_cell"}});
  if (!index.has_value()) {
    FAIL() << "Expected a valid fixed physical-metal index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {100, 0}, {}, {{1, 0, {100, 0}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  EXPECT_TRUE(FastStaClockWire::assignPhysicalLayers(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_EQ(sites.size(), 2U);
  ASSERT_EQ(wires.size(), 1U);
  EXPECT_TRUE(sites[0].layers.empty());
  EXPECT_TRUE(sites[0].blocked_vias.empty());
  EXPECT_TRUE(wires[0].blocked_layers.empty());
  EXPECT_EQ(wires[0].from, 0U);
  EXPECT_EQ(wires[0].to, 1U);
  EXPECT_EQ(wires[0].layer, 1U);
}

TEST(ClockWireGeometry, AdjacentTrackDetourAvoidsPayingAnUnnecessaryLayerTransition)
{
  const auto technology = physicalTechnology();
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {-2, 40, 2, 60}}, ""}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {0, 100}, {}, {{1, 0, {0, 100}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 0, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_TRUE(wires[0].layer_paths.contains(0));
  ASSERT_FALSE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt));
  EXPECT_EQ(wires[0].layer, 0U);
  EXPECT_EQ(sites[0].layers, std::set<std::size_t>{0});
  EXPECT_EQ(sites[1].layers, std::set<std::size_t>{0});
  ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));
  EXPECT_EQ(wires.size(), 3U);
  EXPECT_EQ(sites.size(), 4U);
  int64_t length = 0;
  for (const auto& wire : wires) {
    const auto a = sites[wire.from].point, b = sites[wire.to].point;
    const int64_t dx = std::abs(a.x_dbu - b.x_dbu), dy = std::abs(a.y_dbu - b.y_dbu);
    length += dx + dy;
    EXPECT_EQ(wire.layer, 0U);
    EXPECT_FALSE(index->overlaps(0,
                                 {2LL * std::min(a.x_dbu, b.x_dbu) - 1, 2LL * std::min(a.y_dbu, b.y_dbu) - 1, 2LL * std::max(a.x_dbu, b.x_dbu) + 1,
                                  2LL * std::max(a.y_dbu, b.y_dbu) + 1},
                                 "clock"));
  }
  EXPECT_EQ(length, 106);
}

TEST(ClockWireGeometry, DetourLengthIsIncludedInTheShortJogBudget)
{
  auto technology = physicalTechnology();
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {8, -2, 12, 2}}, ""}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  // Straight wire R is 2 ohm; the clear same-layer detour is 2.6 ohm.
  // A 2.4-ohm transition budget must not use the obsolete straight length.
  auto& via = technology.vias.at(0);
  if (!via.has_value()) {
    FAIL() << "Expected fixture via.";
  }
  via->resistance_ohm = 2.4;
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {20, 0}, {}, {{1, 0, {20, 0}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_TRUE(wires[0].layer_paths.contains(0));
  ASSERT_FALSE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt));
  EXPECT_EQ(wires[0].layer, 1U);
}

TEST(ClockWireGeometry, VirtualJunctionMovesOffForeignPinWhilePhysicalTerminalsStayFixed)
{
  auto technology = physicalTechnology();
  for (auto& layer : technology.layers)
    layer.sheet_resistance_ohm = 0.01;
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {-2, -2, 2, 2}}, ""}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"junction", {0, 0}, {}, {}, {}},
                                   {"left", {-20, 0}, {}, {{0, 0, {-20, 0}}}, {}},
                                   {"right", {20, 0}, {}, {{1, 0, {20, 0}}}, {}},
                                   {"bottom", {0, -40}, {}, {{2, 0, {0, -40}}}, {}}};
  std::vector<ClockWireLeg> wires{{1, 0, 1, false, {}, {}}, {0, 2, 1, false, {}, {}}, {0, 3, 0, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt));
  EXPECT_EQ(sites[0].point.x_dbu, 0);
  EXPECT_EQ(sites[0].point.y_dbu, -4);
  const std::array<FastStaPoint, 3> terminals{{{-20, 0}, {20, 0}, {0, -40}}};
  for (const auto& site : sites) {
    for (const auto& terminal : site.terminals) {
      EXPECT_EQ(site.point.x_dbu, terminals[terminal.node].x_dbu);
      EXPECT_EQ(site.point.y_dbu, terminals[terminal.node].y_dbu);
    }
  }
  ASSERT_FALSE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt));
  for (const auto& wire : wires)
    EXPECT_EQ(wire.layer, 0U);
}

TEST(ClockWireGeometry, ReconstructedElbowChecksTheViaFootprintBeforeChoosingItsOrientation)
{
  auto technology = physicalTechnology();
  for (auto& layer : technology.layers)
    layer.sheet_resistance_ohm = 1;
  // The endpoints describe a coarse branch after a junction has moved. The
  // vertical-first elbow at (0,40) has clear centerlines but a blocked via
  // enclosure. Horizontal-first has the same length and a clear landing.
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {-2, 39, -1, 41}}, ""}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 1, {0, 0}}}, {}}, {"sink", {40, 40}, {}, {{1, 0, {40, 40}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_EQ(sites.size(), 3U);
  EXPECT_EQ(sites[2].point.x_dbu, 40);
  EXPECT_EQ(sites[2].point.y_dbu, 0);
  EXPECT_TRUE(sites[2].blocked_vias.empty());
  ASSERT_FALSE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt));
  EXPECT_EQ(wires[0].layer, technology.horizontal_layer);
  EXPECT_EQ(wires[1].layer, technology.vertical_layer);
  EXPECT_EQ(sites[0].point.x_dbu, 0);
  EXPECT_EQ(sites[0].point.y_dbu, 0);
  EXPECT_EQ(sites[1].point.x_dbu, 40);
  EXPECT_EQ(sites[1].point.y_dbu, 40);
}

TEST(ClockWireGeometry, SubdivisionInsideAnObstacleDoesNotCreateAnArtificialVia)
{
  const auto technology = physicalTechnology();
  const auto index = ClockWirePhysicalIndex::create({{"obstacle", "foreign", {0, {-2, 40, 2, 60}}, ""}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  for (const bool subdivided : {false, true}) {
    std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {0, 100}, {}, {{1, 0, {0, 100}}}, {}}};
    std::vector<ClockWireLeg> wires{{0, 1, 0, false, {}, {}}};
    if (subdivided) {
      sites.push_back({"split", {0, 50}, {}, {}, {}});
      wires = {{0, 2, 0, false, {}, {}}, {2, 1, 0, false, {}, {}}};
    }
    ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt));
    ASSERT_FALSE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt));
    ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));
    int64_t length = 0;
    for (const auto& wire : wires) {
      const auto a = sites[wire.from].point, b = sites[wire.to].point;
      length += std::abs(a.x_dbu - b.x_dbu) + std::abs(a.y_dbu - b.y_dbu);
      EXPECT_EQ(wire.layer, 0U);
    }
    EXPECT_EQ(length, 106);
    EXPECT_EQ(wires.size(), 3U);
  }
}

TEST(ClockWireGeometry, LongMacroDetourUsesPreferredLegsAndRealViaLandings)
{
  auto technology = physicalTechnology();
  for (auto& layer : technology.layers)
    layer.sheet_resistance_ohm = 1.0;
  // Neither a straight branch nor a short same-layer jog can cross this
  // obstruction. The legal path needs long horizontal legs on H and a vertical
  // trunk on V, with the actual via enclosures checked at every turn.
  const auto index = ClockWirePhysicalIndex::create({{"", "", {0, {-30, 20, 30, 80}}, "macro"}, {"", "", {1, {-30, 20, 30, 80}}, "macro"}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 1, {0, 0}}}, {}}, {"sink", {0, 100}, {}, {{1, 1, {0, 100}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::assignPhysicalLayers(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));
  ASSERT_EQ(wires.size(), 3U);
  int64_t length = 0;
  for (const auto& wire : wires) {
    const auto a = sites[wire.from].point, b = sites[wire.to].point;
    const auto& layer = technology.layers[wire.layer];
    EXPECT_EQ(a.y_dbu == b.y_dbu, layer.horizontal);
    const auto width = layer.width_dbu;
    EXPECT_FALSE(index->overlaps(layer.id,
                                 {2LL * std::min(a.x_dbu, b.x_dbu) - width, 2LL * std::min(a.y_dbu, b.y_dbu) - width, 2LL * std::max(a.x_dbu, b.x_dbu) + width,
                                  2LL * std::max(a.y_dbu, b.y_dbu) + width},
                                 "clock"));
    length += std::abs(a.x_dbu - b.x_dbu) + std::abs(a.y_dbu - b.y_dbu);
  }
  EXPECT_GT(length, 160);
  EXPECT_EQ(sites[0].point.x_dbu, 0);
  EXPECT_EQ(sites[0].point.y_dbu, 0);
  EXPECT_EQ(sites[1].point.x_dbu, 0);
  EXPECT_EQ(sites[1].point.y_dbu, 100);
  for (const auto& site : sites)
    EXPECT_TRUE(site.blocked_vias.empty());
}

TEST(ClockWireGeometry, MacroDetourKeepsOffTrackTerminalsAndReachesTheSideTrackThroughPreferredAccess)
{
  auto technology = physicalTechnology();
  technology.layers[technology.horizontal_layer].tracks = {{false, 0, 10, std::nullopt}};
  for (auto& layer : technology.layers)
    layer.sheet_resistance_ohm = 1.0;
  const auto index = ClockWirePhysicalIndex::create({{"", "", {0, {-30, 20, 30, 80}}, "macro"}, {"", "", {1, {-30, 20, 30, 80}}, "macro"}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 1}, {}, {{0, technology.vertical_layer, {0, 1}}}, {}},
                                   {"sink", {0, 99}, {}, {{1, technology.vertical_layer, {0, 99}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::assignPhysicalLayers(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));
  EXPECT_EQ(wires.size(), 5U);
  EXPECT_EQ(sites[0].point.x_dbu, 0);
  EXPECT_EQ(sites[0].point.y_dbu, 1);
  EXPECT_EQ(sites[1].point.x_dbu, 0);
  EXPECT_EQ(sites[1].point.y_dbu, 99);
  for (const auto& wire : wires) {
    const auto a = sites[wire.from].point, b = sites[wire.to].point;
    EXPECT_EQ(a.y_dbu == b.y_dbu, technology.layers[wire.layer].horizontal);
  }
}

TEST(ClockWireGeometry, MacroDetourLeavesABlockedOnTrackViaThroughTheTerminalLayer)
{
  auto technology = physicalTechnology();
  technology.layers[technology.horizontal_layer].tracks = {{false, 0, 10, std::nullopt}};
  for (auto& layer : technology.layers)
    layer.sheet_resistance_ohm = 1.0;
  const auto index = ClockWirePhysicalIndex::create({{"", "", {0, {-30, 20, 30, 80}}, "macro"},
                                                     {"", "", {1, {-30, 20, 30, 80}}, "macro"},
                                                     {"", "", {static_cast<int32_t>(technology.horizontal_layer), {-1, 99, 1, 101}}, "macro"}});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, technology.vertical_layer, {0, 0}}}, {}},
                                   {"sink", {0, 100}, {}, {{1, technology.vertical_layer, {0, 100}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, technology.vertical_layer, false, {}, {}}};
  ASSERT_FALSE(FastStaClockWire::assignPhysicalLayers(technology, *index, "clock", sites, wires, std::nullopt));
  ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));
  EXPECT_EQ(wires.size(), 4U);
  EXPECT_EQ(sites[1].point.x_dbu, 0);
  EXPECT_EQ(sites[1].point.y_dbu, 100);
  for (const auto& wire : wires) {
    const auto a = sites[wire.from].point, b = sites[wire.to].point;
    EXPECT_EQ(a.y_dbu == b.y_dbu, technology.layers[wire.layer].horizontal);
  }
}

auto freshPhysicalNode(std::string name, int x, int y, int layer, FastStaNodeId terminal = kInvalidFastStaNodeId) -> FastStaRcNode
{
  FastStaRcNode node;
  node.editDetails().name = std::move(name);
  node.location = {x, y};
  node.editDetails().routing_layer = layer;
  node.terminal_node_id = terminal;
  if (terminal != kInvalidFastStaNodeId)
    node.editDetails().terminals.push_back(terminal);
  return node;
}

TEST(ClockWireGeometry, PhysicalOverlapIsUnionedAndCleanupIsIdempotent)
{
  FastStaNetParasitic tree;
  tree.rc_nodes = {freshPhysicalNode("source", 0, 0, 0, 0), freshPhysicalNode("middle", 5, 0, 0, 1), freshPhysicalNode("sink", 10, 0, 0, 2),
                   freshPhysicalNode("same_middle", 5, 0, 0)};
  tree.rc_edges = {{.from = 0, .to = 2, .resistance_ohm = 10}, {.from = 0, .to = 1, .resistance_ohm = 5}, {.from = 3, .to = 2, .resistance_ohm = 5}};
  tree.setRootRcNodeId(0);
  for (int repeat = 0; repeat < 2; ++repeat) {
    ASSERT_TRUE(FastStaClockWire::canonicalizePhysicalTree(tree));
    ASSERT_EQ(tree.rc_nodes.size(), 3U);
    ASSERT_EQ(tree.rc_edges.size(), 2U);
    EXPECT_DOUBLE_EQ(
        std::accumulate(tree.rc_edges.begin(), tree.rc_edges.end(), 0.0, [](double r, const auto& edge) -> double { return r + edge.resistance_ohm; }), 10);
    std::set<FastStaNodeId> terminals;
    for (const auto& node : tree.rc_nodes)
      terminals.insert(node.details().terminals.begin(), node.details().terminals.end());
    EXPECT_EQ(terminals, (std::set<FastStaNodeId>{0, 1, 2}));
  }
}

TEST(ClockWireGeometry, RepeatedViaAtTheSamePhysicalLandingIsCountedOnce)
{
  FastStaNetParasitic tree;
  tree.rc_nodes = {freshPhysicalNode("source", 0, 0, 0, 0), freshPhysicalNode("up", 0, 0, 1), freshPhysicalNode("same_down", 0, 0, 0),
                   freshPhysicalNode("same_up", 0, 0, 1), freshPhysicalNode("sink", 10, 0, 1, 1)};
  tree.rc_edges = {{.from = 0, .to = 1, .resistance_ohm = 2},
                   {.from = 1, .to = 2, .resistance_ohm = 2},
                   {.from = 2, .to = 3, .resistance_ohm = 2},
                   {.from = 3, .to = 4, .resistance_ohm = 10}};
  tree.setRootRcNodeId(0);
  ASSERT_TRUE(FastStaClockWire::canonicalizePhysicalTree(tree));
  EXPECT_EQ(tree.rc_nodes.size(), 3U);
  EXPECT_EQ(tree.rc_edges.size(), 2U);
  EXPECT_DOUBLE_EQ(
      std::accumulate(tree.rc_edges.begin(), tree.rc_edges.end(), 0.0, [](double r, const auto& edge) -> double { return r + edge.resistance_ohm; }), 12);
}

TEST(ClockWireGeometry, SameLayerCrossingConnectsWithoutInventingAVia)
{
  FastStaNetParasitic tree;
  tree.rc_nodes = {freshPhysicalNode("left", -10, 0, 0, 0), freshPhysicalNode("right", 10, 0, 0, 1), freshPhysicalNode("bottom", 0, -10, 0, 2),
                   freshPhysicalNode("top", 0, 10, 0, 3)};
  tree.rc_edges = {{.from = 0, .to = 1, .resistance_ohm = 20}, {.from = 2, .to = 3, .resistance_ohm = 20}};
  tree.setRootRcNodeId(0);
  ASSERT_TRUE(FastStaClockWire::canonicalizePhysicalTree(tree));
  EXPECT_EQ(tree.rc_nodes.size(), 5U);
  EXPECT_EQ(tree.rc_edges.size(), 4U);
  EXPECT_DOUBLE_EQ(
      std::accumulate(tree.rc_edges.begin(), tree.rc_edges.end(), 0.0, [](double r, const auto& edge) -> double { return r + edge.resistance_ohm; }), 40);
}

TEST(ClockWireGeometry, ConflictingPhysicalDuplicatesFailWithoutPublishingAPartialTree)
{
  FastStaNetParasitic tree;
  tree.rc_nodes = {freshPhysicalNode("source", 0, 0, 0, 0), freshPhysicalNode("sink", 10, 0, 0, 1)};
  tree.rc_edges = {{.from = 0, .to = 1, .resistance_ohm = 10}, {.from = 1, .to = 0, .resistance_ohm = 20}};
  tree.setRootRcNodeId(0);
  EXPECT_FALSE(FastStaClockWire::canonicalizePhysicalTree(tree));
  EXPECT_EQ(tree.rc_nodes.size(), 2U);
  ASSERT_EQ(tree.rc_edges.size(), 2U);
  EXPECT_DOUBLE_EQ(tree.rc_edges[0].resistance_ohm, 10);
  EXPECT_DOUBLE_EQ(tree.rc_edges[1].resistance_ohm, 20);
}

TEST(ClockWireGeometry, CyclicObstacleDetourReducesToShortestSpanningTreeAndPrunesDeadCorners)
{
  const auto technology = physicalTechnology();
  const auto index = ClockWirePhysicalIndex::create({});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }

  std::vector<ClockWireSite> sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}},
                                   {"sink", {20, 0}, {}, {{1, 0, {20, 0}}}, {}},
                                   {"corner_b", {20, 40}, {}, {}, {}},
                                   {"corner_a", {0, 40}, {}, {}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}, {1, 2, 0, false, {}, {}}, {2, 3, 1, false, {}, {}}, {3, 0, 0, false, {}, {}}};
  EXPECT_EQ(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt), std::nullopt);
  EXPECT_EQ(sites.size(), 2U);
  ASSERT_EQ(wires.size(), 1U);
  EXPECT_EQ(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt), std::nullopt);
  std::set<FastStaNodeId> terminals;
  for (const auto& site : sites) {
    for (const auto& terminal : site.terminals) {
      terminals.insert(terminal.node);
    }
  }
  EXPECT_EQ(terminals, (std::set<FastStaNodeId>{0, 1}));

  std::vector<ClockWireSite> parallel_sites{{"source", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"sink", {20, 0}, {}, {{1, 0, {20, 0}}}, {}}};
  std::vector<ClockWireLeg> parallel_wires{{0, 1, 1, false, {}, {}}, {0, 1, 0, true, {}, {}}};
  EXPECT_EQ(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", parallel_sites, parallel_wires, std::nullopt), std::nullopt);
  ASSERT_EQ(parallel_wires.size(), 1U);
  EXPECT_TRUE(parallel_wires.front().fixed_layer);
  EXPECT_EQ(parallel_wires.front().layer, 0U);
}

TEST(ClockWireGeometry, DisconnectedCyclicGeometryStillFailsPhysicalNormalization)
{
  const auto technology = physicalTechnology();
  const auto index = ClockWirePhysicalIndex::create({});
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{
      {"a", {0, 0}, {}, {{0, 0, {0, 0}}}, {}}, {"b", {20, 0}, {}, {}, {}}, {"c", {20, 20}, {}, {}, {}}, {"isolated", {100, 100}, {}, {{1, 0, {100, 100}}}, {}}};
  std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}, {1, 2, 0, false, {}, {}}, {2, 0, 1, false, {}, {}}, {0, 1, 0, false, {}, {}}};
  EXPECT_EQ(FastStaClockWire::constrainPhysicalMetal(technology, *index, "clock", sites, wires, std::nullopt), "layered_physical_geometry_invalid");
}

TEST(ClockWireGeometry, PinAccessPrefersOwnTrackAndFallsBackToOrthogonalTrack)
{
  ClockWireTechnology technology;
  technology.dbu_per_um = 1000;
  technology.horizontal_layer = 0;
  technology.vertical_layer = 1;
  technology.layers.resize(2);
  technology.layers[0].id = 0;
  technology.layers[0].name = "MET1";
  technology.layers[0].horizontal = true;
  technology.layers[0].width_dbu = 90.0;
  technology.layers[0].tracks = {{false, 300, 200, std::nullopt}};
  technology.layers[1].id = 1;
  technology.layers[1].name = "MET2";
  technology.layers[1].horizontal = false;
  technology.layers[1].width_dbu = 100.0;
  technology.layers[1].tracks = {{true, 300, 200, std::nullopt}};

  Wrapper wrapper;
  FastStaContext context;
  context.wrapper = &wrapper;
  context.nodes.resize(3);
  const auto pin_key = [](const FastStaNode& node) -> std::string {
    return node.name() + '\n' + node.cellMaster() + '\n' + std::to_string(node.location.x_dbu) + ',' + std::to_string(node.location.y_dbu) + ":placed";
  };
  const auto make_node = [](std::string name, std::string inst, FastStaPoint loc) -> FastStaNode {
    FastStaNode node;
    node.setName(std::move(name));
    node.setInstName(std::move(inst));
    node.setCellMaster("CKG");
    node.setPinName("CK");
    node.location = loc;
    return node;
  };

  context.nodes[0] = make_node("icg/CK", "icg", {11188, 26200});
  context.clock_pin_access_by_key[pin_key(context.nodes[0])] = {{.layer_id = 0, .rect = {11025, 26110, 11350, 26290}}};

  context.nodes[1] = make_node("icg2/CK", "icg2", {11188, 26200});
  context.clock_pin_access_by_key[pin_key(context.nodes[1])]
      = {{.layer_id = 0, .rect = {11025, 26110, 11350, 26290}}, {.layer_id = 0, .rect = {11025, 26210, 11350, 26390}}};

  context.nodes[2] = make_node("narrow/CK", "narrow", {11200, 26200});
  context.clock_pin_access_by_key[pin_key(context.nodes[2])] = {{.layer_id = 0, .rect = {11140, 26110, 11260, 26290}}};

  const auto ortho_only = FastStaClockWire::pinAccess(context, technology, 0, {0});
  if (!ortho_only.has_value()) {
    FAIL() << "Expected orthogonal-track pin access.";
  }
  EXPECT_EQ(ortho_only->layer, 0U);
  EXPECT_EQ(ortho_only->access_point.x_dbu, 11100);
  EXPECT_EQ(ortho_only->access_point.y_dbu, 26200);

  const auto prefer_own = FastStaClockWire::pinAccess(context, technology, 1, {0});
  if (!prefer_own.has_value()) {
    FAIL() << "Expected own-track pin access.";
  }
  EXPECT_EQ(prefer_own->layer, 0U);
  EXPECT_EQ(prefer_own->access_point.x_dbu, 11100);
  EXPECT_EQ(prefer_own->access_point.y_dbu, 26300);

  EXPECT_FALSE(FastStaClockWire::pinAccess(context, technology, 2, {0}).has_value());
}

auto threeLayerCutoutTechnology() -> ClockWireTechnology
{
  ClockWireTechnology technology;
  technology.dbu_per_um = 1000;
  technology.vertical_layer = 1;
  technology.horizontal_layer = 2;
  technology.layers.resize(3);
  for (std::size_t i = 0; i < 3; ++i) {
    auto& layer = technology.layers[i];
    layer.id = static_cast<int32_t>(i);
    layer.name = "M" + std::to_string(i + 1);
    layer.horizontal = (i != 1U);
    layer.width_dbu = i == 0U ? 90 : 100;
    layer.sheet_resistance_ohm = 0.1;
    layer.area_capacitance_pf_per_um2 = 0.0001;
    layer.edge_capacitance_pf_per_um = 0.00005;
    layer.spacing_dbu = 100;
    layer.tracks = {{true, 100, 200, std::nullopt}, {false, 100, 200, std::nullopt}};
  }
  technology.vias.emplace_back(ClockWireVia{.name = "V1", .resistance_ohm = 2.5, .bottom_metal = {{-85, -50, 85, 50}}, .top_metal = {{-50, -85, 50, 85}}});
  technology.vias.emplace_back(ClockWireVia{.name = "V2", .resistance_ohm = 2.5, .bottom_metal = {{-50, -85, 50, 85}}, .top_metal = {{-85, -50, 85, 50}}});
  return technology;
}

auto macroCutoutObstacles() -> std::vector<ClockWireFixedMetal>
{
  // Narrow pin pocket X in (240, 520), Y in [200, 660), open south (Y < 200).
  // Off-track pin center sits at (380, 500); adjacent V-tracks are 300 and 500.
  std::vector<ClockWireFixedMetal> metal;
  for (const int32_t layer_id : {0, 1, 2}) {
    metal.push_back({"", "", {layer_id, {-5000, 200, 240, 5000}}, "macro", true});
    metal.push_back({"", "", {layer_id, {520, 200, 5000, 5000}}, "macro", true});
    metal.push_back({"", "", {layer_id, {240, 660, 520, 5000}}, "macro", true});
  }
  return metal;
}

TEST(ClockWireGeometry, OffTrackMacroPinEscapesObsCutoutOnPreferredLayer)
{
  const auto technology = threeLayerCutoutTechnology();
  const auto index = ClockWirePhysicalIndex::create(macroCutoutObstacles());
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{
      {"macro/CLK@access", {380, 500}, {0}, {{0, 0, {380, 500}}}, {}},
      {"route_corner", {300, 500}, {}, {}, {}},
      {"driver", {300, -500}, {1}, {{1, 1, {300, -500}}}, {}},
  };
  std::vector<ClockWireLeg> wires{{0, 1, 2, false, {}, {}}, {1, 2, 1, false, {}, {}}};

  const auto failure = FastStaClockWire::assignPhysicalLayers(technology, *index, "clock", sites, wires, std::nullopt);
  ASSERT_FALSE(failure) << failure.value_or("");
  ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));

  // The virtual corner at (300, 500) must relocate outside the macro to (300, 100),
  // inserting an elbow at (380, 100) connected to the off-track pin via a certified
  // vertical MET2 escape stub.
  EXPECT_EQ(sites[0].point.x_dbu, 380);
  EXPECT_EQ(sites[0].point.y_dbu, 500);
  EXPECT_EQ(sites[1].point.x_dbu, 300);
  EXPECT_EQ(sites[1].point.y_dbu, 100);
  bool found_escape_stub = false;
  for (const auto& wire : wires) {
    const auto a = sites[wire.from].point;
    const auto b = sites[wire.to].point;
    if (a.x_dbu == 380 && b.x_dbu == 380) {
      found_escape_stub = true;
      EXPECT_TRUE(wire.pin_access_escape);
      EXPECT_EQ(wire.layer, technology.vertical_layer);
      EXPECT_EQ(std::min(a.y_dbu, b.y_dbu), 100);
      EXPECT_EQ(std::max(a.y_dbu, b.y_dbu), 500);
    } else {
      EXPECT_FALSE(wire.pin_access_escape);
    }
  }
  EXPECT_TRUE(found_escape_stub);
}

TEST(ClockWireGeometry, OffTrackPinEscapeStubBlockedByObsIsRejected)
{
  const auto technology = threeLayerCutoutTechnology();
  auto obstacles = macroCutoutObstacles();
  // Seal the south mouth of the cutout on MET1..MET3 so the escape stub collides with OBS.
  for (const int32_t layer_id : {0, 1, 2}) {
    obstacles.push_back({"", "", {layer_id, {240, 200, 520, 350}}, "macro", true});
  }
  const auto index = ClockWirePhysicalIndex::create(obstacles);
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{
      {"macro/CLK@access", {380, 500}, {0}, {{0, 0, {380, 500}}}, {}},
      {"route_corner", {300, 500}, {}, {}, {}},
      {"driver", {300, -500}, {1}, {{1, 1, {300, -500}}}, {}},
  };
  std::vector<ClockWireLeg> wires{{0, 1, 2, false, {}, {}}, {1, 2, 1, false, {}, {}}};
  const auto before_sites = sites;
  const auto before_wires = wires;

  const auto failure = FastStaClockWire::assignPhysicalLayers(technology, *index, "clock", sites, wires, std::nullopt);
  EXPECT_TRUE(failure.has_value());
  // Failed physical assignment must not publish partial state.
  EXPECT_EQ(sites.size(), before_sites.size());
  EXPECT_EQ(wires.size(), before_wires.size());
  EXPECT_EQ(sites[1].point.x_dbu, 300);
  EXPECT_EQ(sites[1].point.y_dbu, 500);
}

TEST(ClockWireGeometry, OffTrackPinDetoursOutOfCutoutWhenApproachedHorizontally)
{
  const auto technology = threeLayerCutoutTechnology();
  // Narrow pocket open south, with the driver located left of the macro on the same Y track.
  std::vector<ClockWireFixedMetal> obstacles;
  for (const int32_t layer_id : {0, 1, 2}) {
    obstacles.push_back({"", "", {layer_id, {-1000, 200, 240, 5000}}, "macro", true});
    obstacles.push_back({"", "", {layer_id, {520, 200, 2000, 5000}}, "macro", true});
    obstacles.push_back({"", "", {layer_id, {240, 660, 520, 5000}}, "macro", true});
  }
  const auto index = ClockWirePhysicalIndex::create(obstacles);
  if (!index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }
  std::vector<ClockWireSite> sites{
      {"macro/CLK@access", {380, 500}, {0}, {{0, 0, {380, 500}}}, {}},
      {"driver", {-1500, 500}, {2}, {{1, 2, {-1500, 500}}}, {}},
  };
  std::vector<ClockWireLeg> wires{{0, 1, 2, false, {}, {}}};

  const auto failure = FastStaClockWire::assignPhysicalLayers(technology, *index, "clock", sites, wires, std::nullopt);
  ASSERT_FALSE(failure) << failure.value_or("");
  ASSERT_FALSE(FastStaClockWire::realizePhysicalPaths(sites, wires));
  bool found_escape_stub = false;
  for (const auto& wire : wires) {
    const auto a = sites[wire.from].point;
    const auto b = sites[wire.to].point;
    const auto& layer = technology.layers[wire.layer];
    const auto w = layer.width_dbu;
    EXPECT_FALSE(index->overlaps(layer.id,
                                 {2LL * std::min(a.x_dbu, b.x_dbu) - w, 2LL * std::min(a.y_dbu, b.y_dbu) - w, 2LL * std::max(a.x_dbu, b.x_dbu) + w,
                                  2LL * std::max(a.y_dbu, b.y_dbu) + w},
                                 "clock"));
    if (a.x_dbu == 380 && b.x_dbu == 380) {
      found_escape_stub = true;
      EXPECT_TRUE(wire.pin_access_escape);
      EXPECT_EQ(wire.layer, technology.vertical_layer);
    }
  }
  EXPECT_TRUE(found_escape_stub);
}

TEST(ClockWireGeometry, RegularOffTrackInternalWiresAndGratuitousPinStubsAreRejected)
{
  const auto technology = threeLayerCutoutTechnology();
  const auto empty_index = ClockWirePhysicalIndex::create({});
  if (!empty_index.has_value()) {
    FAIL() << "Expected valid physical index.";
  }

  // 1. Ordinary internal wire between two virtual sites off-track must always be rejected
  //    by layering, and physical repair may never keep an internal wire off-track.
  {
    std::vector<ClockWireSite> sites{
        {"source", {300, 500}, {2}, {{0, 2, {300, 500}}}, {}},
        {"v1", {380, 500}, {}, {}, {}},
        {"v2", {380, 100}, {}, {}, {}},
        {"sink", {300, 100}, {2}, {{1, 2, {300, 100}}}, {}},
    };
    std::vector<ClockWireLeg> wires{{0, 1, 2, false, {}, {}}, {1, 2, 1, false, {}, {}}, {2, 3, 2, false, {}, {}}};
    ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *empty_index, "clock", sites, wires, std::nullopt));
    EXPECT_FALSE(wires[1].pin_access_escape);
    EXPECT_TRUE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt).has_value());

    // Even when assignPhysicalLayers runs full escape repair, no wire may remain off-track.
    auto repaired_sites = sites;
    auto repaired_wires = wires;
    const auto failure = FastStaClockWire::assignPhysicalLayers(technology, *empty_index, "clock", repaired_sites, repaired_wires, std::nullopt);
    if (!failure) {
      for (const auto& wire : repaired_wires) {
        EXPECT_FALSE(wire.pin_access_escape);
        const auto a = repaired_sites[wire.from].point;
        const auto b = repaired_sites[wire.to].point;
        const bool vertical = a.x_dbu == b.x_dbu;
        const auto coord = vertical ? a.x_dbu : a.y_dbu;
        EXPECT_TRUE(FastStaClockWire::nearestTrack(technology.layers[wire.layer], vertical, coord, coord, coord).has_value());
      }
    }

    // With a 2-layer stack (no escape reroute), assignPhysicalLayers strictly fails.
    auto two_layer = technology;
    two_layer.layers.erase(two_layer.layers.begin());
    two_layer.vias.erase(two_layer.vias.begin());
    two_layer.vertical_layer = 0;
    two_layer.horizontal_layer = 1;
    std::vector<ClockWireSite> two_sites{
        {"source", {300, 500}, {1}, {{0, 1, {300, 500}}}, {}},
        {"v1", {380, 500}, {}, {}, {}},
        {"v2", {380, 100}, {}, {}, {}},
        {"sink", {300, 100}, {1}, {{1, 1, {300, 100}}}, {}},
    };
    std::vector<ClockWireLeg> two_wires{{0, 1, 1, false, {}, {}}, {1, 2, 0, false, {}, {}}, {2, 3, 1, false, {}, {}}};
    EXPECT_TRUE(FastStaClockWire::assignPhysicalLayers(two_layer, *empty_index, "clock", two_sites, two_wires, std::nullopt).has_value());
  }

  // 2. Off-track wire incident to an off-track pin in open space (no OBS confinement) must be rejected.
  {
    std::vector<ClockWireSite> sites{
        {"pin", {380, 500}, {0}, {{0, 0, {380, 500}}}, {}},
        {"elbow", {380, 100}, {}, {}, {}},
        {"sink", {300, 100}, {2}, {{1, 2, {300, 100}}}, {}},
    };
    std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}, {1, 2, 2, false, {}, {}}};
    ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *empty_index, "clock", sites, wires, std::nullopt));
    EXPECT_FALSE(wires[0].pin_access_escape);
    EXPECT_TRUE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt).has_value());
  }

  // 3. Oversized off-track pin stub continuing past the first clear cutout exit (Y=100) to Y=-500 must be rejected.
  {
    const auto cutout_index = ClockWirePhysicalIndex::create(macroCutoutObstacles());
    if (!cutout_index.has_value()) {
      FAIL() << "Expected valid physical index.";
    }
    std::vector<ClockWireSite> sites{
        {"pin", {380, 500}, {0}, {{0, 0, {380, 500}}}, {}},
        {"far_elbow", {380, -500}, {}, {}, {}},
        {"sink", {300, -500}, {2}, {{1, 2, {300, -500}}}, {}},
    };
    std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}, {1, 2, 2, false, {}, {}}};
    ASSERT_FALSE(FastStaClockWire::constrainPhysicalMetal(technology, *cutout_index, "clock", sites, wires, std::nullopt));
    EXPECT_FALSE(wires[0].pin_access_escape);
    EXPECT_TRUE(FastStaClockWire::assignLayers(technology, sites, wires, std::nullopt).has_value());
  }

  // 4. In open space, attachPinAccess chooses the on-track L-bend rather than creating an off-track pin stub.
  {
    FastStaContext context;
    context.nodes.resize(2);
    context.nodes[0].setName("pin");
    context.nodes[1].setName("driver");
    std::vector<ClockWireSite> sites{
        {"route_pin", {300, 100}, {}, {{0, 0, {380, 500}}}, {}},
        {"route_drv", {300, -500}, {}, {{1, 1, {300, -500}}}, {}},
    };
    std::vector<ClockWireLeg> wires{{0, 1, 1, false, {}, {}}};
    ASSERT_FALSE(FastStaClockWire::attachPinAccess(context, technology, sites, wires));
    ASSERT_FALSE(FastStaClockWire::assignPhysicalLayers(technology, *empty_index, "clock", sites, wires, std::nullopt));
    for (const auto& wire : wires) {
      EXPECT_FALSE(wire.pin_access_escape);
    }
  }
}
}  // namespace
}  // namespace icts
