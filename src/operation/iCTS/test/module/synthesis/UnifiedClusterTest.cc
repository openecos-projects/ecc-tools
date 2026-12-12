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
#include <chrono>
#include <cmath>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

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
using icts::ClockRouteObstructions;
using icts::ClockRouteSegmentRc;
using icts::DriverMaster;
using icts::FastStaLibertyAxisKind;
using icts::FastStaLibertyCell;
using icts::FastStaLibertyTable;
using icts::FastStaLibertyTableKind;
using icts::FastStaTransition;
using icts::LoadKind;
using icts::ManhattanDbu;
using icts::MasterTiming;
using icts::MeasureLibraryStageTiming;
using icts::Pin;
using icts::Point;
using icts::Polarity;
using icts::RouteEstimator;
using icts::StageTimingModel;
using icts::clustering::AnchorKind;
using icts::clustering::AssignClockLoads;
using icts::clustering::AssignmentWork;
using icts::clustering::BetterClosure;
using icts::clustering::BuildTreeLevel;
using icts::clustering::CanCloseFrontier;
using icts::clustering::ClosedTree;
using icts::clustering::CloseTree;
using icts::clustering::ClusterNode;
using icts::clustering::ClusterSynthesizer;
using icts::clustering::ClusterSynthInput;
using icts::clustering::ClusterSynthMetrics;
using icts::clustering::DiscardUnusedHubs;
using icts::clustering::DriverAnchorPullStats;
using icts::clustering::DriverPlacement;
using icts::clustering::LoadGroup;
using icts::clustering::MakeDriverAnchors;
using icts::clustering::MaterializeTree;
using icts::clustering::NearestGroups;
using icts::clustering::PullDriverAnchors;
using icts::clustering::TreeLevel;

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

TEST(UnifiedCluster, EvaluateDriverHonorsResolvedConditionalArcsAndEnvelopesMultiArc)
{
  auto master = makeMaster();
  auto fast_arc = master.liberty.timing_arc;
  fast_arc.when = "CS";
  fast_arc.conditional = false;
  auto slow_arc = fast_arc;
  slow_arc.when = "!CS";
  slow_arc.delay_tables.clear();
  slow_arc.slew_tables.clear();
  for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
    slow_arc.delay_tables.push_back(makeTable(FastStaLibertyTableKind::kCellDelay, transition, 2.0));
    auto slow_slew = makeTable(FastStaLibertyTableKind::kOutputSlew, transition, 1.0);
    for (double& value : slow_slew.values) {
      value *= 1.5;
    }
    slow_arc.slew_tables.push_back(std::move(slow_slew));
  }

  auto resolved_cell = master.liberty;
  resolved_cell.timing_arc = fast_arc;
  resolved_cell.timing_arcs = {fast_arc};
  const auto resolved_driver = StageTimingModel::evaluateDriver(resolved_cell, {0.1, 0.1}, 0.05, icts::FastStaAnalysisKind::kLate);
  if (!resolved_driver.has_value()) {
    FAIL() << "Expected resolved driver evaluation.";
  }
  EXPECT_NEAR(resolved_driver->delay_ns.front(), 0.04 + 0.10 * 0.05 + 0.20 * 0.1, kTolerance);
  EXPECT_NEAR(resolved_driver->slew_ns.front(), 0.02 + 0.20 * 0.05 + 0.50 * 0.1, kTolerance);

  auto multi_cell = master.liberty;
  multi_cell.timing_arc = fast_arc;
  multi_cell.timing_arcs = {fast_arc, slow_arc};
  const auto multi_driver = StageTimingModel::evaluateDriver(multi_cell, {0.1, 0.1}, 0.05, icts::FastStaAnalysisKind::kLate);
  if (!multi_driver.has_value()) {
    FAIL() << "Expected multi driver evaluation.";
  }
  EXPECT_NEAR(multi_driver->delay_ns.front(), 2.0 * (0.04 + 0.10 * 0.05 + 0.20 * 0.1), kTolerance);
  EXPECT_NEAR(multi_driver->slew_ns.front(), 1.5 * (0.02 + 0.20 * 0.05 + 0.50 * 0.1), kTolerance);

  const auto early_driver = StageTimingModel::evaluateDriver(multi_cell, {0.1, 0.1}, 0.05, icts::FastStaAnalysisKind::kEarly);
  ASSERT_TRUE(early_driver.has_value());
  EXPECT_EQ(early_driver->delay_ns, resolved_driver->delay_ns);
  EXPECT_EQ(early_driver->slew_ns, resolved_driver->slew_ns);
}

TEST(UnifiedCluster, EvaluateDriverCombinesFullAndOneEdgeConditionalArcs)
{
  auto master = makeMaster();
  auto full_arc = master.liberty.timing_arc;
  full_arc.when = "E&!TE";
  full_arc.conditional = false;

  auto fall_only_arc = full_arc;
  fall_only_arc.when = "!E&!TE";
  fall_only_arc.fall_only = true;
  fall_only_arc.delay_tables = {makeTable(FastStaLibertyTableKind::kCellDelay, FastStaTransition::kFall, 2.0)};
  auto fall_slew = makeTable(FastStaLibertyTableKind::kOutputSlew, FastStaTransition::kFall, 1.0);
  for (double& value : fall_slew.values) {
    value *= 1.5;
  }
  fall_only_arc.slew_tables = {std::move(fall_slew)};

  const auto full_only = StageTimingModel::evaluateDriver(
      [&] {
        auto copy = master.liberty;
        copy.timing_arc = full_arc;
        copy.timing_arcs = {full_arc};
        return copy;
      }(),
      {0.1, 0.1}, 0.05, icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(full_only.has_value());

  auto combined = master.liberty;
  combined.timing_arc = full_arc;
  combined.timing_arcs = {full_arc, fall_only_arc};

  const auto late_driver = StageTimingModel::evaluateDriver(combined, {0.1, 0.1}, 0.05, icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(late_driver.has_value());
  EXPECT_NEAR(late_driver->delay_ns[0], full_only->delay_ns[0], kTolerance);
  EXPECT_NEAR(late_driver->slew_ns[0], full_only->slew_ns[0], kTolerance);
  EXPECT_NEAR(late_driver->worst_slew_ns[0], full_only->worst_slew_ns[0], kTolerance);
  EXPECT_NEAR(late_driver->delay_ns[1], 2.0 * (0.04 + 0.10 * 0.05 + 0.20 * 0.1), kTolerance);
  EXPECT_NEAR(late_driver->slew_ns[1], 1.5 * (0.02 + 0.20 * 0.05 + 0.50 * 0.1), kTolerance);
  EXPECT_NEAR(late_driver->worst_slew_ns[1], 1.5 * (0.02 + 0.20 * 0.05 + 0.50 * 0.1), kTolerance);

  const auto early_driver = StageTimingModel::evaluateDriver(combined, {0.1, 0.1}, 0.05, icts::FastStaAnalysisKind::kEarly);
  ASSERT_TRUE(early_driver.has_value());
  EXPECT_EQ(early_driver->delay_ns, full_only->delay_ns);
  EXPECT_EQ(early_driver->slew_ns, full_only->slew_ns);
  EXPECT_NEAR(early_driver->worst_slew_ns[0], full_only->worst_slew_ns[0], kTolerance);
  EXPECT_NEAR(early_driver->worst_slew_ns[1], 1.5 * (0.02 + 0.20 * 0.05 + 0.50 * 0.1), kTolerance);

  auto missing_rise = master.liberty;
  missing_rise.timing_arc = fall_only_arc;
  missing_rise.timing_arcs = {fall_only_arc};
  EXPECT_FALSE(StageTimingModel::evaluateDriver(missing_rise, {0.1, 0.1}, 0.05, icts::FastStaAnalysisKind::kLate).has_value());
  missing_rise.timing_arcs.push_back(fall_only_arc);
  EXPECT_FALSE(StageTimingModel::evaluateDriver(missing_rise, {0.1, 0.1}, 0.05, icts::FastStaAnalysisKind::kLate).has_value());
}

TEST(UnifiedCluster, MultipleArcsProduceAnEarlyWindowWithAnIdenticalSourceSlew)
{
  auto master = makeMaster();
  const auto fill = [](icts::FastStaLibertyArc arc, double delay, double slew) -> icts::FastStaLibertyArc {
    for (auto& table : arc.delay_tables) {
      std::ranges::fill(table.values, delay);
    }
    for (auto& table : arc.slew_tables) {
      std::ranges::fill(table.values, slew);
    }
    return arc;
  };
  master.liberty.timing_arcs = {fill(master.liberty.timing_arc, 0.08, 0.07), fill(master.liberty.timing_arc, 0.03, 0.04)};
  master.liberty.timing_arc = master.liberty.timing_arcs.front();

  ClusterFixture source({0, 40}, 4U);
  source.input.source.liberty = master.liberty;
  source.input.source.early_slew_ns = source.input.source.slew_ns;
  source.addLoad({20, 40});
  ClusterSynthMetrics source_metrics;
  const auto direct = ClusterSynthesizer::build(source.input, &source_metrics);
  ASSERT_TRUE(direct.summary.success) << direct.summary.failure_reason;
  EXPECT_NEAR(source_metrics.source_cell_delay_min_ns, 0.03, kTolerance);
  EXPECT_NEAR(source_metrics.source_cell_delay_max_ns, 0.08, kTolerance);
  EXPECT_NEAR(source_metrics.arrival_min_ns, 0.03, kTolerance);
  EXPECT_NEAR(source_metrics.arrival_max_ns, 0.08, kTolerance);

  ClusterFixture buffered({0, 40}, 4U);
  buffered.input.masters = {master};
  buffered.input.root_ignore_fanout = 3U;
  for (const int x : {20, 30, 40}) {
    buffered.addLoad({x, 40});
  }
  ClusterSynthMetrics buffered_metrics;
  const auto tree = ClusterSynthesizer::build(buffered.input, &buffered_metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  ASSERT_FALSE(tree.output.inserted_insts.empty());
  EXPECT_EQ(tree.output.tree_output.root_input_pins.size(), 1U);
  EXPECT_NEAR(buffered_metrics.arrival_min_ns, 0.03, kTolerance);
  EXPECT_NEAR(buffered_metrics.arrival_max_ns, 0.08, kTolerance);
}

TEST(UnifiedCluster, PropagatesArrivalArcWaveformAndChecksOtherArcSlewAtReceiver)
{
  auto master = makeMaster();
  auto early_arc = master.liberty.timing_arc;
  auto late_arc = early_arc;
  for (auto& table : early_arc.delay_tables) {
    std::ranges::fill(table.values, 0.030);
  }
  for (auto& table : early_arc.slew_tables) {
    std::ranges::fill(table.values, 0.090);
  }
  for (auto& table : late_arc.delay_tables) {
    std::ranges::fill(table.values, 0.080);
  }
  for (auto& table : late_arc.slew_tables) {
    std::ranges::fill(table.values, 0.020);
  }
  master.liberty.timing_arc = late_arc;
  master.liberty.timing_arcs = {early_arc, late_arc};
  const auto driver = StageTimingModel::evaluateDriver(master.liberty, {0.05, 0.05}, 0.02, icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(driver);
  EXPECT_DOUBLE_EQ(driver->delay_ns[0], 0.080);
  EXPECT_DOUBLE_EQ(driver->slew_ns[0], 0.020);
  EXPECT_DOUBLE_EQ(driver->worst_slew_ns[0], 0.090);
  EXPECT_FALSE(driver->acceptsSlew({}, 0.05));

  FastStaLibertyCell receiver;
  receiver.slew_lower_threshold_rise = receiver.slew_lower_threshold_fall = 0.30;
  receiver.slew_upper_threshold_rise = receiver.slew_upper_threshold_fall = 0.70;
  constexpr double elmore = 0.01;
  const auto child = StageTimingModel::evaluateChild(*driver, elmore, &receiver);
  const auto expected = icts::FastStaDmpCeff::calcInputPortDelaySlew(0.020, elmore, FastStaTransition::kRise, &receiver);
  EXPECT_DOUBLE_EQ(child.delay_ns[0], 0.080 + expected.wire_delay_ns);
  EXPECT_DOUBLE_EQ(child.slew_ns[0], expected.load_slew_ns);
  const auto downstream = StageTimingModel::evaluateDriver(makeMaster().liberty, child.slew_ns, 0.020, icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(downstream);
  EXPECT_NEAR(downstream->delay_ns[0], 0.04 + 0.10 * 0.020 + 0.20 * expected.load_slew_ns, kTolerance);

  ClockLoad load{.slew_limit_ns = 0.05, .receiver_cell = &receiver};
  const icts::NetParasitics route{.elmore_ns = {elmore}};
  EXPECT_FALSE(icts::clustering::EvaluateNet(*driver, route, std::span(&load, 1U)));
  load.slew_limit_ns = 0.11;
  const auto window = icts::clustering::EvaluateNet(*driver, route, std::span(&load, 1U));
  ASSERT_TRUE(window);
  EXPECT_DOUBLE_EQ(window->max_ns, child.delay_ns[0]);
}

TEST(UnifiedCluster, DirectClosureUsesLeafWaveformAndScopedDriverLimits)
{
  FastStaLibertyCell receiver;
  receiver.slew_lower_threshold_rise = receiver.slew_lower_threshold_fall = 0.30;
  receiver.slew_upper_threshold_rise = receiver.slew_upper_threshold_fall = 0.70;
  ClusterFixture fixture({0, 40}, 4U);
  fixture.input.route_rc.resistance_per_um_ohm = 500.0;
  fixture.addLoad({100, 40}, {.receiver_cell = &receiver});
  auto& input = fixture.input;
  const icts::RouteEstimator routing(input.route_rc, {});
  const auto route = routing.measure(input.source.point, input.loads);
  ASSERT_TRUE(route);
  const auto expected = icts::FastStaDmpCeff::calcInputPortDelaySlew(kSourceSlew, route->elmore_ns[0], FastStaTransition::kRise, &receiver);
  const auto wide = icts::FastStaDmpCeff::calcInputPortDelaySlew(kSourceSlew, route->elmore_ns[0], FastStaTransition::kRise, nullptr);
  input.loads.front().slew_limit_ns = 0.5 * (wide.load_slew_ns + expected.load_slew_ns);
  const auto tier = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(tier);
  const icts::clustering::DriverPlacement placement(*tier, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<icts::clustering::ClusterNode> nodes{{.load = input.loads.front(), .children = {}}};
  icts::clustering::AssignmentWork work;
  const auto closed = icts::clustering::CloseTree(input, routing, placement, *tier, nodes, {0U}, work);
  ASSERT_TRUE(closed);
  EXPECT_EQ(closed->metrics.checked_net_count, 1U);
  EXPECT_NEAR(closed->metrics.arrival_max_ns, expected.wire_delay_ns, kTolerance);

  input.source.liberty = makeMaster().liberty;
  for (auto& table : input.source.liberty->timing_arc.slew_tables) {
    std::ranges::fill(table.values, 0.060);
  }
  input.loads.front().slew_limit_ns = 0.10;
  input.source.electrical.slew_ns = {0.03, 0.03};
  EXPECT_FALSE(ClusterSynthesizer::build(input).summary.success);
  input.source.electrical.slew_ns = {0.10, 0.10};
  input.source.electrical.cap_pf = input.source.cap_limit_pf = 0.009;
  EXPECT_FALSE(ClusterSynthesizer::build(input).summary.success);
}

TEST(UnifiedCluster, LibertyFixedPointAndHandCalculatedFluteElmore)
{
  const auto master = makeMaster();
  const std::array drivers{master};
  const ClockRouteSegmentRc rc{.dbu_per_um = 1,
                               .resistance_per_um_ohm = 2.0,
                               .capacitance_per_um_pf = 0.008,
                               .timing_capacitance_per_um_pf = 0.01,
                               .capacitance_end_pf = 0.001,
                               .timing_capacitance_end_pf = 0.001};
  const auto tier = StageTimingModel::calibrate(drivers, rc, 0.2, 0.5);
  if (!tier) {
    FAIL() << "tier is unavailable";
  }
  const double nominal_load = 0.2;
  const double nominal_slew = (0.02 + 0.20 * nominal_load) / (1.0 - 0.50);
  EXPECT_NEAR(tier->referenceSlew().front(), nominal_slew, kTolerance);
  EXPECT_NEAR(tier->stageDelay(), 0.04 + 0.10 * nominal_load + 0.20 * nominal_slew, kTolerance);
  EXPECT_NEAR(tier->robustSlewLimit(), nominal_slew, kTolerance);
  const auto fo1 = StageTimingModel::evaluateDriver(master.liberty, {kSourceSlew, kSourceSlew}, master.liberty.input_cap_pf, icts::FastStaAnalysisKind::kLate);
  if (!fo1) {
    FAIL() << "FO1 timing is unavailable";
  }
  EXPECT_GT(tier->stageDelay(), fo1->delay_ns.front());
  ASSERT_EQ(tier->masters().size(), 1U);
  EXPECT_NEAR(tier->masters().front().safe_cap_pf, 0.2, kTolerance);
  EXPECT_NEAR(tier->masters().front().safe_wirelength_um, (0.2 - 0.01 - 0.001) / 0.01, kTolerance);
  const auto nldm = StageTimingModel::evaluateDriver(master.liberty, tier->referenceSlew(), 0.12, icts::FastStaAnalysisKind::kLate);
  if (!nldm) {
    FAIL() << "nldm is unavailable";
  }
  EXPECT_NEAR(nldm->delay_ns.front(), tier->masters().front().delay(0.12), kTolerance);
  const auto actual = StageTimingModel::evaluateDriver(master.liberty, {0.08, 0.09}, 0.12, icts::FastStaAnalysisKind::kLate);
  if (!actual) {
    FAIL() << "actual is unavailable";
  }
  EXPECT_NEAR(actual->delay_ns[0], 0.068, kTolerance);
  EXPECT_NEAR(actual->delay_ns[1], 0.070, kTolerance);

  const ClockRouteObstructions empty;
  const RouteEstimator routing(rc, empty);
  const std::array loads{ClockLoad{.access_geom = {.point = {10, 0}}, .pin_cap_pf = 0.05}, ClockLoad{.access_geom = {.point = {20, 0}}, .pin_cap_pf = 0.07},
                         ClockLoad{.access_geom = {.point = {0, 0}}, .pin_cap_pf = 0.01}};
  const auto route = routing.measure({0, 0}, loads);
  if (!route) {
    FAIL() << "route is unavailable";
  }
  EXPECT_NEAR(route->wirelength_um, 20.0, kTolerance);
  EXPECT_NEAR(route->physical_load_pf, 0.292, kTolerance);
  EXPECT_NEAR(route->timing_load_pf, 0.332, kTolerance);
  EXPECT_NEAR(route->elmore_ns[0], 0.00543, kTolerance);
  EXPECT_NEAR(route->elmore_ns[1], 0.00784, kTolerance);
  EXPECT_EQ(route->elmore_ns[2], 0.0);
  const auto child = StageTimingModel::evaluateChild(*nldm, route->elmore_ns[1], &master.liberty);
  EXPECT_NEAR(child.delay_ns.front(), nldm->delay_ns.front() + std::log(2.0) * 0.00784, kTolerance);
}

TEST(UnifiedCluster, PricesSpatialWireLoadsWithTheSameMetalFootprintAsFastSta)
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
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 320, 160}, signals, technology);
  if (!occupancy) {
    FAIL() << "Expected nonempty spatial route fixture";
  }
  const ClockRouteSegmentRc rc{
      .dbu_per_um = 1, .resistance_per_um_ohm = 1.0, .coupling_layer = icts::DescribeClockWireCoupling(technology, 1), .metal_width_um = 2.0};
  const RouteEstimator routing(rc, {}, {}, std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy));
  for (const int offset : {0, 10}) {
    const std::array loads{ClockLoad{.access_geom = {.point = {offset + 7, 5}}, .pin_cap_pf = 0.20}};
    const auto route = routing.measure({offset + 2, 5}, loads);
    if (!route) {
      FAIL() << "Spatial route is unavailable";
    }
    const double demand = offset == 0 ? 10.0 : 20.0;
    const double vertical = 2 * demand / 40.0 * 14 * 0.001;
    const double coplanar = demand / 50.0 * 18 * 0.002;
    const double physical = 0.20 + 14 * 0.001 + 18 * 0.002 + vertical + coplanar;
    EXPECT_DOUBLE_EQ(route->physical_load_pf, physical);
    EXPECT_DOUBLE_EQ(route->timing_load_pf, physical + coplanar);
    // The same geometry can acquire neighbors on both sides and on each adjacent layer.
    const double full_track_load = 0.20 + 14 * 0.001 + 18 * 0.002 + 2 * 14 * 0.001 + 18 * 0.002;
    EXPECT_DOUBLE_EQ(route->fullTrackLoadPf(), full_track_load);
    EXPECT_DOUBLE_EQ(route->elmore_ns.front(), 1e-3 * 5 * (0.20 + (physical + coplanar - 0.20) / 2));
  }
}

TEST(UnifiedCluster, PricesHorizontalAndVerticalWireOnTheirOwnLayers)
{
  auto tech = std::make_shared<icts::ClockWireTechnology>();
  tech->dbu_per_um = 10;
  tech->horizontal_layer = 0;
  tech->vertical_layer = 1;
  tech->layers.resize(2);
  for (std::size_t i = 0; i < tech->layers.size(); ++i) {
    auto& layer = tech->layers[i];
    layer.horizontal = i == 0;
    layer.preferred_pitch_dbu = 5;
    layer.width_dbu = i == 0 ? 2 : 4;
    layer.sheet_resistance_ohm = i == 0 ? 1.0 : 4.0;
    layer.area_capacitance_pf_per_um2 = i == 0 ? 0.01 : 0.02;
    layer.edge_capacitance_pf_per_um = i == 0 ? 0.002 : 0.005;
  }
  const std::array signals{icts::ClockWireRect{0, 0, 120, 30}};
  const auto map = icts::ClockWireOccupancyMap::build({0, 0, 160, 160}, signals, *tech);
  if (!map) {
    FAIL() << "Missing directional occupancy fixture";
  }
  const auto occupancy = std::make_shared<const icts::ClockWireOccupancyMap>(*map);
  ClockRouteSegmentRc rc{.dbu_per_um = 10, .resistance_per_um_ohm = 5.0, .coupling_layer = icts::DescribeClockWireCoupling(*tech, 0), .metal_width_um = 0.2};
  for (const auto width_override : {std::optional<double>{}, std::optional{0.6}}) {
    rc.configured_width_um = width_override;
    const RouteEstimator routing(rc, {}, {}, occupancy, tech);
    for (std::size_t i = 0; i < tech->layers.size(); ++i) {
      const auto& layer = tech->layers[i];
      const Point<int> sink = layer.horizontal ? Point<int>{50, 10} : Point<int>{10, 50};
      const std::array loads{ClockLoad{.access_geom = {.point = sink}, .pin_cap_pf = 0.01}};
      const auto route = routing.measure({10, 10}, loads);
      if (!route) {
        FAIL() << "Missing axis-aligned route";
      }
      const auto width = width_override.value_or(static_cast<double>(layer.width_dbu) / tech->dbu_per_um);
      const double area = width * (4.0 + width);
      const double perimeter = 2.0 * (4.0 + 2.0 * width);
      const auto rho = occupancy->querySegmentOccupancy({10, 10, sink.get_x(), sink.get_y()});
      const auto ground = area * layer.area_capacitance_pf_per_um2 + perimeter * layer.edge_capacitance_pf_per_um;
      const auto coupled = icts::MeasureClockWireCoupling(icts::DescribeClockWireCoupling(*tech, i), rho, area, perimeter);
      const auto wire = ground + coupled.physicalPf() + coupled.coplanar_pf;
      EXPECT_NEAR(route->timing_load_pf, 0.01 + wire, 1e-12);
      EXPECT_NEAR(route->elmore_ns.front(), 1e-3 * 4.0 * layer.sheet_resistance_ohm / width * (0.01 + wire / 2.0), 1e-12);
    }
  }
}

TEST(UnifiedCluster, PricesTerminalAndTurnViaMetalOnPhysicalLayers)
{
  auto tech = std::make_shared<icts::ClockWireTechnology>();
  tech->dbu_per_um = 2;
  tech->horizontal_layer = 1;
  tech->vertical_layer = 2;
  tech->layers.resize(3);
  for (std::size_t i = 0; i < tech->layers.size(); ++i) {
    auto& layer = tech->layers[i];
    layer.id = static_cast<int32_t>(2 * i);
    layer.preferred_pitch_dbu = 2;
    layer.area_capacitance_pf_per_um2 = 0.001 * static_cast<double>(i + 1);
    layer.edge_capacitance_pf_per_um = 0.002 * static_cast<double>(i + 1);
  }
  tech->layers[1].horizontal = true;
  tech->layers[1].tracks.push_back({.vertical = false, .start_dbu = 0, .pitch_dbu = 10, .count = std::nullopt});
  tech->layers[2].tracks.push_back({.vertical = true, .start_dbu = 0, .pitch_dbu = 10, .count = std::nullopt});
  tech->vias = {
      icts::ClockWireVia{.name = {}, .bottom_metal = {{-1, -1, 1, 1}}, .top_metal = {{-1, -1, 1, 1}}},
      icts::ClockWireVia{.name = {}, .bottom_metal = {{-2, -1, 2, 1}}, .top_metal = {{-1, -1, 1, 1}}},
  };
  const std::array signals{icts::ClockWireRect{0, 0, 10, 10}, icts::ClockWireRect{10, 10, 20, 20}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 320, 160}, signals, *tech);
  if (!occupancy) {
    FAIL() << "Expected a spatial occupancy map";
  }
  const auto spatial = std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy);
  const ClockRouteSegmentRc rc{.dbu_per_um = 2};
  const std::array loads{ClockLoad{.access_geom = {.point = {13, 13}, .pin_layers = std::vector<int32_t>{0}}, .pin_cap_pf = 0.020}};
  const std::vector<int32_t> driver_layers{0};
  const RouteEstimator routing(rc, {}, {}, spatial, tech);
  const auto priced = routing.measure({3, 3}, loads, driver_layers);
  const RouteEstimator no_technology(rc, {}, {}, spatial);
  const auto affine = no_technology.measure({3, 3}, loads, driver_layers);
  auto no_vias = std::make_shared<icts::ClockWireTechnology>(*tech);
  no_vias->vias.clear();
  const RouteEstimator no_geometry(rc, {}, {}, spatial, no_vias);
  const auto fallback = no_geometry.measure({3, 3}, loads, driver_layers);
  if (!priced || !affine || !fallback) {
    FAIL() << "Expected an unobstructed diagonal route";
  }

  double physical = affine->physical_load_pf;
  double timing = affine->timing_load_pf;
  const auto add = [&](std::size_t layer, int x, int y, double area, double perimeter) -> void {
    const auto& tech_layer = tech->layers[layer];
    const auto rho = spatial->querySegmentOccupancy({x, y, x, y});
    const auto coplanar = rho.forDirection(tech_layer.horizontal) * perimeter * tech_layer.edge_capacitance_pf_per_um;
    const double above = layer + 1 < tech->layers.size() ? rho.forDirection(tech->layers[layer + 1].horizontal) : 0.0;
    const double below = layer > 0 ? rho.forDirection(tech->layers[layer - 1].horizontal) : 0.0;
    const auto vertical = (above + below) * area * tech_layer.area_capacitance_pf_per_um2;
    const auto cap = tech_layer.area_capacitance_pf_per_um2 * area + tech_layer.edge_capacitance_pf_per_um * perimeter + vertical + coplanar;
    physical += cap;
    timing += cap + coplanar;
  };
  // Driver goes up one layer, the bend switches directions, and the sink
  // descends two layers. The middle layer of that stack has one shared outline.
  add(0, 0, 0, 1.0, 4.0);
  add(1, 0, 0, 1.0, 4.0);
  add(1, 10, 0, 2.0, 6.0);
  add(2, 10, 0, 1.0, 4.0);
  add(0, 10, 10, 1.0, 4.0);
  add(1, 10, 10, 2.0, 6.0);
  add(2, 10, 10, 1.0, 4.0);
  EXPECT_NEAR(priced->physical_load_pf, physical, kTolerance);
  EXPECT_NEAR(priced->timing_load_pf, timing, kTolerance);
  EXPECT_EQ(priced->wirelength_um, affine->wirelength_um);
  EXPECT_EQ(fallback->physical_load_pf, affine->physical_load_pf);
  EXPECT_EQ(fallback->timing_load_pf, affine->timing_load_pf);
}

