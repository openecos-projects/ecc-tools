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
 * @file UnifiedClusterTest.cc
 * @brief Timing, heterogeneous closure, obstruction and scaling tests for unified clustering.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbLayer.h"
#include "IdbLayout.h"
#include "IdbRow.h"
#include "IdbSite.h"
#include "IdbUnits.h"
#include "Rect.hh"
#include "SteinerTree.hh"
#include "config/Config.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "dm_config.h"
#include "idm.h"
#include "io/Wrapper.hh"
#include "routing/Router.hh"
#include "synthesis/clustering/ClusterLevel.hh"
#include "synthesis/clustering/ClusterSynthesizer.hh"
#include "synthesis/clustering/ClusterTree.hh"
#include "synthesis/clustering/CostDrivenKMeans.hh"
#include "synthesis/clustering/DriverPlacement.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "timing/FastSTADmpCeff.hh"

namespace {

using icts::ClockLoad;
using icts::DriverMaster;
using icts::FastStaLibertyAxisKind;
using icts::FastStaLibertyCell;
using icts::FastStaLibertyTable;
using icts::FastStaLibertyTableKind;
using icts::FastStaTransition;
using icts::LoadKind;
using icts::Pin;
using icts::Point;
using icts::Polarity;
using icts::RouteEstimator;
using icts::StageTimingModel;
using icts::clustering::AssignClockLoads;
using icts::clustering::AssignmentWork;
using icts::clustering::CloseTree;
using icts::clustering::ClusterNode;
using icts::clustering::ClusterSynthInput;
using icts::clustering::DriverPlacement;
using icts::clustering::LoadGroup;

template <typename T>
auto RequireValue(const std::optional<T>& value) -> const T&
{
  if (!value) {
    throw std::runtime_error("required optional test value is empty");
  }
  return *value;
}

constexpr double kSourceSlew = 0.044;
constexpr double kTolerance = 1e-10;

auto makeTable(FastStaLibertyTableKind kind, FastStaTransition transition, double delay_factor) -> FastStaLibertyTable
{
  FastStaLibertyTable table{
      .kind = kind,
      .transition = transition,
      .axes = {{FastStaLibertyAxisKind::kInputSlew, {0.0, 0.1, 0.5}}, {FastStaLibertyAxisKind::kOutputLoad, {0.0, 0.05, 0.2}}},
      .values = {},
  };
  for (const double slew : table.axes[0].values) {
    for (const double cap : table.axes[1].values) {
      table.values.push_back(kind == FastStaLibertyTableKind::kCellDelay ? delay_factor * (0.04 + 0.10 * cap + 0.20 * slew) : 0.02 + 0.20 * cap + 0.50 * slew);
    }
  }
  return table;
}

auto makeMaster(bool invert = false, double cap = 0.2, double delay_factor = 1.0) -> DriverMaster
{
  FastStaLibertyCell cell;
  cell.cell_master = invert ? "TESTINV" : "TESTBUF";
  cell.input_port = "A";
  cell.output_port = "Y";
  cell.input_cap_pf = 0.01;
  cell.area_um2 = 1.0;
  cell.input_slew_limit_ns = 0.5;
  cell.output_slew_limit_ns = 0.5;
  cell.output_cap_limit_pf = cap;
  cell.timing_arc.positive_unate = !invert;
  cell.timing_arc.negative_unate = invert;
  for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
    cell.timing_arc.delay_tables.push_back(makeTable(FastStaLibertyTableKind::kCellDelay, transition, delay_factor));
    cell.timing_arc.slew_tables.push_back(makeTable(FastStaLibertyTableKind::kOutputSlew, transition, delay_factor));
  }
  return {std::move(cell), {.width_dbu = 4, .height_dbu = 4, .input_offset_dbu = {0, 0}, .output_offset_dbu = {0, 0}, .site_name = "core"}};
}

class ClusterFixture
{
 public:
  ClusterFixture(const Point<int>& source, unsigned fanout, int side = 400, int row_pitch = 10)
      : _source("clock", icts::PinType::kIn, source, nullptr, &_root, true)
  {
    _root.set_driver(&_source);
    input.root_net = &_root;
    input.masters = {makeMaster()};
    input.source = {.point = source, .cap_limit_pf = 0.2, .slew_ns = {kSourceSlew, kSourceSlew}};
    input.max_fanout = fanout;
    input.max_cap_pf = 0.2;
    input.max_slew_ns = 0.5;
    input.route_rc.dbu_per_um = 10;
    input.placement.core = {0, 0, side, side};
    input.placement.rows.push_back({.name = "rows",
                                    .site_name = "core",
                                    .origin = {0, 0},
                                    .count_x = side,
                                    .count_y = side / row_pitch,
                                    .pitch_x_dbu = 1,
                                    .pitch_y_dbu = row_pitch,
                                    .site_width_dbu = 1,
                                    .site_height_dbu = 4});
    input.object_name_prefix = "unified_test";
  }