TEST(UnifiedCluster, SplitsSparseMultiLoadRoutesBeyondCalibratedRepeaterReach)
{
  ClusterFixture fixture({10, 40}, 4U);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.01;
  for (const auto& point : {Point<int>{10, 40}, Point<int>{120, 40}, Point<int>{10, 100}, Point<int>{120, 100}}) {
    fixture.addLoad(point);
    input.loads.back().pin_cap_pf = 0.002;
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  icts::ClockWireTechnology technology;
  technology.dbu_per_um = input.route_rc.dbu_per_um;
  technology.layers.resize(1);
  technology.layers.front().preferred_pitch_dbu = 2;
  technology.layers.front().horizontal = true;
  technology.layers.front().area_capacitance_pf_per_um2 = 0.001;
  const std::array signals{icts::ClockWireRect{390, 390, 400, 400}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 400, 400}, signals, technology);
  if (!timing || !occupancy) {
    FAIL() << "Expected a calibrated sparse fixture";
  }
  input.route_rc.coupling_layer = icts::DescribeClockWireCoupling(technology, 0);
  input.route_rc.metal_width_um = 1.0;
  const RouteEstimator routing(input.route_rc, {}, {}, std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy));
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto route = routing.measure(input.source.point, input.loads);
  if (!route) {
    FAIL() << "Expected unobstructed route";
  }
  const auto& master = timing->masters().front();
  EXPECT_LT(route->timing_load_pf, master.safe_cap_pf);
  EXPECT_GT(route->wirelength_um, master.safe_wirelength_um);
  EXPECT_FALSE(placement.select(input.loads, Polarity::kNonInverted));
  AssignmentWork work;
  ASSERT_EQ(AssignClockLoads(input.loads, routing, master, input.max_fanout, 1U, work).size(), 1U);
  const auto clusters = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, Polarity::kNonInverted}, work);
  if (!clusters) {
    FAIL() << "Expected a legal split";
  }
  ASSERT_EQ(clusters->size(), 2U);
  for (const auto& cluster : *clusters) {
    ASSERT_EQ(cluster.members.size(), 2U);
    if (!cluster.driver) {
      FAIL() << "Expected a driver on each certified branch";
    }
    EXPECT_LE(cluster.driver->route.wirelength_um, master.safe_wirelength_um);
  }
}

TEST(UnifiedCluster, MeasuresMedianLoadedSlewAndWorstEdgeDelayAcrossBuffers)
{
  auto slow = makeMaster(false, 0.12, 2.0);
  slow.liberty.timing_arc.delay_tables.front() = makeTable(FastStaLibertyTableKind::kCellDelay, FastStaTransition::kRise, 1.0);
  const std::array masters{slow, makeMaster(true), makeMaster()};
  const auto stage = MeasureLibraryStageTiming(masters, 0.2, 0.5);
  if (!stage) {
    FAIL() << "Library stage timing is unavailable";
  }
  const auto slew = [](double load) -> double { return (0.02 + 0.20 * load) / (1.0 - 0.50); };
  const auto delay = [&](double load) -> double { return 0.04 + 0.10 * load + 0.20 * slew(load); };
  const double light = 0.12;
  const double heavy = 0.2;
  EXPECT_NEAR(stage->median_slew_ns, std::midpoint(slew(light), slew(heavy)), kTolerance);
  EXPECT_NEAR(stage->median_delay_ns, std::midpoint(2.0 * delay(light), delay(heavy)), kTolerance);
  EXPECT_NEAR(stage->fastest_delay_ns, 0.041, kTolerance);
}

TEST(UnifiedCluster, CalibratesAtTheIsoTransitionLoadAndRespectsBothElectricalCeilings)
{
  const std::array masters{makeMaster()};
  const ClockRouteSegmentRc rc{.dbu_per_um = 1, .resistance_per_um_ohm = 1000.0, .timing_capacitance_per_um_pf = 0.01, .timing_capacitance_end_pf = 0.02};
  const auto slew = [](double load) -> double { return 0.04 + 0.40 * load; };
  const auto delay = [&](double load) -> double { return 0.04 + 0.10 * load + 0.20 * slew(load); };
  const auto physical = MeasureLibraryStageTiming(masters, 0.2, 0.5, &rc);
  const auto cap_limited = MeasureLibraryStageTiming(masters, 0.054, 0.5, &rc);
  const auto slew_limited = MeasureLibraryStageTiming(masters, 0.2, 0.060, &rc);
  if (!physical || !cap_limited || !slew_limited) {
    FAIL() << "Physical stage timing is unavailable";
  }
  EXPECT_NEAR(physical->median_load_pf, 0.2, kTolerance);
  EXPECT_NEAR(physical->median_slew_ns, slew(0.2), kTolerance);
  EXPECT_NEAR(physical->median_delay_ns, delay(0.2), kTolerance);
  EXPECT_NEAR(physical->robust_slew_limit_ns, slew(0.2), kTolerance);
  EXPECT_NEAR(cap_limited->median_slew_ns, slew(0.054), kTolerance);
  EXPECT_NEAR(cap_limited->median_load_pf, 0.054, kTolerance);
  EXPECT_NEAR(cap_limited->median_delay_ns, delay(0.054), kTolerance);
  EXPECT_LE(slew_limited->median_slew_ns, 0.060);
  EXPECT_NEAR(slew_limited->median_load_pf, 0.05, kTolerance);
  EXPECT_NEAR(slew_limited->median_slew_ns, 0.060, kTolerance);
  EXPECT_NEAR(slew_limited->median_delay_ns, delay(0.05), kTolerance);
}

TEST(UnifiedCluster, IsoTransitionUsesTheFastestEqualCapacityBufferAndScalesWithLiberty)
{
  std::array masters{makeMaster(), makeMaster(), makeMaster(true)};
  masters[1].liberty.cell_master = "STRONG";
  for (auto& table : masters[1].liberty.timing_arc.slew_tables) {
    auto value = table.values.begin();
    for (const double slew : table.axes[0].values) {
      for (const double load : table.axes[1].values) {
        *value++ = 0.02 + 0.10 * load + 0.50 * slew;
      }
    }
  }
  constexpr double cap_limit = 0.2;
  constexpr double slew_limit = 0.5;
  constexpr double family_slew = (0.02 + 0.10 * cap_limit) / (1.0 - 0.50);
  const auto stage = MeasureLibraryStageTiming(masters, cap_limit, slew_limit);
  const auto model = StageTimingModel::calibrate(masters, {}, cap_limit, slew_limit);
  if (!stage || !model) {
    FAIL() << "Iso-transition model is unavailable";
  }
  EXPECT_NEAR(stage->robust_slew_limit_ns, family_slew, kTolerance);
  EXPECT_NEAR(stage->median_slew_ns, family_slew, kTolerance);
  EXPECT_NEAR(stage->median_load_pf, std::midpoint(0.1, cap_limit), kTolerance);
  const auto safe_cap = [](const StageTimingModel& timing, const char* name) -> double {
    const auto master = std::ranges::find_if(timing.masters(), [name](const auto& candidate) -> bool { return candidate.driver.liberty.cell_master == name; });
    return master == timing.masters().end() ? 0.0 : master->safe_cap_pf;
  };
  EXPECT_NEAR(safe_cap(*model, "TESTBUF"), 0.1, kTolerance);
  EXPECT_NEAR(safe_cap(*model, "STRONG"), cap_limit, kTolerance);

  constexpr double cap_scale = 3.0;
  constexpr double time_scale = 7.0;
  for (auto& master : masters) {
    auto& cell = master.liberty;
    cell.input_cap_pf *= cap_scale;
    cell.output_cap_limit_pf *= cap_scale;
    cell.input_slew_limit_ns *= time_scale;
    cell.output_slew_limit_ns *= time_scale;
    for (auto* tables : {&cell.timing_arc.delay_tables, &cell.timing_arc.slew_tables}) {
      for (auto& table : *tables) {
        for (auto& axis : table.axes) {
          for (double& knot : axis.values) {
            knot *= axis.kind == FastStaLibertyAxisKind::kInputSlew ? time_scale : cap_scale;
          }
        }
        for (double& value : table.values) {
          value *= time_scale;
        }
      }
    }
  }
  const auto scaled = StageTimingModel::calibrate(masters, {}, cap_scale * cap_limit, time_scale * slew_limit);
  if (!scaled) {
    FAIL() << "Scaled iso-transition model is unavailable";
  }
  EXPECT_NEAR(scaled->robustSlewLimit(), time_scale * model->robustSlewLimit(), kTolerance);
  EXPECT_NEAR(scaled->referenceSlew().front(), time_scale * model->referenceSlew().front(), kTolerance);
  EXPECT_NEAR(scaled->stageDelay(), time_scale * model->stageDelay(), kTolerance);
  EXPECT_NEAR(safe_cap(*scaled, "TESTBUF"), cap_scale * safe_cap(*model, "TESTBUF"), kTolerance);
  EXPECT_NEAR(safe_cap(*scaled, "STRONG"), cap_scale * safe_cap(*model, "STRONG"), kTolerance);
}

TEST(UnifiedCluster, ClipsLoadedSlewToCharacterizedPositiveUnateCeiling)
{
  auto narrow = makeMaster();
  narrow.liberty.input_slew_limit_ns = 0.05;
  auto wide = makeMaster();
  wide.liberty.input_slew_limit_ns = 0.06;
  wide.liberty.cell_master = "WIDE";
  const std::array masters{narrow, makeMaster(true), wide};
  const auto tier = StageTimingModel::calibrate(masters, {.dbu_per_um = 1}, 0.2, 0.5);
  if (!tier) {
    FAIL() << "Timing model is unavailable at the supported reference slew";
  }
  const double load = std::midpoint(0.025, 0.05);
  EXPECT_NEAR(tier->referenceSlew().front(), std::midpoint(0.05, 0.06), kTolerance);
  EXPECT_NEAR(tier->stageDelay(), 0.04 + 0.10 * load + 0.20 * tier->referenceSlew().front(), kTolerance);
  EXPECT_NE(std::ranges::find(tier->masters(), "WIDE", [](const auto& master) -> const std::string& { return master.driver.liberty.cell_master; }),
            tier->masters().end());
}

TEST(UnifiedCluster, GroundedRouteMatchesMaterializedTreeAcrossMetalStrips)
{
  const ClockRouteObstructions obstructions{.vertical_blocked = {{45, 60, 55, 160}, {65, 60, 75, 160}}, .horizontal_blocked = {}, .via_blocked = {}};
  struct ResetObstructions
  {
    ~ResetObstructions() { icts::Router::installClockRouteObstructions({}, {}); }
  };
  const ResetObstructions reset;
  icts::Router::installClockRouteObstructions(obstructions.vertical_blocked, obstructions.horizontal_blocked);

  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .capacitance_per_um_pf = 0.001, .capacitance_end_pf = 0.0001};
  const RouteEstimator routing(rc, obstructions);
  Pin driver("driver", icts::PinType::kOut, {50, 20});
  Pin left("left", icts::PinType::kIn, {20, 120});
  Pin right("right", icts::PinType::kIn, {80, 120});
  Pin coincident("coincident", icts::PinType::kIn, right.get_location());
  icts::Net net("net");
  net.set_driver(&driver);
  net.set_loads({&left, &right, &coincident});
  const std::array loads{
      ClockLoad{.kind = LoadKind::kSinkFF, .access_geom = {.point = left.get_location()}, .pin_cap_pf = 0.005},
      ClockLoad{.kind = LoadKind::kSinkMacro, .access_geom = {.point = right.get_location()}, .pin_cap_pf = 0.006},
      ClockLoad{.kind = LoadKind::kSinkFF, .access_geom = {.point = coincident.get_location()}, .pin_cap_pf = 0.007},
  };
  const auto tree = icts::Router::buildRoutedClockNetTree(net);
  ASSERT_TRUE(tree.validate());
  ASSERT_EQ(tree.edge_count(), 4U);
  double wirelength_um = 0.0;
  double grounded_cap_pf = 0.005 + 0.006 + 0.007;
  for (const auto& edge : tree.get_edges()) {
    const double length = static_cast<double>(edge.routed_distance) / rc.dbu_per_um;
    wirelength_um += length;
    grounded_cap_pf += length * rc.capacitance_per_um_pf + rc.capacitance_end_pf;
  }
  EXPECT_NEAR(wirelength_um, 16.5, kTolerance);
  if (const auto estimated = routing.measure(driver.get_location(), loads); estimated) {
    EXPECT_NEAR(estimated->wirelength_um, wirelength_um, kTolerance);
    EXPECT_NEAR(estimated->physical_load_pf, grounded_cap_pf, kTolerance);
  } else {
    ADD_FAILURE() << "Clustering could not route the same terminals";
  }
}

TEST(UnifiedCluster, IndexedDetourFindsInteriorWallsAndMergesOverlappingBlockages)
{
  const ClockRouteSegmentRc rc{.dbu_per_um = 10};
  const ClockRouteObstructions obstructions{
      .vertical_blocked = {{0, 10, 50, 20}, {40, 12, 90, 25}, {10, 60, 110, 70}, {110, 60, 130, 70}},
      .horizontal_blocked = {},
      .via_blocked = {},
  };
  const RouteEstimator routing(rc, obstructions);
  EXPECT_EQ(routing.detourLowerBound(Point<int>{35, 0}, Point<int>{55, 50}), 70.0);
  EXPECT_EQ(routing.detourLowerBound(Point<int>{55, 50}, Point<int>{35, 0}), 70.0);
  EXPECT_EQ(routing.detourLowerBound(Point<int>{35, 10}, Point<int>{55, 25}), 70.0);
  EXPECT_EQ(routing.detourLowerBound(Point<int>{110, 59}, Point<int>{110, 71}), 0.0);
  EXPECT_EQ(routing.detourLowerBound(Point<int>{89, 0}, Point<int>{89, 50}), 2.0);
  EXPECT_EQ(routing.detourLowerBound(Point<int>{35, 0}, Point<int>{55, 10}), 0.0);
}

TEST(UnifiedCluster, CapacitySeedsAndRefinementKeepBothSidesOfWideWallSeparate)
{
  ClusterFixture fixture({175, 120}, 2U);
  auto& input = fixture.input;
  const icts::ClockWireRect wall{60, 190, 350, 210};
  input.obstructions = {{wall}, {wall}, {}};
  for (const auto y : {185, 215}) {
    fixture.addLoad({175, y});
    fixture.addLoad({218, y});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "timing is unavailable";
  }
  const RouteEstimator open(input.route_rc, {});
  const RouteEstimator blocked(input.route_rc, input.obstructions);
  AssignmentWork open_work;
  AssignmentWork blocked_work;
  const auto open_groups = AssignClockLoads(input.loads, open, timing->masters().front(), input.max_fanout, 2U, open_work);
  const auto blocked_groups = AssignClockLoads(input.loads, blocked, timing->masters().front(), input.max_fanout, 2U, blocked_work);
  ASSERT_EQ(open_groups.size(), 2U);
  ASSERT_EQ(blocked_groups.size(), 2U);
  ASSERT_EQ(open_groups.front().size(), 2U);
  EXPECT_NE(input.loads[open_groups.front()[0]].access_geom.point.get_y(), input.loads[open_groups.front()[1]].access_geom.point.get_y());
  for (const auto& group : blocked_groups) {
    ASSERT_EQ(group.size(), 2U);
    EXPECT_EQ(input.loads[group[0]].access_geom.point.get_y(), input.loads[group[1]].access_geom.point.get_y());
  }
  EXPECT_GT(blocked_work.nearest_queries, 0U);
}

TEST(UnifiedCluster, ElectricallyRequiredSplitFollowsWideMacroWall)
{
  ClusterFixture fixture({175, 120}, 4U);
  auto& input = fixture.input;
  const icts::ClockWireRect wall{60, 190, 350, 210};
  input.obstructions = {{wall}, {wall}, {}};
  input.placement.blockages.push_back({.bounds = {60, 190, 350, 210}, .max_density = std::nullopt});
  input.route_rc.capacitance_per_um_pf = 0.01;
  input.route_rc.timing_capacitance_per_um_pf = 0.01;
  for (const auto y : {185, 215}) {
    fixture.addLoad({175, y});
    fixture.addLoad({218, y});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "timing is unavailable";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const icts::clustering::ClusterLevelOptions options{input.max_fanout, input.source.polarity};
  AssignmentWork seed_work;
  ASSERT_EQ(AssignClockLoads(input.loads, routing, timing->masters().front(), input.max_fanout, 1U, seed_work).size(), 1U);
  EXPECT_FALSE(placement.select(input.loads, input.source.polarity));
  AssignmentWork work;
  const auto result = BuildClusterLevel(input.loads, *timing, routing, placement, options, work);
  if (!result) {
    FAIL() << "cluster level is unavailable";
  }
  ASSERT_EQ(result->size(), 2U);
  for (const auto& cluster : *result) {
    ASSERT_EQ(cluster.members.size(), 2U);
    EXPECT_EQ(input.loads[cluster.members[0]].access_geom.point.get_y(), input.loads[cluster.members[1]].access_geom.point.get_y());
    EXPECT_TRUE(cluster.driver);
  }
}

TEST(UnifiedCluster, InfeasibleTrunkSplitsAlongTheWallDespiteInterleavedArrival)
{
  ClusterFixture fixture({175, 120}, 4U);
  auto& input = fixture.input;
  const icts::ClockWireRect wall{60, 190, 350, 210};
  input.obstructions = {{wall}, {wall}, {}};
  input.placement.blockages.push_back({.bounds = {60, 190, 350, 210}, .max_density = std::nullopt});
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.01;
  for (const auto y : {185, 215}) {
    fixture.addLoad({175, y}, {.kind = LoadKind::kExistingClockBranch});
    fixture.addLoad({218, y}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.3, .arrival_max_ns = 0.3});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected trunk timing";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  AssignmentWork seed_work;
  ASSERT_EQ(AssignClockLoads(input.loads, routing, timing->masters().front(), input.max_fanout, 1U, seed_work).size(), 1U);
  ASSERT_FALSE(placement.select(input.loads, input.source.polarity));

  AssignmentWork work;
  const auto result = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, input.source.polarity}, work);
  if (!result) {
    FAIL() << "Expected feasible geometric split";
  }
  ASSERT_EQ(result->size(), 2U);
  for (const auto& cluster : *result) {
    ASSERT_EQ(cluster.members.size(), 2U);
    ASSERT_TRUE(cluster.driver);
    EXPECT_EQ(input.loads[cluster.members[0]].access_geom.point.get_y(), input.loads[cluster.members[1]].access_geom.point.get_y());
  }
}

TEST(UnifiedCluster, LoadDerivedLateWeightedAnchorAndMinimumSafeMaster)
{
  ClusterFixture fixture({0, 40}, 4U);
  fixture.addLoad({100, 40});
  fixture.addLoad({120, 40});
  fixture.addLoad({140, 40}, {.arrival_min_ns = 0.1, .arrival_max_ns = 0.1});
  const auto& input = fixture.input;
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto anchors = MakeDriverAnchors(input.loads, routing);
  ASSERT_EQ(anchors.size(), 2U);
  EXPECT_EQ(anchors[0].kind, AnchorKind::kMedian);
  EXPECT_EQ(anchors[0].point, Point<int>(120, 40));
  EXPECT_EQ(anchors[1].kind, AnchorKind::kLateWeighted);
  EXPECT_EQ(anchors[1].point, Point<int>(140, 40));

  auto weak = makeMaster(false, 0.025);
  weak.liberty.cell_master = "WEAK";
  const std::array masters{weak, makeMaster()};
  const auto timing = StageTimingModel::calibrate(masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "timing is unavailable";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto selected = placement.select(input.loads, Polarity::kNonInverted);
  if (!selected) {
    FAIL() << "selected is unavailable";
  }
  EXPECT_EQ(selected->master->driver.liberty.cell_master, "TESTBUF");
  EXPECT_LE(selected->route.physical_load_pf, selected->master->safe_cap_pf);
  auto fast = makeMaster(false, 0.2, 0.7);
  fast.liberty.cell_master = "X12";
  fast.liberty.area_um2 = 1.5;
  weak.liberty.cell_master = "X8";
  weak.liberty.output_cap_limit_pf = 0.05;
  const std::array speed_options{weak, fast};
  const auto speed_model = StageTimingModel::calibrate(speed_options, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!speed_model) {
    FAIL() << "sizing model is unavailable";
  }
  const DriverPlacement speed_placement(*speed_model, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto resized = speed_placement.select(input.loads, Polarity::kNonInverted);
  if (!resized) {
    FAIL() << "no legal sizing candidate";
  }
  EXPECT_EQ(resized->master->driver.liberty.cell_master, "X8");

  auto trunks = input.loads;
  for (auto& load : trunks) {
    load.kind = LoadKind::kBuiltBuffer;
    load.sink_weight = 16U;
  }
  const auto trunk = speed_placement.select(trunks, Polarity::kNonInverted);
  if (!trunk) {
    FAIL() << "no legal trunk sizing candidate";
  }
  EXPECT_EQ(trunk->master->driver.liberty.cell_master, "X8");
  EXPECT_DOUBLE_EQ(trunk->load.arrival_max_ns, resized->load.arrival_max_ns);
}

TEST(UnifiedCluster, KeepsCompactDriversAndUpgradesOrSplitsWideMultiLoadClusters)
{
  ClusterFixture fixture({40, 40}, 4U, 440);
  auto& input = fixture.input;
  fixture.addLoad({40, 40});
  fixture.addLoad({60, 40});
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.005;
  auto strong = makeMaster();
  strong.liberty.cell_master = "STRONG";
  strong.liberty.area_um2 = 2.0;
  for (auto* master : {&input.masters.front(), &strong}) {
    const double slope = master == &strong ? 1.3 : 2.0;
    for (auto& table : master->liberty.timing_arc.slew_tables) {
      table.values.clear();
      for (std::size_t slew = 0; slew < table.axes[0].values.size(); ++slew) {
        for (const double cap : table.axes[1].values) {
          table.values.push_back(0.02 + slope * cap);
        }
      }
    }
  }
  input.masters.push_back(strong);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected timing";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);

  const auto compact = placement.select(input.loads, Polarity::kNonInverted);
  if (!compact) {
    FAIL() << "Expected compact";
  }
  EXPECT_EQ(compact->master->driver.liberty.cell_master, "TESTBUF");

  input.loads.back().access_geom.point = {270, 40};
  const auto wide = placement.select(input.loads, Polarity::kNonInverted);
  if (!wide) {
    FAIL() << "Expected wide";
  }
  EXPECT_EQ(wide->master->driver.liberty.cell_master, "STRONG");
  const auto weak_timing
      = StageTimingModel::evaluateDriver(input.masters.front().liberty, timing->referenceSlew(), wide->route.timing_load_pf, icts::FastStaAnalysisKind::kLate);
  if (!weak_timing) {
    FAIL() << "Expected weak timing";
  }
  EXPECT_GT(std::ranges::max(weak_timing->slew_ns), timing->robustSlewLimit());
  auto trunks = input.loads;
  for (auto& trunk : trunks) {
    trunk.kind = LoadKind::kBuiltBuffer;
    trunk.sink_weight = 16U;
  }
  const auto wide_trunk = placement.select(trunks, Polarity::kNonInverted);
  if (!wide_trunk) {
    FAIL() << "Expected wide trunk";
  }
  EXPECT_EQ(wide_trunk->master->driver.liberty.cell_master, "STRONG");

  for (const auto& [area, delay_factor, expected] : {std::tuple{2.0, 1.0, 2U}, std::tuple{1.5, 1.0, 1U}, std::tuple{2.0, 0.5, 2U}, std::tuple{2.5, 0.5, 2U}}) {
    auto masters = input.masters;
    masters.back().liberty.area_um2 = area;
    for (auto& table : masters.back().liberty.timing_arc.delay_tables) {
      for (auto& delay : table.values) {
        delay *= delay_factor;
      }
    }
    const auto model = StageTimingModel::calibrate(masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    if (!model) {
      FAIL() << "Expected leaf sizing model";
    }
    const DriverPlacement trial(*model, routing, input.placement, input.source.point, input.max_slew_ns);
    const auto merged = trial.select(input.loads, Polarity::kNonInverted);
    if (!merged) {
      FAIL() << "Expected legal merged leaf";
    }
    EXPECT_EQ(merged->master->driver.liberty.area_um2, area);
    AssignmentWork work;
    const auto leaves = BuildClusterLevel(input.loads, *model, routing, trial, {input.max_fanout, Polarity::kNonInverted}, work);
    if (!leaves) {
      FAIL() << "Expected legal leaf level";
    }
    EXPECT_EQ(leaves->size(), expected) << area << ' ' << delay_factor;
    double split_area = 0.0;
    double split_wire = 0.0;
    double split_arrival = 0.0;
    for (const auto& leaf : *leaves) {
      if (!leaf.driver) {
        FAIL() << "Expected placed leaf driver";
      }
      EXPECT_EQ(leaf.driver->master->driver.liberty.area_um2, expected == 2U ? 1.0 : area);
      split_area += leaf.driver->master->driver.liberty.area_um2;
      split_wire += leaf.driver->route.wirelength_um;
      split_arrival = std::max(split_arrival, leaf.driver->load.arrival_max_ns);
      EXPECT_LE(leaf.driver->route.timing_load_pf, leaf.driver->master->safe_cap_pf);
    }
    if (expected == 2U && delay_factor < 1.0) {
      EXPECT_LE(split_area, merged->master->driver.liberty.area_um2);
      EXPECT_LT(split_wire, merged->route.wirelength_um);
      EXPECT_GT(split_arrival, merged->load.arrival_max_ns);
    }
  }

  input.loads.back().access_geom.point = {410, 40};
  EXPECT_FALSE(placement.select(input.loads, Polarity::kNonInverted));
  AssignmentWork work;
  const auto split = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, Polarity::kNonInverted}, work);
  if (!split) {
    FAIL() << "Expected split";
  }
  ASSERT_EQ(split->size(), 2U);
  for (const auto& cluster : *split) {
    EXPECT_EQ(cluster.members.size(), 1U);
    EXPECT_TRUE(cluster.driver);
  }

  input.loads.front().pin_cap_pf = 0.19;
  const auto single = placement.select(std::span(input.loads).first(1U), Polarity::kNonInverted);
  if (!single) {
    FAIL() << "Expected single";
  }
  EXPECT_EQ(single->master->driver.liberty.cell_master, "STRONG");
  EXPECT_LE(single->route.timing_load_pf, single->master->safe_cap_pf);
  const auto single_timing = StageTimingModel::evaluateDriver(single->master->driver.liberty, timing->referenceSlew(), single->route.timing_load_pf,
                                                              icts::FastStaAnalysisKind::kLate);
  if (!single_timing) {
    FAIL() << "Expected single timing";
  }
  EXPECT_LE(std::ranges::max(single_timing->slew_ns), timing->robustSlewLimit());
}

TEST(UnifiedCluster, SplitsBimodalLeavesAtTheLargestGapWhenAreaAndWireDecrease)
{
  for (const std::size_t left_count : {15U, 11U}) {
    SCOPED_TRACE(left_count);
    ClusterFixture fixture({40, 40}, 16U);
    auto& input = fixture.input;
    for (std::size_t i = 0; i < input.max_fanout; ++i) {
      fixture.addLoad({i < left_count ? 40 + static_cast<int>(i) : 270 + static_cast<int>(i - left_count), 40});
      input.loads.back().pin_cap_pf = 0.004;
    }
    input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.003;
    input.masters.front().liberty.output_cap_limit_pf = 0.075;
    auto strong = makeMaster();
    strong.liberty.cell_master = "STRONG";
    strong.liberty.area_um2 = 2.5;
    input.masters.push_back(strong);
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    if (!timing) {
      FAIL() << "Expected a calibrated timing model";
    }
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    const auto original = placement.select(input.loads, Polarity::kNonInverted);
    if (!original) {
      FAIL() << "Expected a feasible unsplit leaf";
    }
    EXPECT_DOUBLE_EQ(original->master->driver.liberty.area_um2, strong.liberty.area_um2);

    AssignmentWork work;
    const auto leaves = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, Polarity::kNonInverted}, work);
    if (!leaves) {
      FAIL() << "Expected a feasible split leaf level";
    }
    ASSERT_EQ(leaves->size(), 2U);
    EXPECT_EQ(leaves->front().members.size(), left_count);
    EXPECT_EQ(leaves->back().members.size(), input.loads.size() - left_count);
    EXPECT_TRUE(std::ranges::all_of(leaves->front().members, [left_count](auto member) -> bool { return member < left_count; }));
    EXPECT_TRUE(std::ranges::all_of(leaves->back().members, [left_count](auto member) -> bool { return member >= left_count; }));
    const auto& left_driver = leaves->front().driver;
    const auto& right_driver = leaves->back().driver;
    if (!left_driver || !right_driver) {
      FAIL() << "Expected two certified leaf drivers";
    }
    const auto& lhs = *left_driver;
    const auto& rhs = *right_driver;
    EXPECT_LT(lhs.master->driver.liberty.area_um2 + rhs.master->driver.liberty.area_um2, original->master->driver.liberty.area_um2);
    EXPECT_LT(lhs.route.wirelength_um + rhs.route.wirelength_um, original->route.wirelength_um);
  }
}

TEST(UnifiedCluster, LargestGapSeedAvoidsAnUpsizedLeaf)
{
  ClusterFixture fixture({40, 40}, 4U);
  auto& input = fixture.input;
  for (const int x : {40, 40, 140, 150, 160, 170}) {
    fixture.addLoad({x, 40});
    if (x <= 140) {
      input.loads.back().arrival_min_ns = input.loads.back().arrival_max_ns = 0.3;
    }
  }
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.003;
  input.masters.front().liberty.output_cap_limit_pf = 0.055;
  auto strong = makeMaster();
  strong.liberty.cell_master = "STRONG";
  strong.liberty.area_um2 = 1.5;
  input.masters.push_back(strong);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto source = placement.select(std::span(input.loads).first(3), Polarity::kNonInverted);
  const auto receiver = placement.select(std::span(input.loads).last(3), Polarity::kNonInverted);
  if (!source || !receiver) {
    FAIL() << "Expected two feasible incumbent leaf drivers";
  }
  EXPECT_DOUBLE_EQ(source->master->driver.liberty.area_um2, strong.liberty.area_um2);
  EXPECT_DOUBLE_EQ(receiver->master->driver.liberty.area_um2, input.masters.front().liberty.area_um2);

  AssignmentWork assignment_work;
  const auto assigned = AssignClockLoads(input.loads, routing, timing->masters().back(), input.max_fanout, 2U, assignment_work);
  ASSERT_EQ(assigned.size(), 2U);
  ASSERT_EQ(assigned.front().size(), 2U);
  EXPECT_TRUE(std::ranges::all_of(assigned.front(), [](auto member) -> bool { return member < 2U; }));

  auto trunk_loads = input.loads;
  trunk_loads.front().kind = LoadKind::kBuiltBuffer;
  AssignmentWork trunk_work;
  const auto trunk_groups = AssignClockLoads(trunk_loads, routing, timing->masters().back(), input.max_fanout, 2U, trunk_work);
  ASSERT_EQ(trunk_groups.size(), 2U);
  EXPECT_TRUE(std::ranges::is_permutation(trunk_groups.front(), std::array{0U, 1U, 2U}));
  EXPECT_TRUE(std::ranges::is_permutation(trunk_groups.back(), std::array{3U, 4U, 5U}));

  AssignmentWork work;
  const auto leaves = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, Polarity::kNonInverted, 2U}, work);
  if (!leaves) {
    FAIL() << "Expected a feasible rebalanced leaf level";
  }
  ASSERT_EQ(leaves->size(), 2U);
  const auto destination = std::ranges::find_if(*leaves, [](const auto& leaf) -> bool { return leaf.members.size() == 4U; });
  ASSERT_NE(destination, leaves->end());
  EXPECT_TRUE(std::ranges::all_of(destination->members, [](auto member) -> bool { return member >= 2U; }));
  const auto& left_driver = leaves->front().driver;
  const auto& right_driver = leaves->back().driver;
  if (!left_driver || !right_driver) {
    FAIL() << "Expected two certified leaf drivers after rebalancing";
  }
  const auto& lhs = *left_driver;
  const auto& rhs = *right_driver;
  EXPECT_LT(lhs.master->driver.liberty.area_um2 + rhs.master->driver.liberty.area_um2,
            source->master->driver.liberty.area_um2 + receiver->master->driver.liberty.area_um2);
  EXPECT_LE(lhs.route.wirelength_um + rhs.route.wirelength_um, source->route.wirelength_um + receiver->route.wirelength_um);
}

TEST(UnifiedCluster, LargestGapSeedAvoidsAnUpsizedLeafWithTwoBoundarySinks)
{
  ClusterFixture fixture({40, 40}, 6U);
  auto& input = fixture.input;
  for (const int x : {40, 40, 140, 140, 150, 160, 170, 180}) {
    fixture.addLoad({x, 40});
    auto& load = input.loads.back();
    load.pin_cap_pf = x == 40 ? 0.01 : 0.006;
    if (x <= 140) {
      load.arrival_min_ns = load.arrival_max_ns = 0.3;
    }
  }
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.003;
  input.masters.front().liberty.output_cap_limit_pf = 0.055;
  auto strong = makeMaster();
  strong.liberty.cell_master = "STRONG";
  strong.liberty.area_um2 = 1.5;
  input.masters.push_back(strong);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto source_after_one_move = placement.select(std::span(input.loads).first(3), Polarity::kNonInverted);
  if (!source_after_one_move) {
    FAIL() << "Expected a feasible donor after one boundary sink leaves";
  }
  EXPECT_DOUBLE_EQ(source_after_one_move->master->driver.liberty.area_um2, strong.liberty.area_um2);

  AssignmentWork assignment_work;
  const auto assigned = AssignClockLoads(input.loads, routing, timing->masters().back(), input.max_fanout, 2U, assignment_work);
  ASSERT_EQ(assigned.size(), 2U);
  ASSERT_EQ(assigned.front().size(), 2U);
  EXPECT_TRUE(std::ranges::all_of(assigned.front(), [](auto member) -> bool { return member < 2U; }));
  AssignmentWork work;
  const auto leaves = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, Polarity::kNonInverted, 2U}, work);
  if (!leaves) {
    FAIL() << "Expected two feasible leaves after repartitioning";
  }
  ASSERT_EQ(leaves->size(), 2U);
  const auto destination = std::ranges::find_if(*leaves, [](const auto& leaf) -> bool { return leaf.members.size() == 6U; });
  ASSERT_NE(destination, leaves->end());
  EXPECT_TRUE(std::ranges::all_of(destination->members, [](auto member) -> bool { return member >= 2U; }));
  for (const auto& leaf : *leaves) {
    const auto& driver = leaf.driver;
    if (!driver) {
      FAIL() << "Expected certified leaf drivers";
    }
    EXPECT_DOUBLE_EQ(driver->master->driver.liberty.area_um2, input.masters.front().liberty.area_um2);
  }
}

TEST(UnifiedCluster, KeepsDenseGridLeavesCompact)
{
  constexpr unsigned fanout = 16U;
  ClusterFixture fixture({0, 0}, fanout);
  auto& input = fixture.input;
  for (int y = 0; y < 16; ++y) {
    for (int x = 0; x < 16; ++x) {
      fixture.addLoad({20 + 20 * x, 20 + 20 * y});
    }
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected test timing calibration";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  AssignmentWork work;
  const auto clusters = BuildClusterLevel(input.loads, *timing, routing, placement, {.max_fanout = fanout}, work);
  if (!clusters) {
    FAIL() << "Expected cluster level construction";
  }
  ASSERT_EQ(clusters->size(), 16U);

  double total_wirelength = 0.0;
  std::vector<icts::Rect<int>> boxes;
  for (const auto& cluster : *clusters) {
    if (!cluster.driver) {
      FAIL() << "Expected cluster driver placement";
    }
    EXPECT_EQ(cluster.members.size(), fanout);
    total_wirelength += cluster.driver->route.wirelength_um;
    const auto x = [&](std::size_t index) -> int { return input.loads[index].access_geom.point.get_x(); };
    const auto y = [&](std::size_t index) -> int { return input.loads[index].access_geom.point.get_y(); };
    const auto [left, right] = std::ranges::minmax(cluster.members, {}, x);
    const auto [bottom, top] = std::ranges::minmax(cluster.members, {}, y);
    EXPECT_LE(x(right) - x(left), 60);
    EXPECT_LE(y(top) - y(bottom), 60);
    boxes.emplace_back(x(left), y(bottom), x(right), y(top));
  }
  for (std::size_t i = 0U; i < boxes.size(); ++i) {
    for (const auto& other : std::span(boxes).first(i)) {
      const auto& box = boxes[i];
      const bool overlap_x = std::max(box.get_min_x(), other.get_min_x()) < std::min(box.get_max_x(), other.get_max_x());
      const bool overlap_y = std::max(box.get_min_y(), other.get_min_y()) < std::min(box.get_max_y(), other.get_max_y());
      EXPECT_FALSE(overlap_x && overlap_y);
    }
  }
  // 16 rectilinear trees with 15 grid edges of 2 um each.
  EXPECT_NEAR(total_wirelength, 480.0, kTolerance);
}

TEST(UnifiedCluster, RepairRejectsElectricallyLegalButStretchedLeafDistribution)
{
  constexpr unsigned fanout = 4U;
  ClusterFixture fixture({0, 40}, fanout, 500);
  auto& input = fixture.input;
  input.max_cap_pf = 0.0635;
  input.route_rc.capacitance_per_um_pf = 0.0006;
  input.route_rc.timing_capacitance_per_um_pf = 0.0006;
  for (const int x : {20, 22, 24, 120, 122, 300, 302, 400, 402, 404}) {
    fixture.addLoad({x, 40});
    input.loads.back().pin_cap_pf = (x >= 120 && x <= 302) ? 0.016 : 0.008;
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected test timing calibration";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  // Splitting the oversized middle seed leaves two underfilled groups. A
  // receiver has a spare slot and can drive the stretched net electrically.
  const auto stretched = placement.select(std::span(input.loads).first(4U), Polarity::kNonInverted);
  if (!stretched) {
    FAIL() << "Expected electrically feasible stretched route";
  }
  EXPECT_NEAR(stretched->route.wirelength_um, 10.0, kTolerance);
  const auto right = std::span(input.loads).last(3U);
  std::vector<ClockLoad> far_receiver(right.begin(), right.end());
  far_receiver.push_back(input.loads[4]);
  EXPECT_TRUE(placement.select(far_receiver, Polarity::kNonInverted));

  AssignmentWork work;
  const auto clusters = BuildClusterLevel(input.loads, *timing, routing, placement, {.max_fanout = fanout}, work);
  if (!clusters) {
    FAIL() << "Expected cluster level construction";
  }
  ASSERT_EQ(clusters->size(), 4U);
  std::vector<std::size_t> fanouts;
  for (const auto& cluster : *clusters) {
    if (!cluster.driver) {
      FAIL() << "Expected cluster driver placement";
    }
    EXPECT_LE(cluster.driver->route.wirelength_um, 0.4);
    fanouts.push_back(cluster.members.size());
  }
  std::ranges::sort(fanouts);
  EXPECT_EQ(fanouts, (std::vector<std::size_t>{2U, 2U, 3U, 3U}));
}

TEST(UnifiedCluster, KeepsContinuousArrivalCohortTogetherAndDefersLateSubtree)
{
  for (const bool has_delayed_subtree : {false, true}) {
    ClusterFixture fixture({0, 40}, 16U, 1000);
    for (int index = 0; index < 500; ++index) {
      // Adjacent physical loads have different arrivals across the full spread.
      const double delay = 0.100 + 0.140 * ((index * 137) % 500) / 499.0;
      fixture.addLoad({20 + 8 * (index % 25), 40 + 10 * (index / 25)}, {.arrival_min_ns = delay, .arrival_max_ns = delay});
    }
    if (has_delayed_subtree) {
      fixture.addLoad({118, 120}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.350, .arrival_max_ns = 0.350, .sink_weight = 25U});
    }
    ClusterSynthMetrics metrics;
    const auto tree = ClusterSynthesizer::build(fixture.input, &metrics);
    ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
    ASSERT_EQ(metrics.depths.size(), fixture.input.loads.size());
    EXPECT_EQ(metrics.leaf_fanouts.size(), 32U);
    EXPECT_EQ(metrics.internal_fanouts.size(), 2U);
    const auto depths = std::span(metrics.depths).first(500U);
    const auto [min_depth, max_depth] = std::ranges::minmax(depths);
    EXPECT_LE(max_depth - min_depth, has_delayed_subtree ? 1U : 0U);
    EXPECT_LE(max_depth, 3U);
    if (has_delayed_subtree) {
      EXPECT_EQ(metrics.depths.back(), 0U);
      EXPECT_LT(metrics.depths.back(), min_depth);
      EXPECT_EQ(metrics.terminal_count, 525U);
    }
  }
}

TEST(UnifiedCluster, ClosesSingleEarlyOutlierWithoutUnaryAscent)
{
  ClusterFixture fixture({0, 40}, 4U);
  fixture.addLoad({20, 40});
  fixture.addLoad({30, 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.350, .arrival_max_ns = 0.350, .sink_weight = 25U});
  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_EQ(metrics.depths.front(), 1U);
  EXPECT_EQ(metrics.depths.back(), 0U);
}

TEST(UnifiedCluster, ClustersFrontierWithinOneLoadedStageWithoutExtraTrunks)
{
  ClusterFixture fixture({0, 40}, 4U);
  for (int group = 0; group < 2; ++group) {
    for (int index = 0; index < 4; ++index) {
      const double arrival = index == 0 ? 0.0 : 0.05;
      fixture.addLoad({20 + group * 100 + index * 3, 40},
                      {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = arrival, .arrival_max_ns = arrival, .sink_weight = 2U});
    }
  }
  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_EQ(metrics.depths, std::vector<std::size_t>(8U, 1U));
  EXPECT_EQ(tree.output.inserted_insts.size(), 2U);
  for (const auto& net : tree.output.inserted_nets) {
    EXPECT_EQ(net->get_loads().size(), 4U);
  }
}

TEST(UnifiedCluster, ClosesContinuousArrivalBandsWithLocalHubs)
{
  ClusterFixture fixture({0, 40}, 4U);
  const auto& input = fixture.input;
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a legal timing model";
  }
  for (int group = 0; group < 2; ++group) {
    for (int index = 0; index < 4; ++index) {
      const double arrival = (group * 4 + index) * timing->stageDelay() / 2.0;
      fixture.addLoad({20 + group * 100 + index * 3, 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = arrival, .arrival_max_ns = arrival});
    }
  }
  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_EQ(metrics.terminal_count, input.loads.size());
  // Eight inputs need two hubs at fanout four, even with direct promotion.
  EXPECT_EQ(tree.output.tree_output.root_input_pins.size(), 2U);
  EXPECT_TRUE(std::ranges::all_of(metrics.depths, [](auto depth) -> bool { return depth == 1U; }));
  EXPECT_LT(metrics.arrival_max_ns - input.loads.back().arrival_max_ns, timing->stageDelay());
  EXPECT_NEAR(metrics.arrival_max_ns - metrics.arrival_min_ns, input.loads.back().arrival_max_ns - input.loads.front().arrival_min_ns, kTolerance);
  EXPECT_EQ(tree.output.inserted_insts.size(), 2U);
  for (const auto& net : tree.output.inserted_nets) {
    const auto& loads = net->get_loads();
    ASSERT_GE(loads.size(), 2U);
    EXPECT_LE(loads.size(), input.max_fanout);
    const auto x = [](const auto* pin) -> int { return pin->get_location().get_x(); };
    const auto [left, right] = std::ranges::minmax(loads, {}, x);
    EXPECT_LE(x(right) - x(left), x(input.loads[3].pin) - x(input.loads.front().pin));
  }
}

TEST(UnifiedCluster, ClosesUniformDepthAndCertifiedFinalDriverLevel)
{
  ClusterFixture fixture({0, 40}, 4U);
  fixture.input.source.cap_limit_pf = 0.015;
  for (int index = 0; index < 8; ++index) {
    fixture.addLoad({20 + index * 5, 40});
  }
  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_EQ(metrics.depths, std::vector<std::size_t>(8U, 2U));
  EXPECT_EQ(metrics.leaf_fanouts, (std::vector<std::size_t>{4U, 4U}));
  EXPECT_EQ(metrics.internal_fanouts, (std::vector<std::size_t>{2U}));
  EXPECT_EQ(tree.output.inserted_insts.size(), 3U);
  ASSERT_EQ(tree.output.tree_output.root_input_pins.size(), 1U);
  EXPECT_EQ(tree.output.tree_output.root_net, fixture.input.root_net);
  EXPECT_NEAR(metrics.arrival_max_ns - metrics.arrival_min_ns, 0.0, kTolerance);
  EXPECT_NEAR(metrics.arrival_max_ns, 0.104, kTolerance);
}

TEST(UnifiedCluster, MatchesLatePreExistingAndEnforcesInvertedPhase)
{
  ClusterFixture fixture({0, 40}, 4U);
  // Three equal loads on a buffer at the reference slew contribute 0.0518 ns.
  for (int index = 0; index < 6; ++index) {
    fixture.addLoad({20 + (index % 3) * 3 + (index / 3) * 100, 40});
  }
  auto* late = fixture.addLoad({210, 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.0518, .arrival_max_ns = 0.0518, .sink_weight = 9U});
  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_EQ(metrics.depths, (std::vector<std::size_t>{1U, 1U, 1U, 1U, 1U, 1U, 0U}));
  EXPECT_EQ(tree.output.inserted_insts.size(), 2U);
  EXPECT_EQ(metrics.terminal_count, 15U);
  EXPECT_NEAR(metrics.arrival_max_ns - metrics.arrival_min_ns, 0.0, kTolerance);
  EXPECT_NE(std::ranges::find(tree.output.tree_output.root_input_pins, late), tree.output.tree_output.root_input_pins.end());

  ClusterFixture mixed({0, 40}, 4U);
  auto* normal = mixed.addLoad({20, 40});
  auto* inverted = mixed.addLoad(
      {100, 40},
      {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.001, .arrival_max_ns = 0.001, .polarity = Polarity::kInverted, .sink_weight = 3U});
  const auto illegal = ClusterSynthesizer::build(mixed.input);
  EXPECT_FALSE(illegal.summary.success);
  EXPECT_TRUE(illegal.output.inserted_insts.empty());
  EXPECT_EQ(inverted->get_net(), mixed.input.root_net);
  mixed.input.masters.push_back(makeMaster(true));
  const auto corrected = ClusterSynthesizer::build(mixed.input);
  ASSERT_TRUE(corrected.summary.success) << corrected.summary.failure_reason;
  ASSERT_EQ(corrected.output.propagation_arcs.size(), 2U);
  const auto correction = std::ranges::find(corrected.output.propagation_arcs, icts::ClockPropagationKind::kInverter, &icts::ClockPropagationArc::kind);
  ASSERT_NE(correction, corrected.output.propagation_arcs.end());
  EXPECT_EQ(correction->output_pin->get_net()->get_loads(), std::vector<Pin*>{inverted});
  const auto leaf = std::ranges::find(corrected.output.propagation_arcs, icts::ClockPropagationKind::kBuffer, &icts::ClockPropagationArc::kind);
  ASSERT_NE(leaf, corrected.output.propagation_arcs.end());
  EXPECT_EQ(leaf->output_pin->get_net()->get_loads(), std::vector<Pin*>{normal});
  EXPECT_EQ(std::ranges::find(corrected.output.tree_output.root_input_pins, normal), corrected.output.tree_output.root_input_pins.end());

  ClusterFixture aligned({0, 40}, 4U);
  aligned.input.masters.push_back(makeMaster(true));
  auto* late_normal
      = aligned.addLoad({20, 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.0497, .arrival_max_ns = 0.0497, .sink_weight = 7U});
  auto* early_inverted = aligned.addLoad({100, 40}, {.kind = LoadKind::kExistingClockBranch, .polarity = Polarity::kInverted});
  const auto phase_only = ClusterSynthesizer::build(aligned.input, &metrics);
  ASSERT_TRUE(phase_only.summary.success) << phase_only.summary.failure_reason;
  ASSERT_EQ(phase_only.output.propagation_arcs.size(), 1U);
  EXPECT_EQ(phase_only.output.propagation_arcs.front().kind, icts::ClockPropagationKind::kInverter);
  EXPECT_EQ(phase_only.output.tree_output.root_input_pin, phase_only.output.propagation_arcs.front().input_pin);
  EXPECT_EQ(phase_only.output.inserted_nets.front()->get_loads(), std::vector<Pin*>{early_inverted});
  EXPECT_NE(std::ranges::find(phase_only.output.tree_output.root_input_pins, late_normal), phase_only.output.tree_output.root_input_pins.end());
  EXPECT_EQ(metrics.depths, (std::vector<std::size_t>{0U, 1U}));
  EXPECT_NEAR(metrics.arrival_max_ns - metrics.arrival_min_ns, 0.0001, kTolerance);
}

TEST(UnifiedCluster, SplitsWhenExactBranchSlewExceedsTheSinkLimit)
{
  ClusterFixture fixture({150, 0}, 8U);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.025;
  input.route_rc.resistance_per_um_ohm = 40.0;
  for (const int x : {50, 250}) {
    for (int index = 0; index < 3; ++index) {
      fixture.addLoad({x, 0});
      // Both the split and combined pin loads meet this limit before wire slew.
      input.loads.back().slew_limit_ns = 0.094;
    }
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto model = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!model) {
    FAIL() << "split timing model is unavailable";
  }
  const DriverPlacement placement(*model, routing, input.placement, input.source.point, input.max_slew_ns);
  EXPECT_FALSE(placement.select(input.loads, Polarity::kNonInverted));

  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_EQ(metrics.depths, std::vector<std::size_t>(6U, 1U));
  EXPECT_EQ(metrics.leaf_fanouts, (std::vector<std::size_t>{3U, 3U}));
  EXPECT_EQ(metrics.checked_net_count, 3U);
}

TEST(UnifiedCluster, SourcePositionDoesNotChangeConstructedLevels)
{
  ClusterFixture fixture({10, 40}, 2U, 1000);
  const auto& input = fixture.input;
  for (int i = 0; i < 32; ++i) {
    fixture.addLoad({150 + 20 * i, 40});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement left(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const DriverPlacement right(*timing, routing, input.placement, {950, 40}, input.max_slew_ns);
  const icts::clustering::ClusterLevelOptions options{input.max_fanout, input.source.polarity};
  AssignmentWork left_work;
  AssignmentWork right_work;
  auto left_loads = input.loads;
  auto right_loads = input.loads;
  for (const auto count : {16U, 8U, 4U, 2U}) {
    ASSERT_GT(left_loads.size(), input.max_fanout);
    const auto a = BuildClusterLevel(left_loads, *timing, routing, left, options, left_work);
    const auto b = BuildClusterLevel(right_loads, *timing, routing, right, options, right_work);
    if (!a || !b) {
      FAIL() << "Expected both cluster levels to be available";
    }
    ASSERT_EQ(a->size(), count);
    ASSERT_EQ(b->size(), count);
    left_loads.clear();
    right_loads.clear();
    for (std::size_t i = 0; i < a->size(); ++i) {
      const auto& lhs = a->at(i);
      const auto& rhs = b->at(i);
      if (!lhs.driver || !rhs.driver) {
        FAIL() << "Expected a driver for both clusters";
      }
      EXPECT_EQ(lhs.members, rhs.members);
      EXPECT_EQ(lhs.driver->output, rhs.driver->output);
      EXPECT_EQ(lhs.driver->load.access_geom.point, rhs.driver->load.access_geom.point);
      EXPECT_DOUBLE_EQ(lhs.driver->score_ns, rhs.driver->score_ns);
      left_loads.push_back(lhs.driver->load);
      right_loads.push_back(rhs.driver->load);
    }
  }
}

TEST(UnifiedCluster, ClustersCompactRawMacroAndFfLoadsTogether)
{
  ClusterFixture fixture({30, 40}, 4U);
  const std::array sinks{fixture.addLoad({40, 40}), fixture.addLoad({44, 40}, {.kind = LoadKind::kSinkMacro})};
  const auto tree = ClusterSynthesizer::build(fixture.input);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_TRUE(std::ranges::any_of(tree.output.inserted_nets, [&](const auto& net) -> bool { return std::ranges::is_permutation(net->get_loads(), sinks); }));
}

TEST(UnifiedCluster, PricesPreferredLayerMacroDetoursInLeafCapacitance)
{
  ClusterFixture fixture({40, 40}, 4U);
  auto& input = fixture.input;
  fixture.addLoad({40, 40});
  fixture.addLoad({270, 40}, {.kind = LoadKind::kSinkMacro});
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.005;
  input.pin_access_obstructions.horizontal_blocked = {{140, -140, 160, 220}};
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected leaf timing";
  }
  const RouteEstimator permissive(input.route_rc, input.obstructions);
  const RouteEstimator physical(input.route_rc, input.obstructions, input.pin_access_obstructions);
  const auto direct = permissive.measure(input.source.point, input.loads);
  const auto detour = physical.measure(input.source.point, input.loads);
  if (!direct || !detour) {
    FAIL() << "Expected measurable direct and preferred-layer routes";
  }
  EXPECT_LT(direct->physical_load_pf, timing->masters().front().hard_cap_pf);
  EXPECT_GT(detour->physical_load_pf, timing->masters().front().hard_cap_pf);

  const DriverPlacement placement(*timing, physical, input.placement, input.source.point, input.max_slew_ns);
  EXPECT_FALSE(placement.select(input.loads, Polarity::kNonInverted));
  AssignmentWork work;
  const auto leaves = BuildClusterLevel(input.loads, *timing, physical, placement, {input.max_fanout, Polarity::kNonInverted}, work);
  if (!leaves) {
    FAIL() << "Expected two legal leaves";
  }
  EXPECT_EQ(leaves->size(), 2U);
  input.loads.back().access_geom.point = {44, 40};
  EXPECT_TRUE(placement.select(input.loads, Polarity::kNonInverted));
}

TEST(UnifiedCluster, PricesBasePairDetourForFlipFlopOnlyLeaf)
{
  ClusterFixture fixture({40, 40}, 4U);
  auto& input = fixture.input;
  fixture.addLoad({40, 40}, {.kind = LoadKind::kSinkFF});
  fixture.addLoad({270, 40}, {.kind = LoadKind::kSinkFF});
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.005;
  input.pin_access_obstructions.horizontal_blocked = {{140, -140, 160, 220}};
  const RouteEstimator bypass(input.route_rc, input.obstructions);
  const RouteEstimator base_pair(input.route_rc, input.pin_access_obstructions);
  const RouteEstimator physical(input.route_rc, input.obstructions, input.pin_access_obstructions);
  const auto direct = bypass.measure(input.source.point, input.loads);
  const auto detour = base_pair.measure(input.source.point, input.loads);
  const auto leaf = physical.measure(input.source.point, input.loads);
  if (!direct || !detour || !leaf) {
    FAIL() << "Expected legal bypass and base-pair routes";
  }
  EXPECT_GT(detour->wirelength_um, direct->wirelength_um);
  EXPECT_GT(detour->physical_load_pf, direct->physical_load_pf);
  EXPECT_DOUBLE_EQ(leaf->wirelength_um, detour->wirelength_um);
  EXPECT_DOUBLE_EQ(leaf->physical_load_pf, detour->physical_load_pf);

  for (auto& load : input.loads) {
    load.kind = LoadKind::kBuiltBuffer;
  }
  const auto trunk = physical.measure(input.source.point, input.loads);
  if (!trunk) {
    FAIL() << "Expected legal trunk route";
  }
  EXPECT_DOUBLE_EQ(trunk->wirelength_um, direct->wirelength_um);
  EXPECT_DOUBLE_EQ(trunk->physical_load_pf, direct->physical_load_pf);
}

TEST(UnifiedCluster, SplitsSharedLeafWhenPreferredPinAccessRequiresBacktracking)
{
  ClusterFixture fixture({40, 40}, 4U);
  auto& input = fixture.input;
  fixture.addLoad({40, 40});
  fixture.addLoad({270, 40}, {.kind = LoadKind::kSinkMacro});
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  input.pin_access_obstructions.horizontal_blocked = {{140, -140, 160, 220}};
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a characterized master";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions, input.pin_access_obstructions);
  const auto detour = routing.measure(input.source.point, input.loads);
  if (!detour) {
    FAIL() << "Expected a measurable preferred-layer detour";
  }
  const auto& master = timing->masters().front();
  EXPECT_LT(detour->timing_load_pf, master.safe_cap_pf);
  EXPECT_LT(detour->wirelength_um, master.safe_wirelength_um);
  EXPECT_EQ(routing.pinAccessDetours(input.source.point, input.loads), 1U);

  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  EXPECT_FALSE(placement.select(input.loads, Polarity::kNonInverted));
  AssignmentWork work;
  const auto leaves = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, input.source.polarity}, work);
  if (!leaves) {
    FAIL() << "Expected a split into local branches";
  }
  EXPECT_EQ(leaves->size(), 2U);

  input.loads.back().access_geom.point = {270, 240};
  EXPECT_EQ(routing.pinAccessDetours(input.source.point, input.loads), 0U);
  EXPECT_TRUE(placement.selectAt(input.loads, Polarity::kNonInverted, input.source.point));
}