  auto addLoad(Point<int> point, ClockLoad load = {}) -> Pin*
  {
    _pins.push_back(std::make_unique<Pin>("sink_" + std::to_string(_pins.size()), icts::PinType::kIn, point, nullptr, &_root));
    load.pin = _pins.back().get();
    load.access_geom.point = point;
    load.pin_cap_pf = 0.01;
    load.slew_limit_ns = 0.5;
    input.loads.push_back(load);
    _root.add_load(load.pin);
    return load.pin;
  }

  ClusterSynthInput input;

 private:
  icts::Net _root{"root"};
  Pin _source;
  std::vector<std::unique_ptr<Pin>> _pins;
};

TEST(CorridorTrunkSegmentation, SplitsSparseMultiLoadRoutesBeyondCalibratedRepeaterReach)
{
  ClusterFixture fixture({10, 40}, 4U);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.01;
  fixture.addLoad({10, 40});
  fixture.addLoad({120, 40});
  fixture.addLoad({10, 100});
  fixture.addLoad({120, 100});
  input.loads[0].pin_cap_pf = 0.002;
  input.loads[1].pin_cap_pf = 0.002;
  input.loads[2].pin_cap_pf = 0.002;
  input.loads[3].pin_cap_pf = 0.002;
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = input.route_rc.dbu_per_um;
  technology.layers.resize(1);
  technology.layers.front().preferred_pitch_dbu = 2;
  technology.layers.front().horizontal = true;
  technology.layers.front().area_capacitance_pf_per_um2 = 0.001;
  const std::array signals{icts::ClockWireRect{390, 390, 400, 400}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 400, 400}, signals, technology);
  const auto& timing_model = RequireValue(timing);
  const auto& occupancy_map = RequireValue(occupancy);
  input.route_rc.coupling_layer = icts::DescribeClockWireCoupling(technology, 0);
  input.route_rc.metal_width_um = 1.0;
  const RouteEstimator routing(input.route_rc, {}, {}, std::make_shared<const icts::ClockWireOccupancyMap>(occupancy_map));
  const DriverPlacement placement(timing_model, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto route = routing.measure(input.source.point, input.loads);
  const auto& measured_route = RequireValue(route);
  const auto& master = timing_model.masters().front();
  EXPECT_LT(measured_route.timing_load_pf, master.safe_cap_pf);
  EXPECT_GT(measured_route.wirelength_um, master.safe_wirelength_um);
  EXPECT_FALSE(placement.select(input.loads, Polarity::kNonInverted));
  AssignmentWork work;
  ASSERT_EQ(AssignClockLoads(input.loads, routing, master, input.max_fanout, 1U, work).size(), 1U);
  const auto clusters = BuildClusterLevel(input.loads, timing_model, routing, placement, {input.max_fanout, Polarity::kNonInverted}, work);
  const auto& certified_clusters = RequireValue(clusters);
  ASSERT_EQ(certified_clusters.size(), 2U);
  for (const auto& cluster : certified_clusters) {
    ASSERT_EQ(cluster.members.size(), 2U);
    EXPECT_LE(RequireValue(cluster.driver).route.wirelength_um, master.safe_wirelength_um);
  }
  auto trunk_loads = input.loads;
  trunk_loads[0].kind = LoadKind::kBuiltBuffer;
  trunk_loads[1].kind = LoadKind::kBuiltBuffer;
  trunk_loads[2].kind = LoadKind::kBuiltBuffer;
  trunk_loads[3].kind = LoadKind::kBuiltBuffer;
  const auto trunk_route = routing.measure(input.source.point, trunk_loads);
  EXPECT_GT(RequireValue(trunk_route).wirelength_um, master.safe_wirelength_um);
  EXPECT_FALSE(placement.select(trunk_loads, Polarity::kNonInverted));
}

TEST(CorridorTrunkSegmentation, CorridorDetourForcesAlternativeClosureForExistingBranch)
{
  ClusterFixture fixture({100, 50}, 4U);
  auto& input = fixture.input;
  input.placement.blockages.push_back({.bounds = {160, 30, 240, 70}, .max_density = std::nullopt});
  input.source.cap_limit_pf = 0.025;
  input.obstructions = {{{160, 30, 240, 70}}, {{160, 30, 240, 70}}, {}};
  input.route_rc.resistance_per_um_ohm = 1.5;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  fixture.addLoad({270, 50}, {.kind = LoadKind::kExistingClockBranch});
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  const auto& timing_model = RequireValue(timing);
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(timing_model, routing, input.placement, input.source.point, input.max_slew_ns);
  ASSERT_GT(routing.detourLowerBound(input.source.point, input.loads.front().access_geom.point), input.minimum_route_pitch_dbu);
  std::vector<ClusterNode> nodes{{input.loads.front(), {}}};
  AssignmentWork work;
  const auto closed = CloseTree(input, routing, placement, timing_model, nodes, {0U}, work);
  const auto& closed_tree = RequireValue(closed);
  EXPECT_EQ(nodes.size(), 2U);
  ASSERT_FALSE(closed_tree.roots.empty());
  const auto station = nodes[closed_tree.roots.front()].load.access_geom.point;
  EXPECT_NE(station, input.loads.front().access_geom.point);
  EXPECT_TRUE(routing.outsideObstructions(station));
}

}  // namespace