TEST(UnifiedCluster, DirectionalRepeaterProgressScalesWithElectricalReach)
{
  ClusterFixture fixture({30, 40}, 4U);
  fixture.addLoad({230, 40}, {.kind = LoadKind::kSinkMacro});
  auto& input = fixture.input;
  std::optional<Point<int>> output;
  for (const auto dbu : {10, 20}) {
    input.route_rc.dbu_per_um = dbu;
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    if (!timing) {
      FAIL() << "Expected repeater timing";
    }
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    const auto advance = AdvanceIsolatedLoad(input, routing, placement, *timing, input.loads.front(), input.source.point);
    if (!advance) {
      FAIL() << "Expected legal progress on the isolated path";
    }
    EXPECT_LT(advance->output.get_x(), input.loads.front().access_geom.point.get_x());
    EXPECT_GT(advance->output.get_x(), input.source.point.get_x());
    EXPECT_LE(advance->route.timing_load_pf, advance->master->safe_cap_pf);
    const auto response = StageTimingModel::evaluateDriver(advance->master->driver.liberty, timing->referenceSlew(), advance->route.timing_load_pf,
                                                           icts::FastStaAnalysisKind::kLate);
    if (!response) {
      FAIL() << "Expected repeater timing";
    }
    EXPECT_LE(std::ranges::max(response->slew_ns), timing->robustSlewLimit());
    if (output) {
      EXPECT_EQ(advance->output, *output);
    }
    output = advance->output;
  }
}

TEST(UnifiedCluster, SingleLoadSearchExhaustsRobustMastersBeforeUsingHardLimits)
{
  ClusterFixture fixture({10, 40}, 4U);
  auto& input = fixture.input;
  fixture.addLoad({30, 40}, {.kind = LoadKind::kExistingClockBranch});
  auto strong = makeMaster(false, 0.2, 2.0);
  strong.liberty.cell_master = "STRONG";
  strong.liberty.area_um2 = 2.0;
  strong.liberty.input_cap_pf = 0.02;
  for (auto& table : strong.liberty.timing_arc.slew_tables) {
    for (auto& value : table.values) {
      value /= 2.0;
    }
  }
  input.masters.push_back(strong);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected single-load timing";
  }
  ASSERT_EQ(timing->masters().size(), 2U);
  const auto& weak = timing->masters().front();
  const auto& robust = timing->masters().back();
  ASSERT_EQ(weak.driver.liberty.cell_master, input.masters.front().liberty.cell_master);
  ASSERT_LT(weak.safe_cap_pf, robust.safe_cap_pf);
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  auto& load = input.loads.front();
  load.pin_cap_pf = std::midpoint(weak.safe_cap_pf, robust.safe_cap_pf);
  const auto anchor = input.source.point;
  const std::array choices{
      placement.selectAt(input.loads, input.source.polarity, anchor),
      placement.selectRepeaterAt(load, anchor, strong.liberty.input_cap_pf),
      placement.select(input.loads, input.source.polarity),
  };
  for (const auto& choice : choices) {
    if (!choice) {
      FAIL() << "Expected a robust single-load driver";
    }
    EXPECT_EQ(choice->master, &robust);
  }

  const auto input_budget = weak.driver.liberty.input_cap_pf;
  EXPECT_FALSE(placement.selectRepeaterAt(load, anchor, input_budget, icts::clustering::SingleLoadFallback::kDisallow));
  const auto hard = placement.selectRepeaterAt(load, anchor, input_budget);
  if (!hard) {
    FAIL() << "Expected a hard-limit fallback";
  }
  EXPECT_EQ(hard->master, &weak);
  EXPECT_GT(hard->route.timing_load_pf, hard->master->safe_cap_pf);
  EXPECT_LE(hard->route.timing_load_pf, hard->master->hard_cap_pf);
  const auto hard_response
      = StageTimingModel::evaluateDriver(hard->master->driver.liberty, timing->referenceSlew(), hard->route.timing_load_pf, icts::FastStaAnalysisKind::kLate);
  if (!hard_response) {
    FAIL() << "Expected fallback timing";
  }
  EXPECT_GT(std::ranges::max(hard_response->slew_ns), timing->robustSlewLimit());
  EXPECT_LE(std::ranges::max(hard_response->slew_ns), input.max_slew_ns);
}

TEST(UnifiedCluster, CertifiesBothCapacitancesAtTheExactLimit)
{
  ClusterFixture fixture({0, 40}, 4U);
  fixture.input.route_rc.capacitance_per_um_pf = 0.0078125;
  fixture.input.route_rc.timing_capacitance_per_um_pf = 0.015625;
  fixture.input.masters.front().liberty.output_cap_limit_pf = 0.125;
  fixture.addLoad({40, 40});
  auto load = fixture.input.loads.front();
  load.pin_cap_pf = 0.0625;
  const RouteEstimator routing(fixture.input.route_rc, fixture.input.obstructions);
  const auto model = StageTimingModel::calibrate(fixture.input.masters, fixture.input.route_rc, fixture.input.max_cap_pf, fixture.input.max_slew_ns);
  if (!model) {
    FAIL() << "Expected a legal model";
  }
  const DriverPlacement placement(*model, routing, fixture.input.placement, fixture.input.source.point, fixture.input.max_slew_ns);
  const auto choice = placement.selectAt(std::span(&load, 1U), Polarity::kNonInverted, {0, 40});
  if (!choice) {
    FAIL() << "Expected a legal choice";
  }
  EXPECT_EQ(choice->route.timing_load_pf, 0.125);
  EXPECT_LT(choice->route.physical_load_pf, 0.125);
  load.pin_cap_pf += 0.001;
  EXPECT_FALSE(placement.selectAt(std::span(&load, 1U), Polarity::kNonInverted, {0, 40}));
}

TEST(UnifiedCluster, SizesTrunksForElectricalLoadIndependentOfDescendantCount)
{
  ClusterFixture fixture({10, 40}, 4U);
  fixture.input.masters.front().liberty.output_cap_limit_pf = 0.05;
  auto faster = makeMaster(false, 0.2, 0.8);
  faster.liberty.cell_master = "FASTER";
  faster.liberty.area_um2 = 2.0;
  fixture.input.masters.push_back(faster);
  fixture.addLoad({10, 40});
  fixture.addLoad({20, 40});
  const RouteEstimator routing(fixture.input.route_rc, fixture.input.obstructions);
  const auto model = StageTimingModel::calibrate(fixture.input.masters, fixture.input.route_rc, fixture.input.max_cap_pf, fixture.input.max_slew_ns);
  if (!model) {
    FAIL() << "Expected a legal model";
  }
  const DriverPlacement placement(*model, routing, fixture.input.placement, fixture.input.source.point, fixture.input.max_slew_ns);
  for (const auto& [load_cap, master] : {std::pair{0.02, "TESTBUF"}, std::pair{0.03, "FASTER"}}) {
    for (const auto descendants : {1U, 1000U}) {
      for (auto& load : fixture.input.loads) {
        load.kind = LoadKind::kExistingClockBranch;
        load.sink_weight = descendants;
        load.pin_cap_pf = load_cap;
      }
      const auto choice = placement.select(fixture.input.loads, Polarity::kNonInverted);
      if (!choice) {
        FAIL() << "Expected a legal choice";
      }
      EXPECT_EQ(choice->master->driver.liberty.cell_master, master);
      EXPECT_LE(choice->route.timing_load_pf, choice->master->safe_cap_pf);
      EXPECT_EQ(choice->load.sink_weight, 2U * descendants);
    }
  }
}

TEST(UnifiedCluster, PullsLeafDriverAnchorTowardHubOnlyForParetoImprovement)
{
  ClusterFixture fixture({0, 40}, 4U, 1000);
  auto& input = fixture.input;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  fixture.addLoad({300, 40});
  fixture.addLoad({500, 40});
  fixture.addLoad({220, 40});
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected an electrically legal route or driver";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions, input.pin_access_obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  nodes.reserve(input.loads.size() + 3U);
  for (const auto& load : input.loads) {
    nodes.emplace_back();
    nodes.back().load = load;
  }
  const auto leaves = std::array{placement.selectRobustAt(std::span(input.loads).first(2), input.source.polarity, {500, 40}),
                                 placement.selectRobustAt(std::span(input.loads).last(1), input.source.polarity, {220, 40})};
  if (!leaves.front()) {
    FAIL() << "Expected a legal leaf or hub";
  }
  if (!leaves.back()) {
    FAIL() << "Expected a legal leaf or hub";
  }
  nodes.push_back({leaves.front()->load, {0U, 1U}, leaves.front()});
  nodes.push_back({leaves.back()->load, {2U}, leaves.back()});
  const auto receivers = std::array{nodes[3].load, nodes[4].load};
  const auto driver = placement.selectRobustAt(receivers, input.source.polarity, {120, 40});
  if (!driver) {
    FAIL() << "Expected an electrically legal route or driver";
  }
  const auto hub_id = nodes.size();
  nodes.push_back({driver->load, {3U, 4U}, driver});
  const auto initial_wire = driver->route.wirelength_um + leaves.front()->route.wirelength_um;
  DriverAnchorPullStats pulls;
  PullDriverAnchors(routing, placement, nodes, hub_id, pulls, false);
  const auto& hub = nodes[hub_id];
  EXPECT_EQ(pulls.leaf.offered, 1U);
  EXPECT_EQ(pulls.leaf.accepted, 1U);
  EXPECT_EQ(pulls.hub_recentered, 1U);
  EXPECT_EQ(nodes[3].children, (std::vector<std::size_t>{0U, 1U}));
  const auto& leaf_driver = nodes[3].driver;
  if (!leaf_driver || !hub.driver) {
    FAIL() << "Expected an electrically legal route or driver";
  }
  const auto& moved = *leaf_driver;
  const std::array moved_receivers{moved.load, leaves.back()->load};
  const auto fixed_hub = placement.selectRobustAt(moved_receivers, input.source.polarity, driver->output);
  if (!fixed_hub) {
    FAIL() << "Expected a legal hub at the original anchor";
  }
  EXPECT_NE(hub.driver->output, driver->output);
  EXPECT_LT(hub.driver->route.wirelength_um, fixed_hub->route.wirelength_um);
  EXPECT_LE(hub.load.arrival_max_ns, fixed_hub->load.arrival_max_ns);
  EXPECT_EQ(moved.output, Point<int>(300, 40));
  EXPECT_LE(moved.master->driver.liberty.area_um2, leaves.front()->master->driver.liberty.area_um2);
  EXPECT_LE(moved.route.physical_load_pf, moved.master->safe_cap_pf);
  EXPECT_LE(moved.route.wirelength_um, moved.master->safe_wirelength_um);
  EXPECT_EQ(routing.pinAccessDetours(moved.output, std::span(input.loads).first(2)), 0U);
  EXPECT_LE(hub.load.arrival_max_ns, driver->load.arrival_max_ns);
  EXPECT_LT(hub.driver->route.wirelength_um + moved.route.wirelength_um, initial_wire);
}

auto makePullTestNodes(const ClusterSynthInput& input, const DriverPlacement& placement, const Point<int>& child_point, const Point<int>& hub_point)
    -> std::vector<ClusterNode>
{
  const auto child = placement.selectRobustAt(std::span(input.loads).first(3U), input.source.polarity, child_point);
  if (!child) {
    return {};
  }
  const auto hub = placement.selectRobustAt(std::array{child->load, input.loads.back()}, input.source.polarity, hub_point);
  if (!hub) {
    return {};
  }
  return {{input.loads[0], {}},      {input.loads[1], {}}, {input.loads[2], {}}, {input.loads[3], {}}, {child->load, {0U, 1U, 2U}, child},
          {hub->load, {4U, 3U}, hub}};
}

void addPullTestLoads(ClusterFixture& fixture, const std::array<Point<int>, 4U>& points, const std::array<double, 4U>& arrivals)
{
  fixture.input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 12.0, .capacitance_per_um_pf = 0.0005, .timing_capacitance_per_um_pf = 0.0005};
  for (std::size_t index = 0U; index < points.size(); ++index) {
    fixture.addLoad(points[index], {.arrival_min_ns = arrivals[index], .arrival_max_ns = arrivals[index]});
  }
}

auto pullTestWire(const std::vector<ClusterNode>& nodes) -> double
{
  const auto& child = nodes[4].driver;
  const auto& hub = nodes[5].driver;
  EXPECT_TRUE(child && hub);
  return child && hub ? child->route.wirelength_um + hub->route.wirelength_um : 0.0;
}

auto pullTestSkew(const ClockLoad& load) -> double
{
  return load.arrival_max_ns - load.arrival_min_ns;
}

TEST(UnifiedCluster, PartialAnchorPullsRescueLateCornersAndPreferShorterWire)
{
  struct Geometry
  {
    const char* description;
    std::array<Point<int>, 4U> loads;
    std::array<double, 4U> arrivals;
    Point<int> hub;
    Point<int> original;
    Point<int> full;
    Point<int> half;
    Point<int> expected;
    bool full_is_late;
    bool half_is_late;
  };
  const std::array<Geometry, 3U> geometries{{
      {"midpoint rescues late corner",
       {{{420, 260}, {100, 440}, {280, 40}, {200, 100}}},
       {0.04, 0.06, 0.0, 0.0},
       {220, 140},
       {80, 340},
       {220, 140},
       {150, 240},
       {150, 240},
       true,
       false},
      {"midpoint has shorter combined wire",
       {{{140, 280}, {280, 200}, {280, 400}, {400, 360}}},
       {0.02, 0.04, 0.08, 0.06},
       {160, 200},
       {100, 380},
       {160, 200},
       {130, 290},
       {130, 290},
       false,
       false},
      {"quarter point rescues two late trials",
       {{{40, 260}, {120, 120}, {240, 80}, {80, 280}}},
       {0.06, 0.06, 0.08, 0.06},
       {260, 340},
       {100, 180},
       {240, 260},
       {170, 220},
       {135, 200},
       true,
       true},
  }};
  for (const auto& geometry : geometries) {
    SCOPED_TRACE(geometry.description);
    ClusterFixture fixture({0, 40}, 4U, 1000, 1);
    addPullTestLoads(fixture, geometry.loads, geometry.arrivals);
    const auto& input = fixture.input;
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    if (!timing) {
      FAIL() << "Expected a calibrated timing model";
    }
    const RouteEstimator routing(input.route_rc, {});
    const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    auto nodes = makePullTestNodes(input, placement, geometry.original, geometry.hub);
    const auto full = makePullTestNodes(input, placement, geometry.full, geometry.hub);
    const auto half = makePullTestNodes(input, placement, geometry.half, geometry.hub);
    ASSERT_EQ(nodes.size(), 6U);
    ASSERT_EQ(full.size(), nodes.size());
    ASSERT_EQ(half.size(), nodes.size());
    const auto old_max = nodes.back().load.arrival_max_ns;
    EXPECT_EQ(full.back().load.arrival_max_ns > old_max, geometry.full_is_late);
    EXPECT_EQ(half.back().load.arrival_max_ns > old_max, geometry.half_is_late);
    if (!geometry.full_is_late) {
      EXPECT_LT(pullTestWire(full), pullTestWire(nodes));
      EXPECT_LT(pullTestWire(half), pullTestWire(full));
      EXPECT_LE(pullTestSkew(full.back().load), pullTestSkew(nodes.back().load) + old_max - full.back().load.arrival_max_ns);
    }
    const auto old_wire = pullTestWire(nodes);
    DriverAnchorPullStats pulls;
    PullDriverAnchors(routing, placement, nodes, 5U, pulls, false);
    EXPECT_EQ(pulls.leaf.offered, 1U);
    EXPECT_EQ(pulls.leaf.accepted, 1U);
    EXPECT_EQ(pulls.partial_accepted, 1U);
    EXPECT_EQ(pulls.hub_arrival_later, 0U);
    EXPECT_EQ(pulls.not_pareto, 0U);
    EXPECT_EQ(nodes[4].load.access_geom.point, geometry.expected);
    EXPECT_LE(nodes.back().load.arrival_max_ns, old_max);
    EXPECT_LT(pullTestWire(nodes), old_wire);
  }
}

TEST(UnifiedCluster, AnchorPullSkewBudgetUsesTargetAndArrivalGain)
{
  ClusterFixture fixture({0, 40}, 4U, 1000, 1);
  addPullTestLoads(fixture, {{{440, 400}, {320, 320}, {400, 460}, {460, 260}}}, {0.02, 0.0, 0.02, 0.10});
  const auto& input = fixture.input;
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, {});
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const Point<int> hub{300, 320};
  auto nodes = makePullTestNodes(input, placement, {160, 440}, hub);
  const auto full = makePullTestNodes(input, placement, {320, 320}, hub);
  ASSERT_EQ(nodes.size(), 6U);
  ASSERT_EQ(full.size(), 6U);
  const auto initial = nodes.back().load;
  const auto candidate = full.back().load;
  const auto gain = initial.arrival_max_ns - candidate.arrival_max_ns;
  const auto target = pullTestSkew(candidate);
  EXPECT_GT(gain, 0.0);
  EXPECT_GT(target, pullTestSkew(initial) + gain);
  EXPECT_LT(pullTestWire(full), pullTestWire(nodes));

  DriverAnchorPullStats rejected;
  PullDriverAnchors(routing, placement, nodes, 5U, rejected, false);
  EXPECT_EQ(rejected.leaf.offered, 1U);
  EXPECT_EQ(rejected.leaf.accepted, 0U);
  EXPECT_EQ(rejected.hub_skew_wider, 1U);
  EXPECT_EQ(nodes[4].load.access_geom.point, Point<int>(160, 440));

  for (const auto budget : {target, target - gain / 2.0}) {
    auto accepted_nodes = nodes;
    DriverAnchorPullStats accepted;
    PullDriverAnchors(routing, placement, accepted_nodes, 5U, accepted, false, budget);
    EXPECT_EQ(accepted.leaf.accepted, 1U);
    EXPECT_EQ(accepted.partial_accepted, 0U);
    EXPECT_EQ(accepted.hub_skew_wider, 0U);
    EXPECT_EQ(accepted_nodes[4].load.access_geom.point, Point<int>(320, 320));
  }
}

TEST(UnifiedCluster, AnchorPullRejectsDownsizeThatIncreasesCombinedWire)
{
  ClusterFixture fixture({0, 40}, 4U, 1000, 1);
  addPullTestLoads(fixture, {{{420, 340}, {120, 460}, {240, 80}, {420, 400}}}, {0.06, 0.06, 0.08, 0.06});
  auto& input = fixture.input;
  auto small = makeMaster(false, 0.0335);
  small.liberty.cell_master = "TESTBUF_SMALL";
  input.masters.front().liberty.area_um2 = 2.0;
  input.masters.push_back(std::move(small));
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, {});
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const Point<int> hub{380, 180};
  auto nodes = makePullTestNodes(input, placement, {440, 320}, hub);
  const auto full = makePullTestNodes(input, placement, hub, hub);
  ASSERT_EQ(nodes.size(), 6U);
  ASSERT_EQ(full.size(), 6U);
  const auto& old_driver = nodes.back().driver;
  const auto& new_driver = full.back().driver;
  if (!old_driver || !new_driver) {
    FAIL() << "Expected legal hub drivers";
  }
  const auto gain = old_driver->load.arrival_max_ns - new_driver->load.arrival_max_ns;
  EXPECT_GE(gain, 0.0);
  EXPECT_LE(pullTestSkew(new_driver->load), pullTestSkew(old_driver->load) + gain);
  EXPECT_LT(new_driver->master->driver.liberty.area_um2, old_driver->master->driver.liberty.area_um2);
  EXPECT_GT(pullTestWire(full), pullTestWire(nodes));

  DriverAnchorPullStats pulls;
  PullDriverAnchors(routing, placement, nodes, 5U, pulls, false);
  EXPECT_EQ(pulls.leaf.offered, 1U);
  EXPECT_EQ(pulls.leaf.accepted, 0U);
  EXPECT_EQ(pulls.not_pareto, 1U);
  EXPECT_EQ(nodes[4].load.access_geom.point, Point<int>(440, 320));
  EXPECT_EQ(nodes.back().load.access_geom.point, hub);
}

TEST(UnifiedCluster, PullsTrunkDriverToNearestPointOfItsLoads)
{
  ClusterFixture fixture({0, 40}, 4U, 1000);
  auto& input = fixture.input;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  for (const int x : {300, 500, 220}) {
    fixture.addLoad({x, 40});
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a legal driver or timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  nodes.reserve(2U * input.loads.size() + 3U);
  for (const auto& load : input.loads) {
    nodes.push_back({load, {}});
  }
  for (std::size_t id = 0; id < input.loads.size(); ++id) {
    const auto& load = input.loads[id];
    const auto leaf = placement.selectRobustAt(std::span(&load, 1U), input.source.polarity, load.access_geom.point);
    if (!leaf) {
      FAIL() << "Expected a legal driver or timing model";
    }
    nodes.push_back({leaf->load, {id}, leaf});
  }
  const std::array far_loads{nodes[3].load, nodes[4].load};
  const auto far = placement.selectRobustAt(far_loads, input.source.polarity, {500, 40});
  const auto near = placement.selectRobustAt(std::span(&nodes[5].load, 1U), input.source.polarity, {220, 40});
  if (!far || !near) {
    FAIL() << "Expected legal far and near drivers";
  }
  nodes.push_back({far->load, {3U, 4U}, far});
  nodes.push_back({near->load, {5U}, near});
  const std::array hub_loads{far->load, near->load};
  const auto driver = placement.selectRobustAt(hub_loads, input.source.polarity, {120, 40});
  if (!driver) {
    FAIL() << "Expected a legal driver or timing model";
  }
  const auto hub_id = nodes.size();
  nodes.push_back({driver->load, {6U, 7U}, driver});
  DriverAnchorPullStats pulls;
  PullDriverAnchors(routing, placement, nodes, hub_id, pulls, false);
  const auto& hub = nodes[hub_id];
  EXPECT_EQ(pulls.leaf.offered, 0U);
  EXPECT_EQ(pulls.trunk.offered, 1U);
  EXPECT_EQ(pulls.trunk.accepted, 1U);
  const auto& moved_driver = nodes[6].driver;
  if (!moved_driver || !hub.driver) {
    FAIL() << "Expected a pulled trunk driver and a repriced hub";
  }
  const auto& moved = *moved_driver;
  EXPECT_EQ(moved.output, Point<int>(300, 40));
  EXPECT_EQ(nodes[7].load.access_geom.point, near->load.access_geom.point);
  EXPECT_LE(moved.route.wirelength_um, far->route.wirelength_um);
  EXPECT_LT(hub.driver->route.wirelength_um + moved.route.wirelength_um, driver->route.wirelength_um + far->route.wirelength_um);
}

TEST(UnifiedCluster, PullsTopLevelRootsTowardSourceToEnableDirectClosure)
{
  ClusterFixture fixture({40, 40}, 2U, 600);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  input.source.cap_limit_pf = 0.055;
  for (const auto point : {Point<int>{140, 40}, Point<int>{440, 40}, Point<int>{40, 140}, Point<int>{40, 440}}) {
    fixture.addLoad(point);
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const DriverPlacement opposite(*timing, routing, input.placement, {440, 440}, input.max_slew_ns);
  const icts::clustering::ClusterLevelOptions options{input.max_fanout, input.source.polarity};
  AssignmentWork work;
  const auto original_level = BuildClusterLevel(input.loads, *timing, routing, placement, options, work);
  const auto opposite_level = BuildClusterLevel(input.loads, *timing, routing, opposite, options, work);
  if (!original_level) {
    FAIL() << "Expected a level at the original source";
  }
  if (!opposite_level) {
    FAIL() << "Expected a level at the opposite source";
  }
  ASSERT_EQ(original_level->size(), opposite_level->size());
  for (std::size_t i = 0U; i < original_level->size(); ++i) {
    const auto& original = original_level->at(i);
    const auto& moved = opposite_level->at(i);
    if (!original.driver) {
      FAIL() << "Expected an original leaf driver";
    }
    if (!moved.driver) {
      FAIL() << "Expected a matching leaf driver";
    }
    EXPECT_EQ(original.members, moved.members);
    EXPECT_EQ(original.driver->output, moved.driver->output);
  }

  std::vector<ClusterNode> nodes;
  nodes.reserve(input.loads.size() + 4U);
  for (const auto& load : input.loads) {
    nodes.push_back({load, {}});
  }
  const std::array origins{input.loads[1].access_geom.point, input.loads[3].access_geom.point};
  std::array<ClockLoad, 2U> original_loads;
  LoadGroup frontier;
  for (std::size_t i = 0U; i < origins.size(); ++i) {
    const auto driver = placement.selectRobustAt(std::span(input.loads).subspan(2U * i, 2U), input.source.polarity, origins[i]);
    if (!driver) {
      FAIL() << "Expected a legal driver";
    }
    original_loads[i] = driver->load;
    frontier.push_back(nodes.size());
    nodes.push_back({driver->load, {2U * i, 2U * i + 1U}, driver});
  }
  const auto original = routing.measure(input.source.point, original_loads);
  if (!original) {
    FAIL() << "Expected a routable original source net";
  }
  ASSERT_GT(original->physical_load_pf, input.source.cap_limit_pf);
  icts::clustering::DirectClosureRejections rejections;
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work, nullptr, &rejections);
  if (!closed) {
    FAIL() << "Expected a closed tree";
  }
  EXPECT_EQ(closed->candidate_kind, "direct");
  EXPECT_EQ(closed->direct_roots, 2U);
  EXPECT_FALSE(closed->metrics.used_final_buffer_level);
  EXPECT_EQ(rejections.cap, 0U);
  EXPECT_EQ(closed->pulls.leaf.accepted, 2U);
  ASSERT_EQ(closed->roots.size(), 2U);
  std::array<ClockLoad, 2U> moved_loads;
  for (std::size_t i = 0U; i < closed->roots.size(); ++i) {
    const auto& moved = nodes[closed->roots[i]];
    const auto& original_node = nodes[frontier[i]];
    const auto anchor = input.loads[2U * i].access_geom.point;
    if (!moved.driver || !original_node.driver) {
      FAIL() << "Expected both the original and pulled drivers";
    }
    EXPECT_EQ(moved.driver->output, anchor);
    EXPECT_EQ(original_node.driver->output, origins[i]);
    EXPECT_EQ(moved.children, original_node.children);
    moved_loads[i] = moved.load;
    auto single_pull = original_loads;
    single_pull[i] = moved.load;
    const auto still_illegal = routing.measure(input.source.point, single_pull);
    if (!still_illegal) {
      FAIL() << "Expected a routable single-pull source net";
    }
    EXPECT_GT(still_illegal->physical_load_pf, input.source.cap_limit_pf);
  }
  const auto pulled = routing.measure(input.source.point, moved_loads);
  if (!pulled) {
    FAIL() << "Expected a routable pulled source net";
  }
  EXPECT_LT(pulled->wirelength_um, original->wirelength_um);
  EXPECT_LE(pulled->physical_load_pf, input.source.cap_limit_pf);
}

TEST(UnifiedCluster, PullsCapRejectedRootsOutsideTheLoadsWithoutRepeaters)
{
  ClusterFixture fixture({40, 40}, 2U);
  auto& input = fixture.input;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  input.source.cap_limit_pf = 0.035;
  auto weak = makeMaster(false, 0.035);
  weak.liberty.cell_master = "WEAK";
  input.masters.front().liberty.area_um2 = 2.0;
  input.masters.push_back(weak);
  for (const auto& point : {Point<int>{190, 40}, Point<int>{250, 40}, Point<int>{40, 190}, Point<int>{40, 250}}) {
    fixture.addLoad(point);
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  nodes.reserve(input.loads.size() + input.max_fanout);
  for (const auto& load : input.loads) {
    nodes.push_back({load, {}});
  }
  LoadGroup frontier;
  std::array<ClockLoad, 2U> clamped_loads;
  for (std::size_t i = 0U; i < clamped_loads.size(); ++i) {
    const auto pair = std::span(input.loads).subspan(2U * i, 2U);
    const auto driver = placement.selectRobustAt(pair, input.source.polarity, pair.back().access_geom.point);
    const auto clamped = placement.selectRobustAt(pair, input.source.polarity, pair.front().access_geom.point);
    if (!driver || !clamped) {
      FAIL() << "Expected legal roots inside the child bounds";
    }
    EXPECT_DOUBLE_EQ(driver->master->driver.liberty.area_um2, weak.liberty.area_um2);
    EXPECT_DOUBLE_EQ(clamped->master->driver.liberty.area_um2, weak.liberty.area_um2);
    clamped_loads[i] = clamped->load;
    frontier.push_back(nodes.size());
    nodes.push_back({driver->load, {2U * i, 2U * i + 1U}, driver});
  }
  const auto clamped_route = routing.measure(input.source.point, clamped_loads);
  if (!clamped_route) {
    FAIL() << "Expected a routable source net at the clamped anchors";
  }
  EXPECT_GT(clamped_route->physical_load_pf, input.source.cap_limit_pf);

  AssignmentWork work;
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
  if (!closed) {
    FAIL() << "Expected beyond-bounds rescue to close";
  }
  EXPECT_EQ(closed->candidate_kind, "direct");
  EXPECT_EQ(closed->direct_roots, 2U);
  EXPECT_FALSE(closed->metrics.used_final_buffer_level);
  EXPECT_EQ(closed->metrics.depths, std::vector<std::size_t>(4U, 1U));
  EXPECT_EQ(closed->pulls.leaf.accepted, 2U);
  ASSERT_EQ(closed->roots.size(), 2U);
  std::array<ClockLoad, 2U> moved_loads;
  for (std::size_t i = 0U; i < closed->roots.size(); ++i) {
    const auto& moved = nodes[closed->roots[i]];
    if (!moved.driver) {
      FAIL() << "Expected a moved root driver";
    }
    EXPECT_EQ(moved.driver->output, input.source.point);
    EXPECT_EQ(moved.children, nodes[frontier[i]].children);
    EXPECT_GT(moved.driver->master->driver.liberty.area_um2, weak.liberty.area_um2);
    moved_loads[i] = moved.load;
  }
  const auto moved_route = routing.measure(input.source.point, moved_loads);
  if (!moved_route) {
    FAIL() << "Expected a legal source net after rescue";
  }
  EXPECT_LE(std::max(moved_route->physical_load_pf, moved_route->timing_load_pf), input.source.cap_limit_pf);
}

TEST(UnifiedCluster, CopyOnWritePullPreservesSavedClosureAndForwardChild)
{
  ClusterFixture fixture({0, 40}, 4U, 1000);
  auto& input = fixture.input;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  fixture.addLoad({300, 40});
  fixture.addLoad({500, 40});
  fixture.addLoad({220, 40}, {.kind = LoadKind::kExistingClockBranch});
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto child = placement.selectRobustAt(std::span(input.loads).first(2U), input.source.polarity, {500, 40});
  if (!child) {
    FAIL() << "Expected a legal leaf driver";
  }
  const std::array hub_loads{child->load, input.loads[2]};
  const auto driver = placement.selectRobustAt(hub_loads, input.source.polarity, {120, 40});
  if (!driver) {
    FAIL() << "Expected a legal hub driver";
  }
  std::vector<ClusterNode> nodes{{input.loads[0], {}}, {input.loads[1], {}}, {input.loads[2], {}}, {child->load, {0U, 1U}, child}};
  const auto before = nodes.size();
  AssignmentWork work;
  const LoadGroup frontier{3U, 2U};
  const auto best = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
  if (!best) {
    FAIL() << "Expected a saved closure";
  }
  ASSERT_EQ(best->roots, frontier);
  ASSERT_EQ(nodes.size(), before);
  nodes.push_back(nodes[3]);
  const auto hub_id = nodes.size();
  nodes.push_back({driver->load, frontier, driver});
  nodes.shrink_to_fit();

  DriverAnchorPullStats pulls;
  PullDriverAnchors(routing, placement, nodes, hub_id, pulls, true);
  ASSERT_EQ(pulls.leaf.accepted, 1U);
  EXPECT_EQ(pulls.closure_protected_hubs, 0U);
  EXPECT_DOUBLE_EQ(pulls.closure_protected_wire_um, 0.0);
  const auto& saved = nodes[best->roots.front()];
  const auto& saved_choice = saved.driver;
  if (!saved_choice) {
    FAIL() << "Expected the saved closure to retain its driver";
  }
  const auto& saved_driver = *saved_choice;
  EXPECT_EQ(saved.load.access_geom.point, child->load.access_geom.point);
  EXPECT_DOUBLE_EQ(saved.load.arrival_max_ns, child->load.arrival_max_ns);
  EXPECT_EQ(saved_driver.output, child->output);
  EXPECT_DOUBLE_EQ(saved_driver.route.wirelength_um, child->route.wirelength_um);
  ASSERT_GT(nodes[hub_id].children.front(), hub_id);

  LoadGroup roots{hub_id};
  DiscardUnusedHubs(nodes, before, roots);
  ASSERT_EQ(nodes.size(), before + 2U);
  ASSERT_EQ(roots, (LoadGroup{before}));
  const auto pulled = nodes[roots.front()].children.front();
  ASSERT_EQ(pulled, before + 1U);
  EXPECT_EQ(nodes[pulled].children, nodes[best->roots.front()].children);
  EXPECT_EQ(nodes[pulled].load.access_geom.point, Point<int>(300, 40));
  const auto tree = MaterializeTree(input, nodes, roots);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  ASSERT_EQ(tree.output.inserted_insts.size(), 2U);
  ASSERT_EQ(tree.output.inserted_nets.size(), 2U);
  EXPECT_EQ(tree.output.inserted_nets.front()->get_loads().front()->get_location(), Point<int>(300, 40));
}

void checkPullAlongsideTerminal(LoadKind kind)
{
  ClusterFixture fixture({0, 40}, 4U, 1000);
  auto& input = fixture.input;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  fixture.addLoad({300, 40});
  fixture.addLoad({500, 40});
  fixture.addLoad({220, 40}, {.kind = kind});
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a legal driver or timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto child = placement.selectRobustAt(std::span(input.loads).first(2), input.source.polarity, {500, 40});
  if (!child) {
    FAIL() << "Expected a legal driver or timing model";
  }
  const auto& terminal = input.loads[2];
  const std::array hub_loads{child->load, terminal};
  const auto driver = placement.selectRobustAt(hub_loads, input.source.polarity, {120, 40});
  if (!driver) {
    FAIL() << "Expected a legal driver or timing model";
  }
  std::vector<ClusterNode> nodes{{input.loads[0], {}}, {input.loads[1], {}}, {terminal, {}}, {child->load, {0U, 1U}, child}, {driver->load, {3U, 2U}, driver}};
  const auto hub_id = nodes.size() - 1U;

  DriverAnchorPullStats pulls;
  PullDriverAnchors(routing, placement, nodes, hub_id, pulls, false);
  EXPECT_EQ(pulls.leaf.offered, 1U);
  EXPECT_EQ(pulls.leaf.accepted, 1U);
  EXPECT_EQ(pulls.trunk.offered, 0U);
  const auto& pulled = nodes[3].driver;
  if (!pulled) {
    FAIL() << "Expected a legal driver or timing model";
  }
  EXPECT_EQ(pulled->output, Point<int>(300, 40));
  EXPECT_FALSE(nodes[2].driver);
  EXPECT_EQ(nodes[2].load.kind, kind);
  EXPECT_EQ(nodes[2].load.access_geom.point, terminal.access_geom.point);
  EXPECT_EQ(nodes[2].load.pin, terminal.pin);
}

TEST(UnifiedCluster, PullsDriverAlongsideSink)
{
  checkPullAlongsideTerminal(LoadKind::kSinkFF);
}

TEST(UnifiedCluster, LeavesPreservedSubtreeInPlaceWhenPullingSibling)
{
  checkPullAlongsideTerminal(LoadKind::kExistingClockBranch);
}

TEST(UnifiedCluster, LegalMedianKeepsTerminalAndTrunkDriversInsideLoads)
{
  for (const auto kind : {LoadKind::kSinkFF, LoadKind::kExistingClockBranch}) {
    ClusterFixture fixture({0, 40}, 4U, 1000);
    auto& input = fixture.input;
    input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
    fixture.addLoad({300, 40}, {.kind = kind});
    fixture.addLoad({400, 50}, {.kind = kind});
    fixture.addLoad({500, 60}, {.kind = kind});
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    if (!timing) {
      FAIL() << "Expected a calibrated timing model";
    }
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    const auto median = placement.selectRobustAt(input.loads, input.source.polarity, {400, 50});
    if (!median) {
      FAIL() << "Expected a legal median driver";
    }
    ASSERT_EQ(median->output, Point<int>(400, 50));
    const auto selected = placement.select(input.loads, input.source.polarity);
    if (!selected) {
      FAIL() << "Expected a selected driver";
    }
    const icts::Rect<int> load_bounds(300, 40, 500, 60);
    EXPECT_EQ(selected->output, load_bounds.clamp(selected->output));
    EXPECT_DOUBLE_EQ(selected->score_ns, median->score_ns);
  }
}

TEST(UnifiedCluster, ConsolidatesTrunksWithinRoutedSiblingReachAndArrivalBudget)
{
  ClusterFixture fixture({0, 40}, 8U, 1000);
  auto& input = fixture.input;
  input.max_cap_pf = 0.1;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.0035;
  for (const auto x : {100, 101, 102, 400, 410, 420, 430, 440, 450, 800, 801, 802}) {
    fixture.addLoad({x, 40}, {.kind = LoadKind::kExistingClockBranch});
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto middle = std::span(input.loads).subspan(3U, 6U);
  enum class Veto
  {
    kNone,
    kArea,
    kCap,
    kArrival,
    kWire,
  };
  const auto run = [&](Veto veto) -> void {
    SCOPED_TRACE(static_cast<int>(veto));
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    ASSERT_TRUE(timing);
    const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    const auto first = placement.select(middle.first(3U), input.source.polarity);
    const auto second = placement.select(middle.last(3U), input.source.polarity);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    const auto reach = routing.measure(first->load.access_geom.point, std::span(&second->load, 1U), first->load.access_geom.pin_layers);
    ASSERT_TRUE(reach);
    const auto candidate = placement.select(middle, input.source.polarity);
    const double separate_wire = first->route.wirelength_um + second->route.wirelength_um;
    const double separate_area = first->master->driver.liberty.area_um2 + second->master->driver.liberty.area_um2;
    const double separate_arrival = std::max(first->load.arrival_max_ns, second->load.arrival_max_ns);
    EXPECT_EQ(candidate.has_value(), veto != Veto::kCap);
    if (candidate) {
      EXPECT_EQ(candidate->master->driver.liberty.area_um2 < separate_area, veto != Veto::kArea);
      EXPECT_EQ(candidate->route.wirelength_um < separate_wire + reach->wirelength_um, veto != Veto::kWire);
      EXPECT_EQ(candidate->load.arrival_max_ns <= separate_arrival + timing->stageDelay(), veto != Veto::kArrival);
    }
    AssignmentWork work;
    const auto level = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, input.source.polarity}, work);
    ASSERT_TRUE(level);
    const auto hub = std::ranges::find_if(*level, [](const auto& cluster) -> bool {
      constexpr std::array<std::size_t, 6> members{3U, 4U, 5U, 6U, 7U, 8U};
      return std::ranges::is_permutation(cluster.members, members);
    });
    EXPECT_EQ(hub != level->end(), veto == Veto::kNone);
    if (veto == Veto::kNone) {
      ASSERT_TRUE(candidate);
      EXPECT_GT(candidate->route.wirelength_um, separate_wire);
    }
  };
  run(Veto::kNone);

  // Both local branches are legal, but the compact driver needs an upsizing
  // that would erase the cell-area saving.
  auto small = makeMaster(false, 0.055);
  small.liberty.cell_master = "SMALL";
  auto large = makeMaster();
  large.liberty.area_um2 = 2.0;
  input.masters = {small, large};
  run(Veto::kArea);

  // The two local drivers still fit, but the merged route now exceeds cap.
  input.masters = {large};
  input.max_cap_pf = 0.07;
  run(Veto::kCap);

  // The larger cell is legal and costs less than two locals, but exceeds
  // one loaded stage of additional arrival time.
  auto alternative_small = small;
  alternative_small.liberty.cell_master = "ALTERNATIVE_SMALL";
  alternative_small.liberty.area_um2 = 1.1;
  auto slow = makeMaster(false, 0.2, 8.0);
  slow.liberty.area_um2 = 1.9;
  input.max_cap_pf = 0.1;
  input.masters = {small, alternative_small, slow};
  run(Veto::kArrival);

  // Co-located loads make the merged span equal the separate sibling reach.
  input.masters = {makeMaster()};
  for (std::size_t i = 0; i < middle.size(); ++i) {
    const Point<int> point{i < 3U ? 400 : 450, 40};
    middle[i].access_geom.point = point;
    middle[i].pin->set_location(point);
  }
  run(Veto::kWire);
}

TEST(UnifiedCluster, CompactsRegionalTrunksInSharedAscentRounds)
{
  ClusterFixture fixture({0, 40}, 4U, 1000);
  const ClockLoad trunk{.kind = LoadKind::kExistingClockBranch};
  for (const auto x : {200, 220, 240, 260, 400, 420, 440, 460}) {
    fixture.addLoad({x, 40}, trunk);
  }
  const auto& input = fixture.input;
  const RouteEstimator routing(input.route_rc, input.obstructions);
  double separate_wire = 0.0;
  for (const auto& load : input.loads) {
    const auto route = routing.measure(input.source.point, std::span(&load, 1U));
    if (!route) {
      FAIL() << "Expected an electrically legal route or driver";
    }
    separate_wire += route->wirelength_um;
  }
  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  ASSERT_FALSE(metrics.depths.empty());
  const auto [minimum, maximum] = std::ranges::minmax(metrics.depths);
  EXPECT_LE(maximum, 2U);
  EXPECT_LE(maximum - minimum, 1U);
  EXPECT_LT(metrics.internal_fanouts.size() + metrics.leaf_fanouts.size(), input.loads.size());
  EXPECT_LT(metrics.routed_wirelength_um, separate_wire);
}

TEST(UnifiedCluster, ClosurePricesTheAreaTimeProductBeforeWirelength)
{
  ClusterSynthMetrics compact;
  compact.arrival_min_ns = 1.0;
  compact.arrival_max_ns = 2.0;
  compact.routed_wirelength_um = 60.0;
  compact.buffer_area_um2 = 4.0;
  compact.depths = {2U, 3U};
  auto fast = compact;
  fast.arrival_max_ns = 1.9;
  fast.buffer_area_um2 = 5.0;
  fast.routed_wirelength_um = 50.0;
  EXPECT_TRUE(BetterClosure(compact, fast));
  EXPECT_FALSE(BetterClosure(fast, compact));
  fast.buffer_area_um2 = compact.buffer_area_um2;
  EXPECT_TRUE(BetterClosure(fast, compact));
  fast.depths = {1U, 9U};
  EXPECT_TRUE(BetterClosure(fast, compact));
}

TEST(UnifiedCluster, ClosurePricesRealArrivalSkewWithoutDepthPenalty)
{
  ClusterSynthMetrics equal;
  equal.arrival_min_ns = 0.22;
  equal.arrival_max_ns = 0.24;
  equal.buffer_area_um2 = 2.0;
  equal.depths = {3U, 3U};
  auto mixed = equal;
  mixed.arrival_min_ns = 0.16;
  mixed.arrival_max_ns = 0.20;
  mixed.depths = {1U, 2U};
  EXPECT_TRUE(BetterClosure(mixed, equal));
  mixed.depths = {1U, 9U};
  EXPECT_TRUE(BetterClosure(mixed, equal));
  EXPECT_FALSE(BetterClosure(equal, mixed));

  mixed.arrival_min_ns = 0.17;
  mixed.arrival_max_ns = equal.arrival_max_ns;
  mixed.buffer_area_um2 = 1.9;
  EXPECT_TRUE(BetterClosure(equal, mixed));
  EXPECT_FALSE(BetterClosure(mixed, equal));
}

TEST(UnifiedCluster, PreservesShallowerMixedClosureUnlessWideImprovesArrivalWithoutMoreWire)
{
  using icts::clustering::ClosedTree;
  ClosedTree mixed;
  mixed.candidate_kind = "mixed_dissolve";
  mixed.metrics.depths = {2U, 3U};
  mixed.metrics.arrival_min_ns = 0.03;
  mixed.metrics.arrival_max_ns = 0.12;
  mixed.metrics.buffer_area_um2 = 90.0;
  mixed.metrics.routed_wirelength_um = 100.0;

  ClosedTree wide;
  wide.candidate_kind = "direct_wide";
  wide.metrics.depths = {3U, 3U};
  wide.metrics.arrival_min_ns = 0.10;
  wide.metrics.arrival_max_ns = 0.13;
  wide.metrics.buffer_area_um2 = 95.0;
  wide.metrics.routed_wirelength_um = 101.0;

  ASSERT_TRUE(BetterClosure(wide.metrics, mixed.metrics));
  EXPECT_FALSE(BetterClosure(wide, mixed));
  EXPECT_TRUE(BetterClosure(mixed, wide));
  wide.metrics.arrival_max_ns = 0.11;
  EXPECT_FALSE(BetterClosure(wide, mixed));
  wide.metrics.routed_wirelength_um = mixed.metrics.routed_wirelength_um;
  EXPECT_TRUE(BetterClosure(wide, mixed));

  mixed.metrics.depths = {3U, 3U};
  wide.metrics.arrival_max_ns = 0.13;
  wide.metrics.routed_wirelength_um = 101.0;
  EXPECT_TRUE(BetterClosure(wide, mixed));
}

TEST(UnifiedCluster, ChoosesMinimumHpwlSeedAcrossBothAxesOnlyForTerminalLoads)
{
  ClusterFixture fixture({0, 40}, 2U);
  for (const auto& point : {Point<int>{20, 40}, Point<int>{30, 40}, Point<int>{27, 50}, Point<int>{37, 50}}) {
    const double arrival = point.get_x() < 30 ? 0.6 : 0.0;
    fixture.addLoad(point, {.arrival_min_ns = arrival, .arrival_max_ns = arrival});
  }
  auto& input = fixture.input;
  input.loads.back().kind = LoadKind::kSinkMacro;
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Timing calibration failed";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  AssignmentWork work;
  const auto groups = AssignClockLoads(input.loads, routing, timing->masters().back(), input.max_fanout, 1U, work);
  ASSERT_EQ(groups.size(), 2U);
  EXPECT_TRUE(std::ranges::is_permutation(groups.front(), std::array{0U, 1U}));
  EXPECT_TRUE(std::ranges::is_permutation(groups.back(), std::array{2U, 3U}));

  input.loads.back().kind = LoadKind::kExistingClockBranch;
  AssignmentWork trunk_work;
  const auto trunk_groups = AssignClockLoads(input.loads, routing, timing->masters().back(), input.max_fanout, 1U, trunk_work);
  ASSERT_EQ(trunk_groups.size(), 2U);
  EXPECT_TRUE(std::ranges::is_permutation(trunk_groups.front(), std::array{0U, 2U}));
  EXPECT_TRUE(std::ranges::is_permutation(trunk_groups.back(), std::array{1U, 3U}));
}

TEST(UnifiedCluster, RepartitionsMinimumAreaLeavesToReduceRoutedWire)
{
  ClusterFixture fixture({0, 40}, 4U);
  const std::array coordinates{Point<int>{100, 70},  Point<int>{250, 60}, Point<int>{280, 180}, Point<int>{180, 40},
                               Point<int>{100, 170}, Point<int>{100, 50}, Point<int>{270, 160}, Point<int>{300, 120},
                               Point<int>{160, 60},  Point<int>{240, 80}, Point<int>{350, 280}, Point<int>{100, 290}};
  constexpr std::array arrivals{0.3, 0.0, 0.6, 0.0, 0.3, 0.0, 0.6, 0.6, 0.0, 0.3, 0.6, 0.3};
  for (std::size_t i = 0U; i < coordinates.size(); ++i) {
    fixture.addLoad(coordinates[i], {.arrival_min_ns = arrivals[i], .arrival_max_ns = arrivals[i]});
  }
  const auto& input = fixture.input;
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Timing calibration failed";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  AssignmentWork work;
  const auto assigned = AssignClockLoads(input.loads, routing, timing->masters().back(), input.max_fanout, 1U, work);
  ASSERT_EQ(assigned.size(), 3U);
  double before_wire = 0.0;
  for (const auto& group : assigned) {
    std::vector<ClockLoad> loads;
    loads.reserve(group.size());
    for (const auto id : group) {
      loads.push_back(input.loads[id]);
    }
    const auto driver = placement.select(loads, input.source.polarity);
    if (!driver) {
      FAIL() << "Expected a certified driver";
    }
    before_wire += driver->route.wirelength_um;
  }
  const auto level = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, input.source.polarity}, work);
  if (!level) {
    FAIL() << "Expected a certified cluster level";
  }
  ASSERT_EQ(level->size(), assigned.size());
  double after_wire = 0.0;
  for (const auto& cluster : *level) {
    if (!cluster.driver) {
      FAIL() << "Expected a certified leaf driver";
    }
    EXPECT_DOUBLE_EQ(cluster.driver->master->driver.liberty.area_um2, input.masters.front().liberty.area_um2);
    after_wire += cluster.driver->route.wirelength_um;
  }
  EXPECT_LT(after_wire, before_wire);
}

TEST(UnifiedCluster, SplitsLeavesOnlyWhenWireCapSavingsPayForAnotherBuffer)
{
  for (const auto& [left, third, physical_cap, splits] : {std::tuple{20, 221, 0.001, true}, std::tuple{20, 221, 0.0002, false}, std::tuple{20, 221, 0.0, true},
                                                          std::tuple{202, 221, 0.001, false}, std::tuple{20, 20, 0.001, false}}) {
    SCOPED_TRACE(left);
    SCOPED_TRACE(third);
    SCOPED_TRACE(physical_cap);
    ClusterFixture fixture({0, 40}, 4U);
    auto& input = fixture.input;
    input.route_rc.resistance_per_um_ohm = 10.0;
    input.route_rc.capacitance_per_um_pf = physical_cap;
    input.route_rc.timing_capacitance_per_um_pf = 0.001;
    // Setting the third load next to the first two leaves only one across the gap.
    for (const auto x : {left, left, third, 220, 225, 226, 227, 228}) {
      const double delay = x == left ? 0.03 : 0.0;
      fixture.addLoad({x, 40}, {.arrival_min_ns = delay, .arrival_max_ns = delay});
    }
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    if (!timing) {
      FAIL() << "Timing calibration failed";
    }
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    AssignmentWork work;
    const auto level = BuildClusterLevel(input.loads, *timing, routing, placement, {input.max_fanout, input.source.polarity}, work);
    if (!level) {
      FAIL() << "Expected a certified cluster level";
    }
    ASSERT_EQ(level->size(), splits ? 3U : 2U);
    EXPECT_TRUE(std::ranges::all_of(*level, [](const auto& cluster) -> bool { return cluster.members.size() >= 2U; }));
    if (splits) {
      EXPECT_TRUE(std::ranges::any_of(*level, [](const auto& cluster) -> bool { return std::ranges::is_permutation(cluster.members, std::array{2U, 3U}); }));
    }
  }
}

TEST(UnifiedCluster, BuiltHubsAdvanceInTheEarlyArrivalTier)
{
  ClusterFixture fixture({0, 40}, 2U);
  for (const int x : {0, 100, 240}) {
    const double arrival = x == 100 ? 0.30 : 0.0;
    for (const int offset : {0, 1}) {
      fixture.addLoad({x + offset, 40}, {.arrival_min_ns = arrival, .arrival_max_ns = arrival});
    }
  }
  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  EXPECT_EQ(metrics.depths, (std::vector<std::size_t>{2U, 2U, 1U, 1U, 2U, 2U}));
}

TEST(UnifiedCluster, IsolatedEarlyHubAdvancesTowardNearestDeferredHub)
{
  ClusterFixture fixture({0, 40}, 2U);
  const auto* early = fixture.addLoad({240, 140});
  fixture.addLoad({241, 140});
  for (const Point<int>& late : {Point<int>{200, 140}, Point<int>{0, 40}}) {
    for (const int offset : {0, 1}) {
      fixture.addLoad({late.get_x() + offset, late.get_y()}, {.arrival_min_ns = 0.30, .arrival_max_ns = 0.30});
    }
  }

  const auto tree = ClusterSynthesizer::build(fixture.input);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  const auto& nets = tree.output.inserted_nets;
  const auto leaf
      = std::ranges::find_if(nets, [early](const auto& net) -> bool { return std::ranges::find(net->get_loads(), early) != net->get_loads().end(); });
  ASSERT_NE(leaf, nets.end());
  const auto* leaf_driver = (*leaf)->get_driver()->get_inst();
  const auto repeater = std::ranges::find_if(nets, [leaf_driver](const auto& net) -> bool {
    const auto& loads = net->get_loads();
    return loads.size() == 1U && loads.front()->get_inst() == leaf_driver;
  });
  ASSERT_NE(repeater, nets.end());
  const auto& output = (*repeater)->get_driver()->get_location();
  EXPECT_EQ(output.get_y(), 140);
  EXPECT_GE(output.get_x(), 200);
  EXPECT_LT(output.get_x(), 240);
}

TEST(UnifiedCluster, FallsBackToFullCohortWhenTheEarlyBuiltHubIsAtTheSource)
{
  ClusterFixture fixture({0, 40}, 2U);
  for (const int x : {0, 100, 240}) {
    const double arrival = x == 0 ? 0.0 : 0.30;
    for (int sink = 0; sink < 2; ++sink) {
      fixture.addLoad({x, 40}, {.arrival_min_ns = arrival, .arrival_max_ns = arrival});
    }
  }
  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  // The early singleton cannot step toward the source. The nearer late hub
  // joins it only on the fallback, making the frontier fit the source fanout.
  EXPECT_EQ(result.output.tree_output.root_input_pins.size(), 2U);
  EXPECT_EQ(metrics.depths, (std::vector<std::size_t>{2U, 2U, 2U, 2U, 1U, 1U}));
}

TEST(UnifiedCluster, SourceFillingPromotesLateSubtreesAroundAnEarlyHub)
{
  for (const auto count : {5U, 6U, 7U}) {
    SCOPED_TRACE(count);
    ClusterFixture fixture({0, 40}, 4U);
    auto& input = fixture.input;
    input.target_skew_ns = 0.08;
    input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 2.0, .capacitance_per_um_pf = 0.001, .timing_capacitance_per_um_pf = 0.001};
    const auto early_count = count - 3U;
    const double late_arrival = 0.04 + 0.10 * (early_count * input.masters.front().liberty.input_cap_pf) + 0.20 * kSourceSlew;
    for (unsigned i = 0; i < early_count; ++i) {
      fixture.addLoad({20 + 4 * static_cast<int>(i), 40}, {.kind = LoadKind::kExistingClockBranch});
    }
    for (int i = 0; i < 3; ++i) {
      fixture.addLoad({260 + 4 * i, 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = late_arrival, .arrival_max_ns = late_arrival});
    }
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    if (!timing) {
      FAIL() << "Expected a legal driver or closure";
    }
    const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    std::vector<ClusterNode> nodes;
    nodes.reserve(input.loads.size());
    for (const auto& load : input.loads) {
      nodes.push_back({.load = load, .children = {}});
    }
    std::vector<std::size_t> frontier(count);
    std::iota(frontier.begin(), frontier.end(), 0U);

    auto uniform_nodes = nodes;
    LoadGroup uniform_roots;
    uniform_roots.reserve(2U);
    for (const auto ids : {std::span(frontier).first(early_count), std::span(frontier).last(3U)}) {
      const auto loads = std::span(input.loads).subspan(ids.front(), ids.size());
      auto driver = placement.select(loads, input.source.polarity);
      if (!driver) {
        FAIL() << "Expected a legal driver or closure";
      }
      auto& node = uniform_nodes.emplace_back();
      node.load = driver->load;
      node.children.assign(ids.begin(), ids.end());
      node.driver = std::move(driver);
      uniform_roots.push_back(uniform_nodes.size() - 1U);
    }
    AssignmentWork work;
    const auto uniform = CloseTree(input, routing, placement, *timing, uniform_nodes, uniform_roots, work);
    if (!uniform) {
      FAIL() << "Expected a legal driver or closure";
    }
    ASSERT_EQ(uniform->roots, uniform_roots);
    TreeLevel level{.cohorts = {frontier, {}}};
    ASSERT_TRUE(BuildTreeLevel(input, *timing, routing, placement, nodes, level, work));
    const auto mixed = CloseTree(input, routing, placement, *timing, nodes, frontier, work, &level);
    if (!mixed) {
      FAIL() << "Expected a legal driver or closure";
    }
    EXPECT_EQ(mixed->roots.size(), input.max_fanout);
    EXPECT_EQ(mixed->direct_roots, 3U);
    ASSERT_EQ(nodes.size(), count + 1U);
    const auto [min_depth, max_depth] = std::ranges::minmax(mixed->metrics.depths);
    EXPECT_EQ(min_depth, 0U);
    EXPECT_EQ(max_depth, 1U);
    auto children = nodes.back().children;
    std::ranges::sort(children);
    EXPECT_TRUE(std::ranges::equal(children, std::span(frontier).first(early_count)));
    for (const auto id : std::span(frontier).last(3U)) {
      EXPECT_NE(std::ranges::find(mixed->roots, id), mixed->roots.end());
    }
    for (const auto id : frontier) {
      EXPECT_EQ(nodes[id].load.pin, input.loads[id].pin);
      EXPECT_EQ(nodes[id].load.access_geom.point, input.loads[id].access_geom.point);
      EXPECT_EQ(nodes[id].load.arrival_max_ns, input.loads[id].arrival_max_ns);
      EXPECT_TRUE(nodes[id].children.empty());
      EXPECT_FALSE(nodes[id].driver);
    }
    EXPECT_LT(mixed->metrics.arrival_max_ns, uniform->metrics.arrival_max_ns);
    EXPECT_LT(mixed->metrics.buffer_area_um2, uniform->metrics.buffer_area_um2);
    EXPECT_LE(mixed->metrics.arrival_max_ns - mixed->metrics.arrival_min_ns, input.target_skew_ns);

    const auto tree = ClusterSynthesizer::build(input);
    ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
    EXPECT_EQ(tree.output.tree_output.root_input_pins.size(), input.max_fanout);
  }
}

TEST(UnifiedCluster, PromotesSkewLegalMixedClosureWithLowerDelayAndArea)
{
  ClusterFixture fixture({0, 40}, 4U, 800);
  auto& input = fixture.input;
  input.target_skew_ns = 0.08;
  for (const int x : {20, 24, 400, 404, 408}) {
    const double late_arrival = x < 400 ? 0.019 : 0.020;
    for (int sink = 0; sink < 4; ++sink) {
      const double arrival = sink == 0 ? late_arrival : 0.0;
      fixture.addLoad({x, 40}, {.arrival_min_ns = arrival, .arrival_max_ns = arrival});
    }
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  nodes.reserve(input.loads.size());
  for (const auto& load : input.loads) {
    nodes.push_back({load, {}});
  }
  TreeLevel leaves;
  auto& sinks = leaves.cohorts.front();
  sinks.resize(input.loads.size());
  std::iota(sinks.begin(), sinks.end(), 0U);
  AssignmentWork work;
  ASSERT_TRUE(BuildTreeLevel(input, *timing, routing, placement, nodes, leaves, work));
  LoadGroup frontier;
  for (auto& cluster : leaves.clusters.front()) {
    frontier.push_back(AppendCluster(nodes, cluster, sinks));
  }
  ASSERT_EQ(frontier.size(), 5U);
  std::ranges::sort(frontier, {}, [&](auto id) -> std::pair<double, std::size_t> { return {nodes[id].load.arrival_max_ns, id}; });
  TreeLevel level{.cohorts = {frontier, {}}};
  ASSERT_TRUE(BuildTreeLevel(input, *timing, routing, placement, nodes, level, work));
  auto mixed_nodes = nodes;
  const auto mixed = CloseTree(input, routing, placement, *timing, mixed_nodes, frontier, work, &level);
  if (!mixed) {
    FAIL() << "Expected a legal mixed closure";
  }
  ASSERT_EQ(mixed->candidate_kind, "mixed_dissolve");
  LoadGroup uniform_roots;
  for (auto& cluster : level.clusters.front()) {
    uniform_roots.push_back(AppendCluster(nodes, cluster, frontier));
  }
  const auto uniform = CloseTree(input, routing, placement, *timing, nodes, uniform_roots, work);
  if (!uniform) {
    FAIL() << "Expected a legal uniform closure";
  }
  ASSERT_EQ(uniform->candidate_kind, "direct");
  ASSERT_TRUE(BetterClosure(uniform->metrics, mixed->metrics));
  EXPECT_LT(mixed->metrics.arrival_max_ns, uniform->metrics.arrival_max_ns);
  EXPECT_LT(mixed->metrics.buffer_area_um2, uniform->metrics.buffer_area_um2);
  const double mixed_skew = mixed->metrics.arrival_max_ns - mixed->metrics.arrival_min_ns;
  EXPECT_LE(mixed_skew, input.target_skew_ns);

  ClusterSynthMetrics selected;
  const auto promoted = ClusterSynthesizer::build(input, &selected);
  ASSERT_TRUE(promoted.summary.success) << promoted.summary.failure_reason;
  EXPECT_EQ(selected.depths, mixed->metrics.depths);
  EXPECT_DOUBLE_EQ(selected.arrival_max_ns, mixed->metrics.arrival_max_ns);
  EXPECT_DOUBLE_EQ(selected.buffer_area_um2, mixed->metrics.buffer_area_um2);

  input.target_skew_ns = 0.01;
  ASSERT_GT(mixed_skew, input.target_skew_ns);
  const auto retained = ClusterSynthesizer::build(input, &selected);
  ASSERT_TRUE(retained.summary.success) << retained.summary.failure_reason;
  EXPECT_EQ(selected.depths, uniform->metrics.depths);
  EXPECT_DOUBLE_EQ(selected.arrival_max_ns, uniform->metrics.arrival_max_ns);
  EXPECT_DOUBLE_EQ(selected.buffer_area_um2, uniform->metrics.buffer_area_um2);
}

TEST(UnifiedCluster, MixedClosureRoutesInvertedLoadsThroughAnInvertingHub)
{
  ClusterFixture fixture({0, 40}, 4U);
  auto& input = fixture.input;
  input.masters.push_back(makeMaster(true));
  input.target_skew_ns = 0.08;
  for (int i = 0; i < 5; ++i) {
    const auto polarity = i < 2 ? Polarity::kInverted : Polarity::kNonInverted;
    fixture.addLoad({20 + i * 4, 40}, {.kind = LoadKind::kExistingClockBranch, .polarity = polarity});
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a legal driver or closure";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  nodes.reserve(input.loads.size());
  for (const auto& load : input.loads) {
    nodes.push_back({.load = load, .children = {}});
  }
  AssignmentWork work;
  const LoadGroup frontier{0U, 1U, 2U, 3U, 4U};
  TreeLevel level{.cohorts = {{LoadGroup{2U, 3U, 4U}, LoadGroup{0U, 1U}}}};
  ASSERT_TRUE(BuildTreeLevel(input, *timing, routing, placement, nodes, level, work));
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work, &level);
  if (!closed) {
    FAIL() << "Expected a legal driver or closure";
  }
  EXPECT_EQ(closed->roots.size(), 4U);
  EXPECT_EQ(closed->direct_roots, 3U);
  ASSERT_EQ(nodes.size(), input.loads.size() + 1U);
  const auto& driver = nodes.back().driver;
  if (!driver) {
    FAIL() << "Expected a legal driver or closure";
  }
  EXPECT_TRUE(driver->master->driver.liberty.timing_arc.negative_unate);
  auto children = nodes.back().children;
  std::ranges::sort(children);
  EXPECT_EQ(children, (std::vector<std::size_t>{0U, 1U}));
  for (const auto id : closed->roots) {
    EXPECT_EQ(nodes[id].load.polarity, input.source.polarity);
  }
}

TEST(UnifiedCluster, MixedClosureRequiresSourceRoomAndFewerHubs)
{
  for (const auto& [count, fanout] : {std::pair{4U, 4U}, std::pair{7U, 3U}, std::pair{8U, 4U}}) {
    SCOPED_TRACE(count);
    ClusterFixture fixture({0, 40}, fanout);
    auto& input = fixture.input;
    input.target_skew_ns = 0.08;
    for (unsigned i = 0U; i < count; ++i) {
      const double arrival = i == count - 1U ? input.target_skew_ns : 0.0;
      fixture.addLoad({20 + 4 * static_cast<int>(i), 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = arrival, .arrival_max_ns = arrival});
    }
    const RouteEstimator routing(input.route_rc, input.obstructions);
    const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
    if (!timing) {
      FAIL() << "Expected a calibrated timing model";
    }
    const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    std::vector<ClusterNode> nodes;
    nodes.reserve(input.loads.size());
    for (const auto& load : input.loads) {
      nodes.push_back({load, {}});
    }
    LoadGroup frontier(count);
    std::iota(frontier.begin(), frontier.end(), 0U);
    AssignmentWork work;
    auto retained_nodes = nodes.size();
    if (count <= fanout) {
      const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work);
      if (!closed) {
        FAIL() << "Expected a legal direct closure";
      }
      EXPECT_EQ(closed->candidate_kind, "direct");
      EXPECT_EQ(closed->roots, frontier);
      EXPECT_LE(closed->metrics.arrival_max_ns - closed->metrics.arrival_min_ns, input.target_skew_ns);
    } else {
      TreeLevel level{.cohorts = {frontier, {}}};
      ASSERT_TRUE(BuildTreeLevel(input, *timing, routing, placement, nodes, level, work));
      const auto& groups = level.clusters.front();
      ASSERT_EQ(groups.size(), (count + fanout - 1U) / fanout);
      const auto work_before = work;
      const auto closed = CloseTree(input, routing, placement, *timing, nodes, frontier, work, &level);
      if (groups.size() >= fanout) {
        EXPECT_FALSE(closed);
        EXPECT_EQ(work.nearest_queries, work_before.nearest_queries);
        EXPECT_EQ(work.candidates_scored, work_before.candidates_scored);
      } else {
        if (!closed) {
          FAIL() << "Expected an equal-depth closure with additional hubs";
        }
        EXPECT_EQ(closed->candidate_kind, "direct_wide");
        EXPECT_EQ(closed->direct_roots, 0U);
        EXPECT_GT(closed->roots.size(), groups.size());
        EXPECT_EQ(closed->metrics.depths, std::vector<std::size_t>(count, 1U));
        retained_nodes += closed->roots.size();
      }
    }
    EXPECT_EQ(nodes.size(), retained_nodes);
    const auto tree = ClusterSynthesizer::build(input);
    ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
    if (count == 8U) {
      EXPECT_EQ(tree.output.inserted_insts.size(), 2U);
      EXPECT_EQ(tree.output.tree_output.root_input_pins.size(), 2U);
    }
  }
}

TEST(UnifiedCluster, ClosesAtFullFanoutWhenAnEqualDepthLevelPricesBetter)
{
  ClusterFixture fixture({200, 200}, 4U);
  auto& input = fixture.input;
  auto weak = makeMaster(false, 0.026);
  weak.liberty.cell_master = "WEAK";
  input.masters.front().liberty.area_um2 = 4.0;
  input.masters.push_back(weak);
  for (const int y : {80, 320}) {
    for (const int x : {80, 320}) {
      for (const int offset : {0, 10}) {
        fixture.addLoad({x + offset, y}, {.kind = LoadKind::kExistingClockBranch});
      }
    }
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  nodes.reserve(input.loads.size());
  for (const auto& load : input.loads) {
    nodes.push_back({load, {}});
  }
  LoadGroup frontier(input.loads.size());
  std::iota(frontier.begin(), frontier.end(), 0U);
  TreeLevel level{.cohorts = {frontier, {}}};
  AssignmentWork work;
  ASSERT_TRUE(BuildTreeLevel(input, *timing, routing, placement, nodes, level, work));
  ASSERT_EQ(level.clusters[0].size(), 2U);

  auto base_nodes = nodes;
  LoadGroup base_roots;
  for (auto cluster : level.clusters[0]) {
    base_roots.push_back(AppendCluster(base_nodes, cluster, frontier));
  }
  const auto base = CloseTree(input, routing, placement, *timing, base_nodes, base_roots, work);
  const auto wide = CloseTree(input, routing, placement, *timing, nodes, frontier, work, &level);
  if (!base || !wide) {
    FAIL() << "Expected both equal-depth candidates to close legally";
  }
  EXPECT_EQ(base->candidate_kind, "direct");
  EXPECT_EQ(wide->candidate_kind, "direct_wide");
  EXPECT_EQ(wide->roots.size(), input.max_fanout);
  EXPECT_TRUE(BetterClosure(wide->metrics, base->metrics));
  EXPECT_EQ(wide->metrics.depths, std::vector<std::size_t>(input.loads.size(), 1U));
  for (const auto root : wide->roots) {
    EXPECT_EQ(nodes[root].children.size(), 2U);
  }
}

TEST(UnifiedCluster, PricesTwoBalancedStagesBeforeGreedyClosureFits)
{
  ClusterFixture fixture({200, 200}, 4U);
  auto& input = fixture.input;
  for (const int y : {80, 320}) {
    for (const int x : {80, 320}) {
      for (const int offset : {0, 5, 30, 35}) {
        fixture.addLoad({x + offset, y}, {.kind = LoadKind::kExistingClockBranch});
      }
    }
  }
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated timing model";
  }
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes;
  nodes.reserve(input.loads.size());
  for (const auto& load : input.loads) {
    nodes.push_back({load, {}});
  }
  LoadGroup frontier(nodes.size());
  std::iota(frontier.begin(), frontier.end(), 0U);
  TreeLevel level{.cohorts = {frontier, {}}};
  AssignmentWork work;
  ASSERT_TRUE(BuildTreeLevel(input, *timing, routing, placement, nodes, level, work));
  ASSERT_EQ(level.clusters[0].size(), 4U);
  ASSERT_FALSE(icts::clustering::CanCloseFrontier(frontier.size(), input.max_fanout));

  auto rejected_input = input;
  rejected_input.source.cap_limit_pf = 0.005;
  EXPECT_FALSE(CloseTree(rejected_input, routing, placement, *timing, nodes, frontier, work, &level));
  ASSERT_EQ(nodes.size(), frontier.size());
  const auto wide = CloseTree(input, routing, placement, *timing, nodes, frontier, work, &level);
  if (!wide) {
    FAIL() << "Expected a legal full-fanout two-stage closure";
  }
  EXPECT_EQ(wide->candidate_kind, "direct_wide");
  ASSERT_EQ(wide->roots.size(), input.max_fanout);
  EXPECT_EQ(wide->direct_roots, 0U);
  EXPECT_EQ(wide->metrics.depths, std::vector<std::size_t>(frontier.size(), 2U));
  LoadGroup covered;
  for (const auto root : wide->roots) {
    ASSERT_EQ(nodes[root].children.size(), 2U);
    for (const auto hub : nodes[root].children) {
      ASSERT_EQ(nodes[hub].children.size(), 2U);
      covered.insert(covered.end(), nodes[hub].children.begin(), nodes[hub].children.end());
    }
  }
  EXPECT_TRUE(std::ranges::is_permutation(covered, frontier));
  for (const auto id : frontier) {
    EXPECT_EQ(nodes[id].load.access_geom.point, input.loads[id].access_geom.point);
  }
}

TEST(UnifiedCluster, StalledEarliestSubtreePairsBeforeDeferredPeersCanStack)
{
  ClusterFixture fixture({0, 40}, 2U);
  auto* const early = fixture.addLoad({20, 40}, {.kind = LoadKind::kExistingClockBranch});
  auto* const near = fixture.addLoad({23, 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.2, .arrival_max_ns = 0.2});
  fixture.addLoad({24, 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.2, .arrival_max_ns = 0.2});
  fixture.addLoad({25, 40}, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.2, .arrival_max_ns = 0.2});
  const auto tree = ClusterSynthesizer::build(fixture.input);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_TRUE(std::ranges::any_of(tree.output.inserted_nets, [&](const auto& net) -> bool {
    const auto& loads = net->get_loads();
    return std::ranges::find(loads, early) != loads.end() && std::ranges::find(loads, near) != loads.end();
  }));
}

TEST(UnifiedCluster, ClosesParallelLongLegsAlongOneSharedSourceTrunk)
{
  ClusterFixture fixture({100, 10000}, 4U, 24000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.06;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  fixture.addLoad({18100, 10000}, {.kind = LoadKind::kExistingClockBranch});
  fixture.addLoad({18200, 10000}, {.kind = LoadKind::kExistingClockBranch});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a legal timing";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes{{.load = input.loads[0], .children = {}}, {.load = input.loads[1], .children = {}}};
  AssignmentWork work;
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, {0U, 1U}, work);
  if (!closed) {
    FAIL() << "Expected a legal closed";
  }
  ASSERT_EQ(closed->roots.size(), 1U) << "area=" << closed->metrics.buffer_area_um2 << " wire=" << closed->metrics.routed_wirelength_um
                                      << " grouped=" << closed->metrics.used_final_buffer_level << " considered nodes=" << nodes.size();
  auto root = closed->roots.front();
  while (nodes[root].children.size() == 1U) {
    root = nodes[root].children.front();
  }
  EXPECT_EQ(nodes[root].children, (std::vector<std::size_t>{0U, 1U}));
  EXPECT_LT(closed->metrics.routed_wirelength_um, 2000.0);
}

TEST(UnifiedCluster, ConvergesOffsetSubtreesOnASharedRectilinearTrunk)
{
  const Point<int> source{100, 10000};
  const Point<int> first{100, 20000};
  const Point<int> second{3000, 18500};
  ClusterFixture fixture(source, 4U, 24000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.06;
  input.max_cap_pf = 0.08;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  fixture.addLoad(first, {.kind = LoadKind::kExistingClockBranch});
  fixture.addLoad(second, {.kind = LoadKind::kExistingClockBranch, .arrival_min_ns = 0.08, .arrival_max_ns = 0.08});
  const auto junction = icts::RectilinearJunction(source, first, second);
  EXPECT_EQ(junction, Point<int>(source.get_x(), second.get_y()));
  const double separate = ManhattanDbu(source, first) + ManhattanDbu(source, second);
  const double shared = ManhattanDbu(source, junction) + ManhattanDbu(first, junction) + ManhattanDbu(second, junction);
  EXPECT_LT(shared, separate);

  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  ASSERT_EQ(tree.output.tree_output.root_input_pins.size(), 1U);
  EXPECT_TRUE(std::ranges::any_of(tree.output.inserted_nets, [](const auto& net) -> bool { return net->get_loads().size() == 2U; }));
  EXPECT_LT(metrics.routed_wirelength_um, separate / input.route_rc.dbu_per_um);
}

TEST(UnifiedCluster, ClosesDistantMacroArrayWithLegalRepeaterHops)
{
  ClusterFixture fixture({100, 10000}, 4U, 24000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.04;
  input.route_rc.resistance_per_um_ohm = 0.9;
  input.route_rc.capacitance_per_um_pf = 0.00018;
  input.route_rc.timing_capacitance_per_um_pf = 0.0002;
  input.obstructions.horizontal_blocked.push_back({7000, 7500, 11500, 12500});
  for (const auto x : {18000, 18800}) {
    for (const auto y : {8000, 12000}) {
      const icts::ClockWireRect box{x - 200, y - 300, x + 200, y + 300};
      input.obstructions.horizontal_blocked.push_back(box);
      input.placement.reserved_rects.emplace_back(x - 200, y - 300, x + 200, y + 300);
      fixture.addLoad({x, y},
                      {.kind = LoadKind::kSinkMacro, .access_geom = {.point = {x, y}, .macro_box = icts::Rect<int>(x - 200, y - 300, x + 200, y + 300)}});
    }
  }
  input.obstructions.vertical_blocked = input.obstructions.horizontal_blocked;
  input.placement.reserved_rects.emplace_back(7000, 7500, 11500, 12500);

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto direct = routing.measure(input.source.point, input.loads);
  if (!direct) {
    FAIL() << "No direct obstacle-aware route";
  }
  EXPECT_GT(direct->physical_load_pf, input.source.cap_limit_pf);

  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_EQ(metrics.terminal_count, 4U);
  EXPECT_EQ(metrics.checked_net_count, tree.output.inserted_nets.size() + 1U);
  EXPECT_GE(std::ranges::min(metrics.depths), 2U);
  EXPECT_LE(std::ranges::max(metrics.depths) - std::ranges::min(metrics.depths), 1U);
  EXPECT_LT(metrics.arrival_max_ns - metrics.arrival_min_ns, 0.1);
  for (const auto& arc : tree.output.propagation_arcs) {
    EXPECT_TRUE(routing.outsideObstructions(arc.input_pin->get_location()));
    EXPECT_TRUE(routing.outsideObstructions(arc.output_pin->get_location()));
  }
}

TEST(UnifiedCluster, LeavesMacroSideSingletonUnwrappedDuringAscent)
{
  ClusterFixture fixture({900, 5000}, 8U, 20000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.07;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  input.obstructions = {{{7500, 1000, 12000, 7500}}, {{7500, 1000, 12000, 7500}}, {}};
  input.placement.reserved_rects.emplace_back(7500, 1000, 12000, 7500);
  for (int i = 0; i < 160; ++i) {
    fixture.addLoad({1500 + 70 * (i % 20), 3800 + 100 * (i / 20)});
  }
  for (int i = 0; i < 3; ++i) {
    fixture.addLoad({15100, 5000 + i * 10});
  }

  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_EQ(metrics.terminal_count, 163U);
  EXPECT_GE(std::ranges::max(metrics.depths), 3U);
  for (const auto& arc : tree.output.propagation_arcs) {
    const auto& loads = arc.output_pin->get_net()->get_loads();
    if (loads.size() == 1U) {
      const auto site_pitch = input.placement.rows.front().pitch_x_dbu;
      EXPECT_GE(ManhattanDbu(arc.output_pin->get_location(), loads.front()->get_location()), site_pitch);
    }
  }
}

TEST(UnifiedCluster, ClosesLongLegWithMinimumAreaRobustRepeatersAndPreservesLegalShortLeg)
{
  ClusterFixture fixture({100, 10000}, 4U, 24000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.06;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  auto weak = makeMaster(false, 0.105, 1.85);
  weak.liberty.cell_master = "X8";
  auto fast = makeMaster(false, 0.105, 0.48);
  fast.liberty.cell_master = "X20";
  fast.liberty.area_um2 = 2.4;
  input.masters = {weak, fast};
  fixture.addLoad({150, 10000});
  fixture.addLoad({18100, 10000});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "No trunk timing model";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  std::vector<ClusterNode> nodes{{.load = input.loads[0], .children = {}}, {.load = input.loads[1], .children = {}}};
  AssignmentWork work;
  const auto closed = CloseTree(input, routing, placement, *timing, nodes, {0U, 1U}, work);
  if (!closed) {
    FAIL() << "No certified source closure";
  }
  ASSERT_EQ(closed->roots.size(), 2U);
  EXPECT_EQ(closed->roots.front(), 0U);
  EXPECT_EQ(closed->metrics.depths.front(), 0U);
  EXPECT_GE(closed->metrics.depths.back(), 2U);
  std::size_t hops = 0U;
  for (auto id = closed->roots.back(); id != 1U; id = nodes[id].children.front()) {
    ASSERT_EQ(nodes[id].children.size(), 1U);
    const auto& choice = nodes[id].driver;
    if (!choice) {
      FAIL() << "The long leg terminated before reaching its original load";
    }
    const auto& driver = *choice;
    ++hops;
    EXPECT_EQ(driver.master->driver.liberty.cell_master, weak.liberty.cell_master);
    EXPECT_LE(driver.route.timing_load_pf, driver.master->safe_cap_pf);
    const auto response = StageTimingModel::evaluateDriver(driver.master->driver.liberty, timing->referenceSlew(), driver.route.timing_load_pf,
                                                           icts::FastStaAnalysisKind::kLate);
    if (!response) {
      FAIL() << "Expected characterized repeater timing";
    }
    EXPECT_LE(std::ranges::max(response->slew_ns), timing->robustSlewLimit());
  }
  EXPECT_EQ(hops, closed->metrics.depths.back());
}

TEST(UnifiedCluster, ComparesCompactTopLevelsInsteadOfClosingParallelTrunks)
{
  ClusterFixture fixture({100, 10000}, 16U, 24000, 100);
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.06;
  input.max_cap_pf = 0.075;
  input.route_rc = {.dbu_per_um = 10, .resistance_per_um_ohm = 0.9, .capacitance_per_um_pf = 0.00018, .timing_capacitance_per_um_pf = 0.0002};
  for (const int x : {16600, 17400, 18200}) {
    for (int i = 0; i < 4; ++i) {
      fixture.addLoad({x + 20 * i, 10000}, {.kind = LoadKind::kExistingClockBranch, .sink_weight = 16U});
    }
  }

  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  EXPECT_EQ(metrics.terminal_count, 192U);
  auto roots = tree.output.tree_output.root_input_pins;
  while (roots.size() == 1U) {
    const auto arc = std::ranges::find(tree.output.propagation_arcs, roots.front(), &icts::ClockPropagationArc::input_pin);
    ASSERT_NE(arc, tree.output.propagation_arcs.end());
    roots = arc->output_pin->get_net()->get_loads();
  }
  EXPECT_GE(roots.size(), 2U);
  EXPECT_LE(roots.size(), 4U);
}

TEST(UnifiedCluster, OffersLoadSideBendWhenMedianIsClearAndKeepsSmallerOwnNetKey)
{
  ClusterFixture fixture({40, 50}, 4U);
  auto& input = fixture.input;
  input.obstructions = {{{160, 30, 240, 70}}, {{160, 30, 240, 70}}, {}};
  input.placement.blockages.push_back({.bounds = {160, 30, 240, 70}, .max_density = std::nullopt});
  input.route_rc.resistance_per_um_ohm = 2.0;
  input.route_rc.capacitance_per_um_pf = input.route_rc.timing_capacitance_per_um_pf = 0.002;
  fixture.addLoad({90, 50});
  fixture.addLoad({100, 50});
  fixture.addLoad({270, 50});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto anchors = MakeDriverAnchors(input.loads, routing);
  ASSERT_EQ(anchors.size(), 2U);
  EXPECT_EQ(anchors.front().point, Point<int>(100, 50));
  EXPECT_TRUE(routing.outsideObstructions(anchors.front().point));
  EXPECT_EQ(anchors.back().kind, AnchorKind::kMacroEscape);
  const auto bend = anchors.back().point;
  EXPECT_TRUE(bend.get_y() == 30 || bend.get_y() == 70);
  EXPECT_TRUE(routing.outsideObstructions(bend));

  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected a calibrated master";
  }
  const auto polarity = input.source.polarity;
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto median = placement.selectRobustAt(input.loads, polarity, anchors.front().point);
  const auto escape = placement.selectRobustAt(input.loads, polarity, bend);
  const auto selected = placement.select(input.loads, polarity);
  if (!median || !escape || !selected) {
    FAIL() << "Expected both anchors to be legal";
  }
  const auto key = [](const auto& candidate) -> std::pair<double, double> { return {candidate.score_ns, candidate.route.wirelength_um}; };
  ASSERT_NE(key(*median), key(*escape));
  EXPECT_EQ(key(*selected), std::min(key(*median), key(*escape)));
  EXPECT_EQ(selected->anchor, key(*median) < key(*escape) ? AnchorKind::kMedian : AnchorKind::kMacroEscape);
}

TEST(UnifiedCluster, MeasuresTheDoorPathToAViaCoveredMacroPin)
{
  const ClockRouteObstructions obstructions{{{100, 100, 300, 200}}, {}, {{100, 100, 300, 200}}};
  const ClockRouteSegmentRc rc{.dbu_per_um = 10, .resistance_per_um_ohm = 2.0, .capacitance_per_um_pf = 0.002};
  const RouteEstimator routing(rc, obstructions);
  const std::array loads{ClockLoad{.kind = LoadKind::kSinkMacro, .access_geom = {.point = {200, 110}}, .pin_cap_pf = 0.005}};
  const auto measured = routing.measure({350, 110}, loads);
  if (!measured) {
    FAIL() << "Expected a route through the clearance door";
  }
  EXPECT_NEAR(measured->wirelength_um, 17.0, kTolerance);
}

TEST(UnifiedCluster, AvoidsHardMacroWithEscapeAnchorAndRoutedDetour)
{
  ClusterFixture fixture({100, 50}, 4U);
  fixture.input.placement.blockages.push_back({.bounds = {160, 30, 240, 70}, .max_density = std::nullopt});
  auto& input = fixture.input;
  input.source.cap_limit_pf = 0.025;
  input.route_rc.resistance_per_um_ohm = 1.5;
  input.route_rc.capacitance_per_um_pf = 0.0001;
  input.route_rc.timing_capacitance_per_um_pf = 0.0001;
  input.obstructions = {{{160, 30, 240, 70}}, {{160, 30, 240, 70}}, {}};
  fixture.addLoad({200, 20});
  fixture.addLoad({200, 80});
  fixture.addLoad({270, 50});
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto anchors = MakeDriverAnchors(input.loads, routing);
  EXPECT_EQ(anchors.front().point, Point<int>(200, 50));
  const auto escape = std::ranges::find(anchors, AnchorKind::kMacroEscape, &icts::clustering::DriverAnchor::kind);
  ASSERT_NE(escape, anchors.end());
  EXPECT_EQ(escape->point, Point<int>(200, 30));
  const auto route = routing.measure(input.source.point, std::span<const ClockLoad>(input.loads).last(1));
  if (!route) {
    FAIL() << "route is unavailable";
  }
  EXPECT_NEAR(route->wirelength_um, 21.0, kTolerance);
  EXPECT_EQ(routing.detourLowerBound(input.source.point, input.loads.back().access_geom), 40.0);
  const std::array macro_pin{ClockLoad{.kind = LoadKind::kSinkMacro, .access_geom = {.point = {190, 50}, .macro_box = icts::Rect<int>(160, 30, 240, 70)}}};
  const auto macro_route = routing.measure(input.source.point, macro_pin);
  if (!macro_route) {
    FAIL() << "macro pin access is unavailable";
  }
  EXPECT_NEAR(macro_route->wirelength_um, 13.0, kTolerance);

  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  ASSERT_EQ(tree.output.inserted_insts.size(), 1U);
  const auto origin = tree.output.inserted_insts.front()->get_location();
  EXPECT_TRUE(origin.get_x() + 4 <= 160 || origin.get_x() >= 240 || origin.get_y() + 4 <= 30 || origin.get_y() >= 70);
  EXPECT_EQ(metrics.depths, std::vector<std::size_t>(3U, 1U));
  const auto position = tree.output.tree_output.root_input_pin->get_location();
  const std::array root_load{ClockLoad{.access_geom = {.point = position}, .pin_cap_pf = input.masters.front().liberty.input_cap_pf}};
  const auto upstream = routing.measure(input.source.point, root_load);
  if (!upstream) {
    FAIL() << "source cannot reach the macro-escape driver";
  }
  EXPECT_NEAR(upstream->wirelength_um, ManhattanDbu(input.source.point, position) / input.route_rc.dbu_per_um, kTolerance);
}

auto median(std::vector<std::size_t> values) -> std::size_t
{
  std::ranges::sort(values);
  return values.empty() ? 0U : values[values.size() / 2U];
}

TEST(UnifiedCluster, ScalesFromTwoThousandToTwentyThousandSinks)
{
  constexpr std::array<std::size_t, 4U> sizes{2000U, 5000U, 10000U, 20000U};
  constexpr unsigned fanout_budget = 16U;
  std::cout << "sinks cpu_ms wall_ms leaf_fanout_median internal_fanout_median min_depth median_depth max_depth initial_skew_ns drv_violations nearest_queries "
               "candidates_scored\n";
  for (const auto count : sizes) {
    const auto side = static_cast<int>(std::ceil(std::sqrt(count)));
    ClusterFixture fixture({0, 0}, fanout_budget, (side + 1) * 20, 20);
    auto& input = fixture.input;
    input.route_rc.resistance_per_um_ohm = 1.0;
    input.route_rc.capacitance_per_um_pf = 0.00012;
    input.route_rc.timing_capacitance_per_um_pf = 0.00015;
    std::mt19937 random(static_cast<std::mt19937::result_type>(count));
    std::uniform_int_distribution<int> jitter(-4, 4);
    for (std::size_t index = 0U; index < count; ++index) {
      const auto x = static_cast<int>(index % static_cast<std::size_t>(side)) * 20 + 10;
      const auto y = static_cast<int>(index / static_cast<std::size_t>(side)) * 20 + 10;
      fixture.addLoad({x + jitter(random), y + jitter(random)});
    }
    ClusterSynthMetrics metrics;
    const auto wall_start = std::chrono::steady_clock::now();
    const auto cpu_start = std::clock();
    const auto tree = ClusterSynthesizer::build(input, &metrics);
    const double cpu_ms = 1000.0 * static_cast<double>(std::clock() - cpu_start) / CLOCKS_PER_SEC;
    const double wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wall_start).count();
    ASSERT_TRUE(tree.summary.success) << count << " sinks: " << tree.summary.failure_reason;
    ASSERT_EQ(metrics.depths.size(), count);
    EXPECT_LE(metrics.candidates_scored, metrics.nearest_queries * 12U);
    EXPECT_LE(metrics.nearest_queries, count * 6U);
    EXPECT_GE(median(metrics.leaf_fanouts), 12U);
    EXPECT_GT(median(metrics.internal_fanouts), 2U);
    const auto [min_depth, max_depth] = std::ranges::minmax(metrics.depths);
    EXPECT_EQ(min_depth, max_depth);
    EXPECT_TRUE(std::ranges::all_of(tree.output.inserted_nets, [](const auto& net) -> bool { return net->get_loads().size() <= fanout_budget; }));
    const double skew = metrics.arrival_max_ns - metrics.arrival_min_ns;
    ASSERT_EQ(metrics.terminal_count, count);
    ASSERT_EQ(metrics.checked_net_count, tree.output.inserted_nets.size() + 1U);
    // Closing a tree certifies the source and each emitted net at propagated slew.
    std::cout << std::fixed << std::setprecision(6) << count << ' ' << cpu_ms << ' ' << wall_ms << ' ' << median(metrics.leaf_fanouts) << ' '
              << median(metrics.internal_fanouts) << ' ' << min_depth << ' ' << median(metrics.depths) << ' ' << max_depth << ' ' << skew << " 0 "
              << metrics.nearest_queries << ' ' << metrics.candidates_scored << '\n';
  }
}

TEST(UnifiedCluster, PrepareAppliesPerClockSdcTransitionBudgetWhenTighterThanMaxBufTran)
{
  const auto library
      = (std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "data_manager/adapter/fast_sta/FastSTAContracts.lib").string();
  dmInst->get_config().set_lib_paths({library});
  ASSERT_TRUE(dmInst->readLib({library}));

  idb::IdbLayout layout;
  auto layout_units = std::make_unique<idb::IdbUnits>();
  layout_units->set_microns_dbu(1000);
  layout.set_units(layout_units.release());

  auto* site = layout.get_sites()->add_site_list("CORE_200");
  site->set_type_core();
  site->set_width(200);
  site->set_height(1000);
  ASSERT_NE(layout.get_rows()->createRow("ROW_0", site, 0, 0, idb::IdbOrient::kN_R0, 50, 1, 200, 0), nullptr);

  auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("MET1", "ROUTING"));
  ASSERT_NE(layer, nullptr);
  layer->set_width(100);
  layer->set_resistance(0.1);
  layer->set_capacitance(0.001);
  layer->set_edge_capacitance(0.0001);
  layout.get_layers()->add_routing_layer(layer);

  auto* master = layout.get_cell_master_list()->set_cell_master("GOODBUF");
  ASSERT_NE(master, nullptr);
  master->set_width(1000);
  master->set_height(1000);
  const auto add_term = [&](const std::string& name, idb::IdbConnectDirection direction, int32_t x, int32_t y) -> void {
    auto* term = master->add_term(name);
    term->set_direction(direction);
    term->set_average_position(x, y);
    term->set_bounding_box(x - 20, y - 20, x + 20, y + 20);
    term->add_port()->add_layer_shape()->add_rect(x - 20, y - 20, x + 20, y + 20);
  };
  add_term("A", idb::IdbConnectDirection::kInput, 200, 500);
  add_term("Y", idb::IdbConnectDirection::kOutput, 800, 500);

  idb::IdbDesign design(&layout);
  auto design_units = std::make_unique<idb::IdbUnits>();
  design_units->set_microns_dbu(1000);
  design.set_units(design_units.release());

  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);

  icts::Config config;
  config.set_max_buf_tran(0.5);
  config.set_max_sink_tran(0.5);
  config.set_max_cap(0.5);
  config.set_max_fanout(8U);
  config.set_skew_bound(0.05);
  config.set_wire_width(0.1);
  config.set_routing_layers({1U});
  config.set_buffer_types({"GOODBUF"});
  config.set_sdc_clock_transition_ns("clk_tight", 0.15);

  Pin source("clk_i", icts::PinType::kIn, {0, 500}, nullptr, nullptr, true);
  Pin load_pin("sink/CLK", icts::PinType::kIn, {2000, 500});
  icts::Net root_net("clk_net");
  root_net.set_driver(&source);
  root_net.set_loads({&load_pin});
  const std::array<icts::ClockLoad, 1> loads{{{.access_geom = {.point = {2000, 500}}, .pin_cap_pf = 0.01, .slew_limit_ns = 0.15, .pin = &load_pin}}};
  const icts::EdgeValues source_slew{0.03, 0.03};

  const auto tightened = icts::clustering::ClusterSynthesizer::prepare(wrapper, config, root_net, loads, source_slew, "tight", {}, "clk_tight", true);
  if (!tightened.has_value()) {
    FAIL() << "Expected tightened UnifiedCluster input.";
  }
  EXPECT_DOUBLE_EQ(tightened->max_slew_ns, 0.15);
  ASSERT_EQ(tightened->loads.size(), 1U);
  EXPECT_DOUBLE_EQ(tightened->loads.front().slew_limit_ns, 0.15);

  const auto unconstrained = icts::clustering::ClusterSynthesizer::prepare(wrapper, config, root_net, loads, source_slew, "other", {}, "clk_other", true);
  if (!unconstrained.has_value()) {
    FAIL() << "Expected unconstrained UnifiedCluster input.";
  }
  EXPECT_DOUBLE_EQ(unconstrained->max_slew_ns, 0.5);
  ASSERT_EQ(unconstrained->loads.size(), 1U);
  EXPECT_DOUBLE_EQ(unconstrained->loads.front().slew_limit_ns, 0.15);
}

TEST(UnifiedCluster, ClosureUsesSameEdgeSkewAndExcludesIntrinsicSourceDelay)
{
  ClusterSynthMetrics balanced;
  balanced.arrival_min_ns = 0.840;
  balanced.arrival_max_ns = 1.394;
  balanced.edge_arrival_min_ns = {1.349, 0.840};
  balanced.edge_arrival_max_ns = {1.394, 0.885};
  balanced.intrinsic_source_delay_ns = 1.125;
  balanced.buffer_area_um2 = 71.68;
  balanced.routed_wirelength_um = 2780.0;

  auto mixed = balanced;
  mixed.arrival_min_ns = 0.588;
  mixed.edge_arrival_min_ns = {1.239, 0.588};
  mixed.edge_arrival_max_ns = {1.394, 0.743};
  mixed.buffer_area_um2 = 63.84;
  mixed.routed_wirelength_um = 2728.0;

  EXPECT_NEAR(balanced.skewNs(), 0.045, kTolerance);
  EXPECT_NEAR(mixed.skewNs(), 0.155, kTolerance);
  EXPECT_TRUE(BetterClosure(balanced, mixed));
  EXPECT_FALSE(BetterClosure(mixed, balanced));

  ClusterSynthMetrics scalar_only;
  scalar_only.arrival_min_ns = 0.2;
  scalar_only.arrival_max_ns = 0.35;
  EXPECT_NEAR(scalar_only.skewNs(), 0.15, kTolerance);
}

TEST(UnifiedCluster, SingleLoadLibertySourceClosesWithoutBufferWhenElectricallyLegal)
{
  ClusterFixture legal_fixture({20, 40}, 16U);
  auto* sink_pin = legal_fixture.addLoad({40, 40});
  legal_fixture.input.source.liberty = makeMaster().liberty;

  ClusterSynthMetrics metrics;
  const auto legal_result = ClusterSynthesizer::build(legal_fixture.input, &metrics);
  ASSERT_TRUE(legal_result.summary.success) << legal_result.summary.failure_reason;
  EXPECT_TRUE(legal_result.output.inserted_insts.empty());
  EXPECT_TRUE(legal_result.output.inserted_nets.empty());
  ASSERT_EQ(legal_result.output.tree_output.root_input_pins.size(), 1U);
  EXPECT_EQ(legal_result.output.tree_output.root_input_pins.front(), sink_pin);
  EXPECT_EQ(metrics.depths, (std::vector<std::size_t>{0U}));

  ClusterFixture port_fixture({20, 40}, 16U);
  port_fixture.addLoad({40, 40});
  const auto port_result = ClusterSynthesizer::build(port_fixture.input);
  ASSERT_TRUE(port_result.summary.success) << port_result.summary.failure_reason;
  EXPECT_FALSE(port_result.output.inserted_insts.empty());

  ClusterFixture long_fixture({0, 40}, 16U, 40000);
  long_fixture.addLoad({30000, 40});
  long_fixture.input.route_rc.resistance_per_um_ohm = 5.0;
  long_fixture.input.route_rc.capacitance_per_um_pf = 0.01;
  long_fixture.input.route_rc.timing_capacitance_per_um_pf = 0.01;
  long_fixture.input.source.liberty = makeMaster(false, 0.2).liberty;
  const auto long_result = ClusterSynthesizer::build(long_fixture.input);
  ASSERT_TRUE(long_result.summary.success) << long_result.summary.failure_reason;
  EXPECT_FALSE(long_result.output.inserted_insts.empty());
}

TEST(UnifiedCluster, ShouldDropRootRepeaterUsesObjectiveConsistentGuard)
{
  constexpr double target_skew = 0.080;

  ClusterSynthMetrics incumbent;
  incumbent.arrival_min_ns = 0.751;
  incumbent.arrival_max_ns = 1.081;
  incumbent.edge_arrival_min_ns = {0.871, 0.751};
  incumbent.edge_arrival_max_ns = {1.081, 0.940};
  incumbent.intrinsic_source_delay_ns = 0.046;
  incumbent.buffer_area_um2 = 4469.92;
  incumbent.routed_wirelength_um = 149110.0;

  auto accepted_drop = incumbent;
  accepted_drop.arrival_min_ns = 0.698;
  accepted_drop.arrival_max_ns = 1.027;
  accepted_drop.edge_arrival_min_ns = {0.810, 0.698};
  accepted_drop.edge_arrival_max_ns = {1.027, 0.896};
  accepted_drop.buffer_area_um2 = 4467.12;
  accepted_drop.routed_wirelength_um = 149100.0;
  EXPECT_TRUE(ShouldDropRootRepeater(accepted_drop, incumbent, target_skew));

  auto worse_skew_worse_time = incumbent;
  worse_skew_worse_time.arrival_max_ns = 1.079;
  worse_skew_worse_time.edge_arrival_min_ns = {0.840, 0.720};
  worse_skew_worse_time.edge_arrival_max_ns = {1.079, 0.940};
  EXPECT_FALSE(ShouldDropRootRepeater(worse_skew_worse_time, incumbent, target_skew));

  auto legal_incumbent = incumbent;
  legal_incumbent.edge_arrival_min_ns = {1.011, 0.870};
  legal_incumbent.edge_arrival_max_ns = {1.081, 0.940};
  auto illegal_drop = accepted_drop;
  illegal_drop.edge_arrival_min_ns = {0.937, 0.800};
  illegal_drop.edge_arrival_max_ns = {1.027, 0.890};
  EXPECT_FALSE(ShouldDropRootRepeater(illegal_drop, legal_incumbent, target_skew));

  auto later_arrival = accepted_drop;
  later_arrival.arrival_max_ns = 1.082;
  EXPECT_FALSE(ShouldDropRootRepeater(later_arrival, incumbent, target_skew));

  auto longer_wire = accepted_drop;
  longer_wire.routed_wirelength_um = 149111.0;
  EXPECT_FALSE(ShouldDropRootRepeater(longer_wire, incumbent, target_skew));
}

TEST(TopologyClosureTest, CanCloseFrontierHandlesFanoutBounds)
{
  EXPECT_TRUE(CanCloseFrontier(0U, 0U));
  EXPECT_FALSE(CanCloseFrontier(1U, 0U));
  EXPECT_TRUE(CanCloseFrontier(1U, 1U));
  EXPECT_FALSE(CanCloseFrontier(2U, 1U));
  EXPECT_TRUE(CanCloseFrontier(4U, 4U));
  EXPECT_TRUE(CanCloseFrontier(13U, 4U));
  EXPECT_FALSE(CanCloseFrontier(14U, 4U));
}

TEST(TopologyClosureTest, BetterClosureComparesAreaTimeAndPreservesShallowerMixed)
{
  ClusterSynthMetrics lower_area;
  lower_area.arrival_max_ns = 1.0;
  lower_area.edge_arrival_min_ns = {0.9, 0.9};
  lower_area.edge_arrival_max_ns = {1.0, 1.0};
  lower_area.buffer_area_um2 = 10.0;
  lower_area.routed_wirelength_um = 100.0;

  auto higher_area = lower_area;
  higher_area.buffer_area_um2 = 12.0;
  EXPECT_TRUE(BetterClosure(lower_area, higher_area));
  EXPECT_FALSE(BetterClosure(higher_area, lower_area));

  auto shorter_wire = lower_area;
  shorter_wire.routed_wirelength_um = 90.0;
  EXPECT_TRUE(BetterClosure(shorter_wire, lower_area));

  ClosedTree wide_tree;
  wide_tree.candidate_kind = "direct_wide";
  wide_tree.metrics = lower_area;
  wide_tree.metrics.buffer_area_um2 = 2.0;
  wide_tree.metrics.arrival_max_ns = 1.2;
  wide_tree.metrics.routed_wirelength_um = 120.0;
  wide_tree.metrics.depths = {2U, 2U};

  ClosedTree mixed_tree;
  mixed_tree.candidate_kind = "mixed_dissolve";
  mixed_tree.metrics = lower_area;
  mixed_tree.metrics.buffer_area_um2 = 10.0;
  mixed_tree.metrics.arrival_max_ns = 1.1;
  mixed_tree.metrics.routed_wirelength_um = 100.0;
  mixed_tree.metrics.depths = {1U, 2U};

  EXPECT_FALSE(BetterClosure(wide_tree, mixed_tree));
  EXPECT_TRUE(BetterClosure(mixed_tree, wide_tree));
}

TEST(TopologyClosureTest, DiscardUnusedHubsCompactsReachableNodesAndRebasesRoots)
{
  std::vector<ClusterNode> nodes(6U);
  nodes[2U].children = {0U};
  nodes[3U].children = {5U, 0U};
  nodes[4U].children = {2U};
  nodes[5U].children = {1U};
  LoadGroup roots{3U};

  DiscardUnusedHubs(nodes, 2U, roots);

  ASSERT_EQ(nodes.size(), 4U);
  EXPECT_EQ(roots, (LoadGroup{2U}));
  EXPECT_EQ(nodes[2U].children, (LoadGroup{3U, 0U}));
  EXPECT_EQ(nodes[3U].children, (LoadGroup{1U}));
}

TEST(CostDrivenKMeansTest, NearestGroupsQueriesClosestCentersAndOmitsSelf)
{
  const std::vector<Point<int>> centers = {{0, 0}, {10, 0}, {100, 0}};
  const auto self_free = NearestGroups(centers);
  ASSERT_EQ(self_free.size(), 3U);
  EXPECT_EQ(self_free[0U], (LoadGroup{1U, 2U}));
  EXPECT_EQ(self_free[1U], (LoadGroup{0U, 2U}));
  EXPECT_EQ(self_free[2U], (LoadGroup{1U, 0U}));

  std::vector<Point<int>> many_centers;
  many_centers.reserve(15U);
  for (int i = 0; i < 15; ++i) {
    many_centers.emplace_back(i * 10, 0);
  }
  const std::vector<Point<int>> queries = {{96, 0}, {0, 0}};
  const auto bounded = NearestGroups(many_centers, queries);
  ASSERT_EQ(bounded.size(), 2U);
  ASSERT_EQ(bounded[0U].size(), 12U);
  EXPECT_EQ(bounded[0U].front(), 10U);
  ASSERT_EQ(bounded[1U].size(), 12U);
  EXPECT_EQ(bounded[1U].front(), 0U);
}

TEST(CostDrivenKMeansTest, AssignClockLoadsReturnsEmptyOnEmptyInput)
{
  ClockRouteSegmentRc rc;
  rc.dbu_per_um = 10;
  const RouteEstimator routing(rc, {}, {});
  const MasterTiming capacity{.driver = makeMaster(),
                              .intercept_ns = 0.04,
                              .slope_ns_per_pf = 1.0,
                              .safe_cap_pf = 0.2,
                              .hard_cap_pf = 0.4,
                              .safe_input_slew_ns = 0.2,
                              .safe_wirelength_um = 100.0};
  AssignmentWork work;

  const auto groups = AssignClockLoads({}, routing, capacity, 4U, 1U, work);
  EXPECT_TRUE(groups.empty());
  EXPECT_EQ(work.candidates_scored, 0U);
}

TEST(CostDrivenKMeansTest, AssignClockLoadsRespectsFanoutAndSeparatesSpacedClusters)
{
  ClockRouteSegmentRc rc;
  rc.dbu_per_um = 10;
  rc.resistance_per_um_ohm = 0.1;
  rc.capacitance_per_um_pf = 0.0002;
  rc.timing_capacitance_per_um_pf = 0.0002;
  const RouteEstimator routing(rc, {}, {});
  const MasterTiming capacity{.driver = makeMaster(),
                              .intercept_ns = 0.04,
                              .slope_ns_per_pf = 1.0,
                              .safe_cap_pf = 0.2,
                              .hard_cap_pf = 0.4,
                              .safe_input_slew_ns = 0.2,
                              .safe_wirelength_um = 100.0};

  std::vector<ClockLoad> loads;
  for (int x : {0, 10, 20, 2000, 2010, 2020}) {
    ClockLoad load;
    load.access_geom.point = {x, 0};
    load.pin_cap_pf = 0.01;
    load.slew_limit_ns = 0.5;
    loads.push_back(load);
  }
  AssignmentWork work;
  const auto groups = AssignClockLoads(loads, routing, capacity, 3U, 2U, work);

  ASSERT_EQ(groups.size(), 2U);
  std::vector<bool> seen(loads.size(), false);
  for (const auto& group : groups) {
    ASSERT_FALSE(group.empty());
    EXPECT_LE(group.size(), 3U);
    const bool left_cluster = loads[group.front()].access_geom.point.get_x() < 1000;
    for (const auto id : group) {
      ASSERT_LT(id, loads.size());
      EXPECT_FALSE(seen[id]);
      seen[id] = true;
      EXPECT_EQ(loads[id].access_geom.point.get_x() < 1000, left_cluster);
    }
  }
  EXPECT_TRUE(std::ranges::all_of(seen, [](bool assigned) -> bool { return assigned; }));
}

TEST(UnifiedCluster, RootIgnoreLoadsConsumeRootFanoutBudgetWithoutShrinkingInternalClusters)
{
  ClusterFixture fixture({0, 40}, 4U);
  for (const int x : {20, 30, 40, 50}) {
    fixture.addLoad({x, 40});
  }
  // Max fanout = 4, but 2 ignore_loads already occupy 2 slots on root_net, leaving root budget = 2.
  fixture.input.root_ignore_fanout = 2U;
  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  ASSERT_FALSE(tree.output.tree_output.root_input_pins.empty());
  EXPECT_LE(tree.output.tree_output.root_input_pins.size(), 2U);
  EXPECT_FALSE(tree.output.inserted_insts.empty());

  // When ignore_loads exhaust max_fanout completely, synthesis must reject cleanly without underflow.
  ClusterFixture exhausted({0, 40}, 4U);
  exhausted.addLoad({20, 40});
  exhausted.input.root_ignore_fanout = 4U;
  EXPECT_FALSE(ClusterSynthesizer::build(exhausted.input).summary.success);
}

TEST(UnifiedCluster, SingleRootEntryClosesMultipleLeafClusters)
{
  ClusterFixture fixture({0, 40}, 4U);
  auto& input = fixture.input;
  input.root_ignore_fanout = 3U;
  input.masters.push_back(makeMaster(true));
  for (const auto polarity : {Polarity::kNonInverted, Polarity::kInverted}) {
    const int base = polarity == Polarity::kNonInverted ? 20 : 120;
    for (const int offset : {0, 5, 10, 15}) {
      fixture.addLoad({base + offset, 40}, {.polarity = polarity});
    }
  }

  EXPECT_EQ(icts::clustering::EffectiveRootMaxFanout(input), 1U);
  ClusterSynthMetrics metrics;
  const auto tree = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
  ASSERT_EQ(tree.output.tree_output.root_input_pins.size(), 1U);
  EXPECT_NE(tree.output.tree_output.root_inst, nullptr);
  EXPECT_EQ(metrics.leaf_fanouts, (std::vector<std::size_t>{4U, 4U}));
  EXPECT_EQ(metrics.internal_fanouts, (std::vector<std::size_t>{2U}));
  EXPECT_EQ(metrics.terminal_count, input.loads.size());

  input.root_ignore_fanout = input.max_fanout;
  EXPECT_EQ(icts::clustering::EffectiveRootMaxFanout(input), 0U);
}

TEST(UnifiedCluster, EarlyAndLateSourceSlewsProduceDistinctMinAndMaxArrivals)
{
  ClusterFixture late_only({0, 40}, 4U);
  late_only.input.source.slew_ns = {0.4, 0.4};
  late_only.addLoad({100, 40});
  late_only.addLoad({100, 140});
  ClusterSynthMetrics late_metrics;
  ASSERT_TRUE(ClusterSynthesizer::build(late_only.input, &late_metrics).summary.success);

  auto split = late_only.input;
  split.source.early_slew_ns = icts::EdgeValues{0.01, 0.01};
  ClusterSynthMetrics split_metrics;
  ASSERT_TRUE(ClusterSynthesizer::build(split, &split_metrics).summary.success);

  EXPECT_DOUBLE_EQ(split_metrics.arrival_max_ns, late_metrics.arrival_max_ns);
  EXPECT_LT(split_metrics.arrival_min_ns, late_metrics.arrival_min_ns - 0.05);
}

TEST(UnifiedCluster, CandidatePlacementEvaluatesEarlyWindowForMultiArcMasters)
{
  const auto make_multi_arc_master = [](const std::string& name, double delay_a, double delay_b) -> DriverMaster {
    auto master = makeMaster();
    master.liberty.cell_master = name;
    auto make_const_arc = [&](double delay) -> icts::FastStaLibertyArc {
      auto arc = master.liberty.timing_arc;
      for (auto& table : arc.delay_tables) {
        std::ranges::fill(table.values, delay);
      }
      for (auto& table : arc.slew_tables) {
        std::ranges::fill(table.values, 0.02);
      }
      return arc;
    };
    master.liberty.timing_arcs = {make_const_arc(delay_a), make_const_arc(delay_b)};
    master.liberty.timing_arc = master.liberty.timing_arcs.back();
    return master;
  };

  ClusterFixture fixture({0, 40}, 4U);
  fixture.input.masters = {
      make_multi_arc_master("WIDE_ARC", 0.030, 0.080),
      make_multi_arc_master("NARROW_ARC", 0.055, 0.065),
  };
  fixture.addLoad({20, 40});
  const RouteEstimator routing(fixture.input.route_rc, fixture.input.obstructions);
  const auto timing = StageTimingModel::calibrate(fixture.input.masters, fixture.input.route_rc, fixture.input.max_cap_pf, fixture.input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  const DriverPlacement placement(*timing, routing, fixture.input.placement, fixture.input.source.point, fixture.input.max_slew_ns);
  const auto selected = placement.select(fixture.input.loads, Polarity::kNonInverted);
  ASSERT_TRUE(selected.has_value());
  // Equal-area masters: WIDE_ARC has early=0.030, late=0.080 (spread=0.050), whereas
  // NARROW_ARC has early=0.055, late=0.065 (spread=0.010) and lower stage+spread score.
  EXPECT_EQ(selected->master->driver.liberty.cell_master, "NARROW_ARC");
  EXPECT_NEAR(selected->load.arrival_min_ns, 0.055, 1e-4);
  EXPECT_NEAR(selected->load.arrival_max_ns, 0.065, 1e-4);
}

TEST(UnifiedCluster, RepeaterProgressionFollowsUnobstructedDiagonalFromOutOfCoreSource)
{
  ClusterFixture fixture({100, 10}, 4U, 1000, 10);
  auto& input = fixture.input;
  input.placement.core = {100, 100, 1000, 600};
  input.placement.rows = {{.name = "core_rows",
                           .site_name = "core",
                           .origin = {100, 100},
                           .count_x = 900,
                           .count_y = 50,
                           .pitch_x_dbu = 1,
                           .pitch_y_dbu = 10,
                           .site_width_dbu = 1,
                           .site_height_dbu = 4}};
  input.route_rc.resistance_per_um_ohm = 2.0;
  input.route_rc.capacitance_per_um_pf = 0.002;
  input.route_rc.timing_capacitance_per_um_pf = 0.002;
  fixture.addLoad({900, 500});
  const RouteEstimator routing(input.route_rc, input.obstructions);

  const auto ortho = routing.path(input.source.point, input.loads.front());
  const auto diag = routing.repeaterPath(input.source.point, input.loads.front());
  ASSERT_EQ(ortho.size(), 3U);
  ASSERT_EQ(diag.size(), 2U);
  EXPECT_EQ(diag.front(), input.source.point);
  EXPECT_EQ(diag.back(), input.loads.front().access_geom.point);

  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected calibrated timing model";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto advance = AdvanceIsolatedLoad(input, routing, placement, *timing, input.loads.front(), input.source.point);
  if (!advance) {
    FAIL() << "Expected legal repeater progress";
  }
  const auto upstream = routing.measure(input.source.point, std::span(&advance->load, 1U));
  if (!upstream) {
    FAIL() << "Expected measured upstream route";
  }
  // Repeater steps toward source in both X and Y rather than walking along an L-rim back to the pad x-column.
  EXPECT_GT(advance->output.get_x(), input.source.point.get_x());
  EXPECT_LT(advance->output.get_x(), input.loads.front().access_geom.point.get_x());
  EXPECT_GT(advance->output.get_y(), input.placement.core.get_min_y());
  EXPECT_LT(advance->output.get_y(), input.loads.front().access_geom.point.get_y());
  EXPECT_LE(advance->route.wirelength_um + upstream->wirelength_um,
            routing.distance(input.source.point, input.loads.front().access_geom.point) / input.route_rc.dbu_per_um + 1.0);
}

TEST(UnifiedCluster, AdvanceIsolatedLoadPreservesFullHopUnderRowSnapAndPinOffset)
{
  ClusterFixture fixture({100, 100}, 4U, 2000, 14);
  auto& input = fixture.input;
  input.minimum_route_pitch_dbu = 2.0;
  input.placement.rows.front().site_width_dbu = 2;
  input.placement.rows.front().site_height_dbu = 14;
  auto& geom = input.masters.front().geometry;
  geom.width_dbu = 44;
  geom.height_dbu = 14;
  geom.input_offset_dbu = {4, 7};
  geom.output_offset_dbu = {40, 7};
  input.route_rc.resistance_per_um_ohm = 5.0;
  input.route_rc.capacitance_per_um_pf = 0.003;
  input.route_rc.timing_capacitance_per_um_pf = 0.003;
  fixture.addLoad({100, 1500});

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected calibrated timing model";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto direct = routing.measure(input.source.point, std::span(input.loads.data(), 1U));
  const auto advance = AdvanceIsolatedLoad(input, routing, placement, *timing, input.loads.front(), input.source.point);
  if (!direct || !advance) {
    FAIL() << "Expected measurable direct route and legal repeater progress";
  }
  const auto upstream = routing.measure(input.source.point, std::span(&advance->load, 1U));
  if (!upstream) {
    FAIL() << "Expected measured upstream route";
  }
  const double progress_um = direct->wirelength_um - upstream->wirelength_um;
  // Realistic row pitch + input/output pin offset must not force full hops down into micro-hops.
  EXPECT_GT(progress_um, 20.0);
  EXPECT_GT(advance->output.get_y(), 500);
  EXPECT_LT(advance->output.get_y(), 1300);
}

TEST(UnifiedCluster, AdvanceIsolatedLoadAvoidsPlacementBlockageSnakeWithoutMicroHops)
{
  ClusterFixture fixture({100, 3000}, 4U, 1200, 10);
  auto& input = fixture.input;
  input.minimum_route_pitch_dbu = 2.0;
  input.placement.core = {0, 0, 1200, 6000};
  input.placement.rows.front().count_y = 600;
  input.placement.blockages.push_back({.bounds = {400, 2400, 750, 3600}, .soft = false, .max_density = std::nullopt});
  input.route_rc.resistance_per_um_ohm = 5.0;
  input.route_rc.capacitance_per_um_pf = 0.003;
  input.route_rc.timing_capacitance_per_um_pf = 0.003;
  fixture.addLoad({1000, 3000});

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected calibrated timing model";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto direct = routing.measure(input.source.point, std::span(input.loads.data(), 1U));
  const auto advance = AdvanceIsolatedLoad(input, routing, placement, *timing, input.loads.front(), input.source.point);
  if (!direct || !advance) {
    FAIL() << "Expected measurable direct route and legal repeater progress";
  }
  const auto upstream = routing.measure(input.source.point, std::span(&advance->load, 1U));
  if (!upstream) {
    FAIL() << "Expected measured upstream route";
  }
  const double progress_um = direct->wirelength_um - upstream->wirelength_um;
  const double detour_um = std::max(0.0, upstream->wirelength_um + advance->route.wirelength_um - direct->wirelength_um);
  EXPECT_GT(progress_um, detour_um);
  EXPECT_GT(progress_um, 10.0);
  EXPECT_LT(std::abs(advance->output.get_y() - 3000), 100);
}

TEST(UnifiedCluster, AdvanceIsolatedLoadKeepsDefaultPathWhenInCoreSnapIsLocal)
{
  ClusterFixture fixture({100, 100}, 4U, 1000, 10);
  auto& input = fixture.input;
  input.placement.core = {0, 0, 1000, 1000};
  input.placement.rows = {{.name = "core_rows",
                           .site_name = "core",
                           .origin = {0, 0},
                           .count_x = 1000,
                           .count_y = 100,
                           .pitch_x_dbu = 1,
                           .pitch_y_dbu = 10,
                           .site_width_dbu = 1,
                           .site_height_dbu = 4}};
  input.route_rc.resistance_per_um_ohm = 2.0;
  input.route_rc.capacitance_per_um_pf = 0.002;
  input.route_rc.timing_capacitance_per_um_pf = 0.002;
  fixture.addLoad({900, 500});

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected calibrated timing model";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto advance = AdvanceIsolatedLoad(input, routing, placement, *timing, input.loads.front(), input.source.point);
  if (!advance) {
    FAIL() << "Expected legal repeater progress";
  }
  // When the default horizontal-first bend stays inside core with local snap, preserve the fast-path bend.
  EXPECT_LE(advance->output.get_y(), 120);
  EXPECT_GT(advance->output.get_x(), 100);
  EXPECT_LT(advance->output.get_x(), 900);
}

TEST(UnifiedCluster, AdvanceIsolatedLoadPreservesDefaultInCoreLegAcrossMacroRowCutout)
{
  ClusterFixture fixture({100, 100}, 4U, 1000, 10);
  auto& input = fixture.input;
  input.placement.core = {0, 0, 1000, 600};
  input.placement.rows = {
      {.name = "bottom_row",
       .site_name = "core",
       .origin = {0, 0},
       .count_x = 1000,
       .count_y = 1,
       .pitch_x_dbu = 1,
       .pitch_y_dbu = 10,
       .site_width_dbu = 1,
       .site_height_dbu = 4},
      {.name = "upper_rows",
       .site_name = "core",
       .origin = {0, 150},
       .count_x = 1000,
       .count_y = 40,
       .pitch_x_dbu = 1,
       .pitch_y_dbu = 10,
       .site_width_dbu = 1,
       .site_height_dbu = 4},
  };
  input.route_rc.resistance_per_um_ohm = 2.0;
  input.route_rc.capacitance_per_um_pf = 0.002;
  input.route_rc.timing_capacitance_per_um_pf = 0.002;
  fixture.addLoad({900, 500});

  const RouteEstimator routing(input.route_rc, input.obstructions);
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  if (!timing) {
    FAIL() << "Expected calibrated timing model";
  }
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  const auto advance = AdvanceIsolatedLoad(input, routing, placement, *timing, input.loads.front(), input.source.point);
  if (!advance) {
    FAIL() << "Expected legal repeater progress";
  }
  // An in-core sample that snaps across an internal row cutout (> cell footprint) with net-positive progress
  // must keep the default path rather than switching to alternate diagonals/bends.
  EXPECT_GE(advance->output.get_y(), 150);
  EXPECT_LE(advance->output.get_y(), 170);
}

TEST(UnifiedCluster, UnbufferedPrimaryPortBudgetBoundsPortCapAndAllowsLightMultiEntry)
{
  // 1. Verify library-calibrated unbufferedPortCapLimit across master mixes.
  {
    ClusterFixture fixture({0, 40}, 4U);
    auto light = makeMaster(false, 0.05);
    light.liberty.cell_master = "BUF_LIGHT";
    auto heavy = makeMaster(false, 0.20);
    heavy.liberty.cell_master = "BUF_HEAVY";
    fixture.input.masters = {light, heavy};
    const auto timing = StageTimingModel::calibrate(fixture.input.masters, fixture.input.route_rc, fixture.input.max_cap_pf, fixture.input.max_slew_ns);
    if (!timing.has_value()) {
      FAIL() << "Expected calibrated timing";
    }
    EXPECT_NEAR(timing->unbufferedPortCapLimit(0.20), 0.05, 1e-6);

    auto tiny = makeMaster(false, 0.005);
    tiny.liberty.cell_master = "BUF_TINY";
    fixture.input.masters = {tiny, heavy};
    const auto tiny_timing = StageTimingModel::calibrate(fixture.input.masters, fixture.input.route_rc, fixture.input.max_cap_pf, fixture.input.max_slew_ns);
    if (!tiny_timing.has_value()) {
      FAIL() << "Expected calibrated tiny_timing";
    }
    EXPECT_NEAR(tiny_timing->unbufferedPortCapLimit(0.20), 0.02, 1e-6);

    fixture.input.masters = {heavy};
    const auto single_timing = StageTimingModel::calibrate(fixture.input.masters, fixture.input.route_rc, fixture.input.max_cap_pf, fixture.input.max_slew_ns);
    if (!single_timing.has_value()) {
      FAIL() << "Expected calibrated single_timing";
    }
    EXPECT_NEAR(single_timing->unbufferedPortCapLimit(0.20), 0.20 / 3.0, 1e-6);
  }

  // 2. Two nearby light clusters directly close onto the unbuffered primary port within budget.
  {
    ClusterFixture light_fixture({0, 40}, 3U);
    light_fixture.input.source.default_port_cap_budget = true;
    light_fixture.input.route_rc.capacitance_per_um_pf = 0.002;
    light_fixture.input.route_rc.timing_capacitance_per_um_pf = 0.002;
    for (const int y : {40, 60}) {
      for (const int x : {20, 22, 24}) {
        light_fixture.addLoad({x, y});
      }
    }
    const auto tree = ClusterSynthesizer::build(light_fixture.input);
    ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
    EXPECT_EQ(tree.output.tree_output.root_input_pins.size(), 2U);
  }

  // 3. Distant or wide clusters cannot exceed the port cap budget; only bounded entry branches attach directly.
  {
    ClusterFixture wide_fixture({0, 40}, 3U);
    wide_fixture.input.source.default_port_cap_budget = true;
    wide_fixture.input.route_rc.capacitance_per_um_pf = 0.002;
    wide_fixture.input.route_rc.timing_capacitance_per_um_pf = 0.002;
    for (const int y : {40, 100, 160, 220}) {
      for (const int x : {250, 255, 260}) {
        wide_fixture.addLoad({x, y});
      }
    }
    const auto timing
        = StageTimingModel::calibrate(wide_fixture.input.masters, wide_fixture.input.route_rc, wide_fixture.input.max_cap_pf, wide_fixture.input.max_slew_ns);
    if (!timing.has_value()) {
      FAIL() << "Expected calibrated timing";
    }
    const double budget = timing->unbufferedPortCapLimit(wide_fixture.input.source.cap_limit_pf);
    const auto tree = ClusterSynthesizer::build(wide_fixture.input);
    ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
    const RouteEstimator routing(wide_fixture.input.route_rc, wide_fixture.input.obstructions);
    std::vector<ClockLoad> root_loads;
    for (const auto* root_pin : tree.output.tree_output.root_input_pins) {
      ASSERT_NE(root_pin, nullptr);
      root_loads.push_back(ClockLoad{.kind = LoadKind::kBuiltBuffer, .access_geom = {.point = root_pin->get_location()}, .pin_cap_pf = 0.01});
    }
    const auto root_route = routing.measure(wide_fixture.input.source.point, root_loads);
    if (!root_route.has_value()) {
      FAIL() << "Expected root_route";
    }
    EXPECT_LE(std::max(root_route->physical_load_pf, root_route->timing_load_pf), budget + 1e-6);
  }

  // 4. An IO-ring placement keepout pushing the closest single entry beyond port budget still closes via reachability floor.
  {
    ClusterFixture io_ring({0, 40}, 4U, 500, 10);
    io_ring.input.source.default_port_cap_budget = true;
    io_ring.input.route_rc.capacitance_per_um_pf = 0.002;
    io_ring.input.route_rc.timing_capacitance_per_um_pf = 0.002;
    io_ring.input.placement.blockages.push_back({.bounds = {0, 0, 350, 500}});
    for (const int x : {380, 385, 390}) {
      io_ring.addLoad({x, 40});
    }
    const auto tree = ClusterSynthesizer::build(io_ring.input);
    ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
    EXPECT_EQ(tree.output.tree_output.root_input_pins.size(), 1U);
  }
}

TEST(UnifiedCluster, SingleMacroLeafUsesPhysicalPinAccessWhenPinEdgeIsPinchedInRouter)
{
  const ClockRouteSegmentRc rc{
      .dbu_per_um = 1000, .resistance_per_um_ohm = 0.914, .capacitance_per_um_pf = 0.00020067, .timing_capacitance_per_um_pf = 0.00020067};
  constexpr icts::ClockWireRect macro1{179700, 179700, 422500, 423700};
  constexpr icts::ClockWireRect macro2{471700, 179700, 648100, 357100};
  constexpr icts::ClockWireRect pinched_vertical{179700, 179700, 648100, 357100};
  const ClockRouteObstructions obstructions{.vertical_blocked = {macro1, pinched_vertical}, .horizontal_blocked = {macro1, macro2}};
  const ClockRouteObstructions pin_access{.vertical_blocked = {macro1, macro2}, .horizontal_blocked = {macro1, macro2}};
  const RouteEstimator routing(rc, obstructions, pin_access);

  // 1. Dedicated single-macro leaf whose physical pin edge (x=471700) is buried by the
  // halo-pinched slab in obstructions routes directly via physical macro OBS (~132 um).
  const ClockLoad macro_pin{
      .kind = LoadKind::kSinkMacro,
      .access_geom = {.point = {472275, 259300}},
      .pin_cap_pf = 0.0339,
      .slew_limit_ns = 0.5,
  };
  const auto macro_leaf = routing.measure({472340, 390270}, std::span(&macro_pin, 1U));
  ASSERT_TRUE(macro_leaf.has_value());
  EXPECT_NEAR(macro_leaf->wirelength_um, 132.185, 1.0);

  // 2. Non-macro trunk crossing the pinched channel still detours around the pinched slab.
  const ClockLoad trunk_load{
      .kind = LoadKind::kBuiltBuffer,
      .access_geom = {.point = {450000, 100000}},
      .pin_cap_pf = 0.01,
      .slew_limit_ns = 0.5,
  };
  const auto trunk_route = routing.measure({450000, 390000}, std::span(&trunk_load, 1U));
  ASSERT_TRUE(trunk_route.has_value());
  EXPECT_GT(trunk_route->wirelength_um, 400.0);

  // 3. Dedicated single-macro leaf on an unpinched face preserves existing max(route, access) behavior.
  const ClockLoad unpinched_pin{
      .kind = LoadKind::kSinkMacro,
      .access_geom = {.point = {180275, 292700}},
      .pin_cap_pf = 0.0218,
      .slew_limit_ns = 0.5,
  };
  const auto unpinched_leaf = routing.measure({180275, 454200}, std::span(&unpinched_pin, 1U));
  ASSERT_TRUE(unpinched_leaf.has_value());
  EXPECT_NEAR(unpinched_leaf->wirelength_um, 162.65, 1.0);
}

TEST(UnifiedCluster, RobustTrunkPlacementRejectsBuiltBufferWhenWireSlewExceedsRobustLimit)
{
  ClusterFixture fixture({10, 40}, 4U, 500, 10);
  auto& input = fixture.input;
  input.route_rc.resistance_per_um_ohm = 200.0;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  ASSERT_DOUBLE_EQ(timing->robustSlewLimit(), 0.12);
  const RouteEstimator routing(input.route_rc, input.obstructions);
  const DriverPlacement placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);

  const ClockLoad far_trunk{
      .kind = LoadKind::kBuiltBuffer,
      .access_geom = {.point = {310, 40}},
      .pin_cap_pf = 0.01,
      .slew_limit_ns = 0.5,
      .polarity = Polarity::kNonInverted,
      .sink_weight = 1U,
      .receiver_cell = &timing->masters().front().driver.liberty,
  };
  const auto far_route = routing.measure({10, 40}, std::span(&far_trunk, 1U));
  ASSERT_TRUE(far_route.has_value());
  EXPECT_LE(far_route->timing_load_pf, timing->masters().front().safe_cap_pf);
  EXPECT_LE(far_route->wirelength_um, timing->masters().front().safe_wirelength_um);
  const double wire_slew_limit = icts::RobustTrunkWireSlewLimit(timing->robustSlewLimit());
  const auto wire_slew = [](const icts::DriverTiming& driver, const icts::ChildTiming& child) -> double {
    double max_wire_slew = 0.0;
    for (std::size_t edge = 0U; edge < child.worst_slew_ns.size(); ++edge) {
      max_wire_slew = std::max(max_wire_slew, child.worst_slew_ns[edge] - std::max(driver.slew_ns[edge], driver.worst_slew_ns[edge]));
    }
    return max_wire_slew;
  };
  const auto far_driver = StageTimingModel::evaluateDriver(timing->masters().front().driver.liberty, timing->referenceSlew(), far_route->timing_load_pf,
                                                           icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(far_driver.has_value());
  EXPECT_LE(std::ranges::max(far_driver->worst_slew_ns), timing->robustSlewLimit());
  const auto far_child = StageTimingModel::evaluateChild(*far_driver, far_route->elmore_ns.front(), far_trunk.receiver_cell);
  EXPECT_GT(wire_slew(*far_driver, far_child), wire_slew_limit);
  EXPECT_LE(std::ranges::max(far_child.worst_slew_ns), far_trunk.slew_limit_ns);

  EXPECT_FALSE(placement.selectRobustAt(std::span(&far_trunk, 1U), Polarity::kNonInverted, {10, 40}));

  auto mid_trunk = far_trunk;
  mid_trunk.access_geom.point = {140, 40};
  const auto mid_route = routing.measure({10, 40}, std::span(&mid_trunk, 1U));
  ASSERT_TRUE(mid_route.has_value());
  const auto mid_driver = StageTimingModel::evaluateDriver(timing->masters().front().driver.liberty, timing->referenceSlew(), mid_route->timing_load_pf,
                                                           icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(mid_driver.has_value());
  const auto mid_child = StageTimingModel::evaluateChild(*mid_driver, mid_route->elmore_ns.front(), mid_trunk.receiver_cell);
  EXPECT_GT(std::ranges::max(mid_child.worst_slew_ns), timing->robustSlewLimit());
  EXPECT_LE(wire_slew(*mid_driver, mid_child), wire_slew_limit);
  EXPECT_TRUE(placement.selectRobustAt(std::span(&mid_trunk, 1U), Polarity::kNonInverted, {10, 40}).has_value());

  auto far_leaf = far_trunk;
  far_leaf.kind = LoadKind::kSinkFF;
  far_leaf.receiver_cell = nullptr;
  EXPECT_TRUE(placement.selectRobustAt(std::span(&far_leaf, 1U), Polarity::kNonInverted, {10, 40}).has_value());

  auto near_trunk = far_trunk;
  near_trunk.access_geom.point = {110, 40};
  const auto near_choice = placement.selectRobustAt(std::span(&near_trunk, 1U), Polarity::kNonInverted, {10, 40});
  ASSERT_TRUE(near_choice.has_value());
  const auto near_driver = StageTimingModel::evaluateDriver(near_choice->master->driver.liberty, timing->referenceSlew(), near_choice->route.timing_load_pf,
                                                            icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(near_driver.has_value());
  const auto near_child = StageTimingModel::evaluateChild(*near_driver, near_choice->route.elmore_ns.front(), near_trunk.receiver_cell);
  EXPECT_LE(wire_slew(*near_driver, near_child), wire_slew_limit);
}

TEST(UnifiedCluster, AdvanceIsolatedLoadBridgesUnplaceableSpanBeyondRobustTrunkReach)
{
  using icts::clustering::AdvanceIsolatedLoad;
  using icts::clustering::SingleLoadFallback;

  ClusterFixture fixture({10, 40}, 4U, 500, 10);
  auto& input = fixture.input;
  input.route_rc.resistance_per_um_ohm = 200.0;
  input.route_rc.capacitance_per_um_pf = 0.001;
  input.route_rc.timing_capacitance_per_um_pf = 0.001;
  const auto timing = StageTimingModel::calibrate(input.masters, input.route_rc, input.max_cap_pf, input.max_slew_ns);
  ASSERT_TRUE(timing.has_value());
  ASSERT_DOUBLE_EQ(timing->robustSlewLimit(), 0.12);
  const RouteEstimator routing(input.route_rc, input.obstructions);

  const ClockLoad far_trunk{
      .kind = LoadKind::kBuiltBuffer,
      .access_geom = {.point = {310, 40}},
      .pin_cap_pf = 0.01,
      .slew_limit_ns = 0.5,
      .polarity = Polarity::kNonInverted,
      .sink_weight = 1U,
      .receiver_cell = &timing->masters().front().driver.liberty,
  };

  {
    const DriverPlacement open_placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
    const auto open_advance = AdvanceIsolatedLoad(input, routing, open_placement, *timing, far_trunk, input.source.point);
    ASSERT_TRUE(open_advance.has_value());
    const auto open_driver = StageTimingModel::evaluateDriver(open_advance->master->driver.liberty, timing->referenceSlew(), open_advance->route.timing_load_pf,
                                                              icts::FastStaAnalysisKind::kLate);
    ASSERT_TRUE(open_driver.has_value());
    const auto open_child = StageTimingModel::evaluateChild(*open_driver, open_advance->route.elmore_ns.front(), far_trunk.receiver_cell);
    EXPECT_LE(std::ranges::max(open_child.worst_slew_ns), timing->robustSlewLimit());
  }

  input.placement.blockages.push_back({.bounds = {20, 0, 310, 500}});
  const DriverPlacement blocked_placement(*timing, routing, input.placement, input.source.point, input.max_slew_ns);
  EXPECT_FALSE(blocked_placement.selectRepeaterAt(far_trunk, input.source.point, std::numeric_limits<double>::infinity(), SingleLoadFallback::kDisallow));

  const auto fallback_choice
      = blocked_placement.selectRepeaterAt(far_trunk, input.source.point, std::numeric_limits<double>::infinity(), SingleLoadFallback::kAllowTrunkWireSlew);
  ASSERT_TRUE(fallback_choice.has_value());
  EXPECT_LE(fallback_choice->route.timing_load_pf, fallback_choice->master->safe_cap_pf);
  const auto fallback_driver = StageTimingModel::evaluateDriver(fallback_choice->master->driver.liberty, timing->referenceSlew(),
                                                                fallback_choice->route.timing_load_pf, icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(fallback_driver.has_value());
  EXPECT_LE(std::ranges::max(fallback_driver->worst_slew_ns), timing->robustSlewLimit());

  const auto bridged = AdvanceIsolatedLoad(input, routing, blocked_placement, *timing, far_trunk, input.source.point);
  ASSERT_TRUE(bridged.has_value());
  EXPECT_LE(bridged->output.get_x(), 20);
  const auto bridged_driver = StageTimingModel::evaluateDriver(bridged->master->driver.liberty, timing->referenceSlew(), bridged->route.timing_load_pf,
                                                               icts::FastStaAnalysisKind::kLate);
  ASSERT_TRUE(bridged_driver.has_value());
  EXPECT_LE(std::ranges::max(bridged_driver->worst_slew_ns), timing->robustSlewLimit());
  const double wire_slew_limit = icts::RobustTrunkWireSlewLimit(timing->robustSlewLimit());
  const auto bridged_child = StageTimingModel::evaluateChild(*bridged_driver, bridged->route.elmore_ns.front(), far_trunk.receiver_cell);
  double bridged_wire_slew = 0.0;
  for (std::size_t edge = 0U; edge < bridged_child.worst_slew_ns.size(); ++edge) {
    bridged_wire_slew
        = std::max(bridged_wire_slew, bridged_child.worst_slew_ns[edge] - std::max(bridged_driver->slew_ns[edge], bridged_driver->worst_slew_ns[edge]));
  }
  EXPECT_GT(bridged_wire_slew, wire_slew_limit);
  EXPECT_LE(std::ranges::max(bridged_child.worst_slew_ns), far_trunk.slew_limit_ns);
}

TEST(UnifiedCluster, WeakSourceDriverClosesSingleFrontierWithEntranceBuffer)
{
  ClusterFixture fixture({10, 40}, 4U, 2000, 10);
  auto& input = fixture.input;
  input.max_slew_ns = 0.25;
  input.route_rc.resistance_per_um_ohm = 10.0;
  input.route_rc.capacitance_per_um_pf = 0.002;
  input.route_rc.timing_capacitance_per_um_pf = 0.002;
  input.masters.front().liberty.input_cap_pf = 0.004;
  input.masters.front().liberty.output_slew_limit_ns = 0.25;

  auto weak_source = makeMaster(false, 0.08).liberty;
  weak_source.cell_master = "WEAK_SOURCE";
  weak_source.output_slew_limit_ns = 0.25;
  weak_source.timing_arc.slew_tables.clear();
  for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
    FastStaLibertyTable table{
        .kind = FastStaLibertyTableKind::kOutputSlew,
        .transition = transition,
        .axes = {{FastStaLibertyAxisKind::kInputSlew, {0.0, 0.1, 0.5}}, {FastStaLibertyAxisKind::kOutputLoad, {0.0, 0.02, 0.08}}},
        .values = {},
    };
    for (const double slew : table.axes[0].values) {
      for (const double cap : table.axes[1].values) {
        table.values.push_back(0.02 + 12.0 * cap + 0.15 * slew);
      }
    }
    weak_source.timing_arc.slew_tables.push_back(std::move(table));
  }
  weak_source.timing_arcs = {weak_source.timing_arc};
  input.source.liberty = weak_source;
  input.source.cap_limit_pf = 0.08;

  // Distance (~160 um) exceeds weak source slew-limited cap budget (~0.018 pF) and prevents
  // pulling the leaf buffer to the source, requiring a source-adjacent entrance buffer.
  fixture.addLoad({1600, 40});
  fixture.addLoad({1605, 40});
  fixture.addLoad({1600, 50});
  fixture.addLoad({1605, 50});

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  EXPECT_GE(result.output.inserted_insts.size(), 2U);
  EXPECT_TRUE(metrics.used_final_buffer_level);
  EXPECT_EQ(metrics.load_slews_ns.size(), input.loads.size());
  for (const auto& slew : metrics.load_slews_ns) {
    EXPECT_GT(slew[0], 0.0);
    EXPECT_LE(slew[0], input.max_slew_ns);
    EXPECT_GT(slew[1], 0.0);
    EXPECT_LE(slew[1], input.max_slew_ns);
  }
}

TEST(UnifiedCluster, ClosePopulatesSynthesizedLoadLateAndEarlySlews)
{
  ClusterFixture fixture({0, 40}, 4U);
  fixture.input.source.slew_ns = {0.35, 0.35};
  fixture.input.source.early_slew_ns = icts::EdgeValues{0.02, 0.02};
  fixture.addLoad({100, 40});
  fixture.addLoad({100, 140});

  ClusterSynthMetrics metrics;
  const auto result = ClusterSynthesizer::build(fixture.input, &metrics);
  ASSERT_TRUE(result.summary.success) << result.summary.failure_reason;
  ASSERT_EQ(metrics.load_slews_ns.size(), fixture.input.loads.size());
  ASSERT_EQ(metrics.load_early_slews_ns.size(), fixture.input.loads.size());
  for (std::size_t i = 0U; i < fixture.input.loads.size(); ++i) {
    for (std::size_t edge = 0U; edge < 2U; ++edge) {
      EXPECT_GT(metrics.load_slews_ns[i][edge], 0.0);
      EXPECT_LE(metrics.load_slews_ns[i][edge], fixture.input.max_slew_ns);
      EXPECT_GT(metrics.load_early_slews_ns[i][edge], 0.0);
      EXPECT_LE(metrics.load_early_slews_ns[i][edge], metrics.load_slews_ns[i][edge]);
    }
  }
}

}  // namespace
